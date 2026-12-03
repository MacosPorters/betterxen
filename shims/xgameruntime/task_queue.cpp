#include "task_queue.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <new>
#include <unordered_map>

namespace bx::gdk {

class Queue;

namespace {
// The lane whose task this thread is running, so XTaskQueueTerminate(wait) called from inside
// one of the queue's own callbacks does not wait for itself.
thread_local const void* tls_running_lane = nullptr;
}

class Queue : public std::enable_shared_from_this<Queue> {
public:
    struct Lane {
        Queue* owner;
        DispatchMode mode;
        PTP_WORK worker = nullptr;
        std::mutex mutex;
        std::condition_variable ready;
        std::unique_ptr<Task> first;
        Task* last = nullptr;
        // Keep the queue alive while Windows has outstanding worker callbacks.
        QueueRef worker_owner;
        size_t workers = 0;
        bool serial_running = false;
        bool closed = false;
        // XTaskQueueTerminate: pending callbacks were canceled and new ones are refused (#775).
        bool terminated = false;
        // Delayed callbacks wait here, by due time, and enter the FIFO when due (#775). In the
        // GDK the delay elapses before the callback is submitted, so a callback submitted later
        // without a delay runs first; holding a delayed task at the FIFO's head instead blocked
        // every later callback of the port for the whole delay.
        std::multimap<uint64_t, std::unique_ptr<Task>> delayed;
        PTP_TIMER timer = nullptr;
        QueueRef timer_owner;   // keeps the queue alive while delayed tasks wait

        Lane(Queue* owner, DispatchMode mode) : owner(owner), mode(mode) {}

        ~Lane() {
            // The last reference can be dropped inside the timer callback, so do not wait for it.
            if (timer) {
                SetThreadpoolTimer(timer, nullptr, 0, 0);
                CloseThreadpoolTimer(timer);
            }
            if (worker) CloseThreadpoolWork(worker);
            while (first) pop();
        }

        HRESULT initialize() {
            if (mode == DispatchMode::parallel || mode == DispatchMode::serialized) {
                worker = CreateThreadpoolWork(run_worker, this, nullptr);
                if (!worker) return HRESULT_FROM_WIN32(GetLastError());
            }
            if (mode != DispatchMode::immediate) {
                timer = CreateThreadpoolTimer(on_timer, this, nullptr);
                if (!timer) return HRESULT_FROM_WIN32(GetLastError());
            }
            return S_OK;
        }

        bool push(std::unique_ptr<Task> task, bool is_completion) {
            std::unique_lock lock(mutex);
            if (terminated && !task->control) {
                if (!is_completion) return false;
                // The completion of work canceled by the termination: dispatched, canceled.
                task->canceled = true;
            }
            if (terminated) task->due_ms = 0;
            if (closed && !is_completion) return false;
            if (mode == DispatchMode::immediate || (closed && mode == DispatchMode::manual)) {
                // No lane storage on these paths, so the submitting thread waits out
                // the remainder of the delay and then runs the callback itself.
                const uint64_t due_ms = task->due_ms;
                lock.unlock();
                wait_until(due_ms);
                task->execute(owner->shared_from_this());
                return true;
            }
            if (task->due_ms != 0 && GetTickCount64() < task->due_ms && !closed) {
                const uint64_t due_ms = task->due_ms;
                const bool earliest = delayed.empty() || due_ms < delayed.begin()->first;
                delayed.emplace(due_ms, std::move(task));
                if (!timer_owner) timer_owner = owner->shared_from_this();
                if (earliest) arm_timer_locked();
                return true;
            }
            task->due_ms = 0;
            enqueue_locked(std::move(task));
            return true;
        }

        // Appends a due task to the FIFO and starts a worker for it. The caller holds `mutex`.
        void enqueue_locked(std::unique_ptr<Task> task) {
            auto* tail = task.get();
            (last ? last->next : first) = std::move(task);
            last = tail;
            ready.notify_one();

            if (mode == DispatchMode::parallel) schedule();
            schedule_serial();
        }

        // Moves every due delayed task (or, with `all`, every delayed task) into the FIFO, in
        // due order. The caller holds `mutex`.
        void release_delayed_locked(bool all) {
            const uint64_t now = GetTickCount64();
            while (!delayed.empty() && (all || delayed.begin()->first <= now)) {
                auto task = std::move(delayed.begin()->second);
                delayed.erase(delayed.begin());
                task->due_ms = 0;
                enqueue_locked(std::move(task));
            }
        }

        // Points the timer at the earliest delayed task. The caller holds `mutex`.
        void arm_timer_locked() {
            if (!timer) return;   // immediate lanes (and composite queues) hold no delayed tasks
            if (delayed.empty()) {
                SetThreadpoolTimer(timer, nullptr, 0, 0);
                return;
            }
            const uint64_t now = GetTickCount64();
            const uint64_t left = delayed.begin()->first > now ? delayed.begin()->first - now : 0;
            // A negative FILETIME is relative, in 100 ns units.
            const int64_t relative = -static_cast<int64_t>(std::max<uint64_t>(left, 1) * 10000);
            FILETIME due{static_cast<DWORD>(relative & 0xFFFFFFFF), static_cast<DWORD>(relative >> 32)};
            SetThreadpoolTimer(timer, &due, 0, 0);
        }

        static void CALLBACK on_timer(PTP_CALLBACK_INSTANCE, void* context, PTP_TIMER) {
            auto& lane = *static_cast<Lane*>(context);
            QueueRef keep;   // released after the lock, since it may destroy the lane
            {
                std::lock_guard lock(lane.mutex);
                keep = lane.timer_owner;
                lane.release_delayed_locked(false);
                lane.arm_timer_locked();
                if (lane.delayed.empty()) lane.timer_owner.reset();
            }
        }

        void schedule() {
            if (workers++ == 0) worker_owner = owner->shared_from_this();
            SubmitThreadpoolWork(worker);
        }

        bool due() const { return first && (first->due_ms == 0 || GetTickCount64() >= first->due_ms); }

        // Sleep out the remainder of a GetTickCount64 deadline. Saturating: the
        // deadline can pass between the check and the clock read, and an unsigned
        // subtraction there would wrap to ~584 million years.
        static void wait_until(uint64_t due_ms) {
            for (;;) {
                const uint64_t now = GetTickCount64();
                if (due_ms == 0 || now >= due_ms) return;
                const uint64_t left = due_ms - now;
                // INFINITE would mean "wait forever", so a `left` of exactly
                // 0xFFFFFFFF would never wake to re-check the deadline.
                Sleep(finite_sleep_chunk_ms(left));
            }
        }

        // Tasks enter the FIFO only when due (delayed ones through `delayed`), so the head is
        // normally due already; the wait below is kept for safety and never spins.
        std::chrono::steady_clock::time_point head_due() const {
            const uint64_t now = GetTickCount64();
            const uint64_t left = first->due_ms > now ? first->due_ms - now : 0;
            return std::chrono::steady_clock::now() + std::chrono::milliseconds(left);
        }

        void schedule_serial() {
            if (mode == DispatchMode::serialized && first && !serial_running && workers == 0) {
                schedule();
            }
        }

        std::unique_ptr<Task> pop() {
            auto task = std::move(first);
            first = std::move(task->next);
            if (!first) last = nullptr;
            return task;
        }

        // XTaskQueueTerminate for this port (#775): new submissions are refused, and every
        // pending callback, delayed ones at once, stays queued to be dispatched as usual (by
        // the thread pool, or by XTaskQueueDispatch on a manual port) with canceled = true.
        void terminate() {
            std::lock_guard lock(mutex);
            terminated = true;
            for (Task* task = first.get(); task; task = task->next.get()) task->canceled = true;
            while (!delayed.empty()) {
                auto task = std::move(delayed.begin()->second);
                delayed.erase(delayed.begin());
                task->due_ms = 0;
                task->canceled = true;
                enqueue_locked(std::move(task));
            }
            arm_timer_locked();
            timer_owner.reset();
            ready.notify_all();
        }

        // Waits until no other callback of this lane is running: on a thread-pool lane the
        // termination markers run after every earlier callback has returned. `blocked` is 1
        // when a callback of this lane is itself waiting in XTaskQueueTerminate for this
        // marker: it can only return after the marker, so it is not waited for.
        void wait_for_other_workers(size_t blocked) {
            std::unique_lock lock(mutex);
            const size_t self = tls_running_lane == this && workers > 0 ? 1 : 0;
            ready.wait(lock, [&] { return workers <= self + blocked; });
        }

        void close(const QueueRef& queue) {
            std::unique_lock lock(mutex);
            // Delayed tasks join the FIFO, so closing drains or cancels them as it does the rest.
            release_delayed_locked(true);
            arm_timer_locked();
            timer_owner.reset();   // the caller holds its own reference
            closed = true;
            ready.notify_all();
            if (mode != DispatchMode::manual) return;

            while (first) {
                auto task = pop();
                lock.unlock();
                task->cancel(queue);
                lock.lock();
            }
        }

        bool dispatch(uint32_t timeout) {
            if (mode == DispatchMode::immediate) return false;
            std::unique_lock lock(mutex);
            // A terminated port with nothing left to dispatch has no more work.
            const auto has_task = [this] { return closed || (terminated && !first) || (due() && !serial_running); };
            if (timeout == INFINITE) {
                while (!has_task()) {
                    if (first && !serial_running) {
                        ready.wait_until(lock, head_due());
                    } else {
                        ready.wait(lock);
                    }
                }
            } else {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
                while (!has_task()) {
                    if (std::chrono::steady_clock::now() >= deadline) return false;
                    auto wake = deadline;
                    if (first && !serial_running) {
                        wake = std::min(wake, head_due());
                    }
                    ready.wait_until(lock, wake);
                }
            }
            if (closed || !first) return false;
            auto task = pop();
            if (mode == DispatchMode::serialized) serial_running = true;
            lock.unlock();
            const void* outer = tls_running_lane;
            tls_running_lane = this;
            task->execute(owner->shared_from_this());
            tls_running_lane = outer;
            if (mode == DispatchMode::serialized) {
                lock.lock();
                serial_running = false;
                schedule_serial();
                ready.notify_all();
            }
            return true;
        }

        static void CALLBACK run_worker(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
            auto& lane = *static_cast<Lane*>(context);
            QueueRef queue;
            std::unique_lock lock(lane.mutex);
            queue = lane.worker_owner;
            while (lane.first && !lane.serial_running) {
                // A delayed head must not run early. Wait on the condition variable
                // until its deadline (or a push changes the head) instead of popping
                // it, so FIFO order holds and nothing is dropped. Close drains what
                // was already accepted, as it did before delays existed.
                if (!lane.closed && !lane.due()) {
                    lane.ready.wait_until(lock, lane.head_due());
                    continue;
                }
                auto task = lane.pop();
                const bool serial = lane.mode == DispatchMode::serialized;
                lane.serial_running = serial;
                lock.unlock();
                const void* outer = tls_running_lane;
                tls_running_lane = &lane;
                task->execute(queue);
                tls_running_lane = outer;
                lock.lock();
                lane.serial_running = false;
                if (!serial) break;
            }
            if (--lane.workers == 0) lane.worker_owner.reset();
            lane.ready.notify_all();   // XTaskQueueTerminate waits for running workers
        }
    };

    Queue(DispatchMode work, DispatchMode completion) : lanes{{this, work}, {this, completion}} {}

    Lane lanes[2];
    // Set by XTaskQueueTerminate. A composite queue forwards to other queues' lanes, so its own
    // termination is recorded here and checked before forwarding.
    std::atomic<bool> terminated{false};
    // A composite queue (XTaskQueueCreateComposite) has no lanes of its own in use: each port
    // forwards to a port of another queue.
    QueueRef forward[2];
    Port forward_port[2] = {Port::work, Port::completion};
};

// Follows composite forwarding to the queue and port that hold the lane.
static void resolve_lane(QueueRef& queue, Port& port) {
    for (int depth = 0; depth < 8 && queue; ++depth) {
        const auto index = static_cast<uint32_t>(port);
        if (!queue->forward[index]) return;
        const Port next_port = queue->forward_port[index];
        queue = queue->forward[index];
        port = next_port;
    }
}

namespace {

std::mutex queues_mutex;
std::unordered_map<uintptr_t, QueueRef> handles;
uintptr_t next_handle = 1;
// XTaskQueuePortHandle values (even numbers, so they never collide with queue handles).
std::unordered_map<uintptr_t, std::pair<QueueRef, Port>> port_handles;
uintptr_t next_port_handle = 2;
QueueRef process_queue;

HRESULT make_queue(DispatchMode work, DispatchMode completion, QueueRef& queue) {
    auto candidate = std::make_shared<Queue>(work, completion);
    for (auto& lane : candidate->lanes) {
        const HRESULT hr = lane.initialize();
        if (FAILED(hr)) return hr;
    }
    queue = std::move(candidate);
    return S_OK;
}

void* add_handle(const QueueRef& queue) {
    const auto id = next_handle;
    next_handle += 2;
    handles.emplace(id, queue);
    return reinterpret_cast<void*>(id);
}

struct CallbackTask final : Task {
    using Callback = void (CALLBACK*)(void*, bool);
    Callback callback;
    void* context;

    CallbackTask(Callback callback, void* context) : callback(callback), context(context) {}
    void run(const QueueRef&) override { callback(context, false); }
    void cancel(const QueueRef&) override { callback(context, true); }
};

} // namespace

QueueRef acquire_queue(void* handle) {
    std::lock_guard lock(queues_mutex);
    if (!handle) {
        try {
            if (!process_queue) make_queue(DispatchMode::parallel, DispatchMode::parallel, process_queue);
        } catch (const std::bad_alloc&) {
            return {};
        }
        return process_queue;
    }
    const auto it = handles.find(reinterpret_cast<uintptr_t>(handle));
    return it == handles.end() ? QueueRef{} : it->second;
}

bool submit(const QueueRef& queue, Port port, std::unique_ptr<Task> task, bool is_completion) {
    if (queue->terminated.load() && !is_completion && !task->control) return false;
    QueueRef target = queue;
    resolve_lane(target, port);
    return target->lanes[static_cast<uint32_t>(port)].push(std::move(task), is_completion);
}


} // namespace bx::gdk

using namespace bx::gdk;

extern "C" {

HRESULT WINAPI XTaskQueueCreate(DispatchMode work, DispatchMode completion, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (work > DispatchMode::immediate || completion > DispatchMode::immediate) return E_INVALIDARG;

    try {
        QueueRef queue;
        const auto hr = make_queue(work, completion, queue);
        if (FAILED(hr)) return hr;
        std::lock_guard lock(queues_mutex);
        *out = add_handle(queue);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

void WINAPI XTaskQueueCloseHandle(void* handle) {
    QueueRef queue;
    bool close_queue = false;
    {
        std::lock_guard lock(queues_mutex);
        const auto it = handles.find(reinterpret_cast<uintptr_t>(handle));
        if (it == handles.end()) return;
        queue = std::move(it->second);
        close_queue = queue != process_queue;
        handles.erase(it);
        // Duplicated handles share the queue: only the last close shuts its lanes down.
        for (const auto& other : handles) {
            if (other.second == queue) close_queue = false;
        }
    }
    // The frozen ABI exposes no termination or duplicate-handle API. Drain manual
    // completion callbacks on close and let accepted pool work finish normally.
    if (close_queue) {
        for (auto& lane : queue->lanes) lane.close(queue);
    }
}

bool WINAPI XTaskQueueDispatch(void* handle, Port port, uint32_t timeout) {
    if (!handle || port > Port::completion) return false;
    auto queue = acquire_queue(handle);
    if (!queue) return false;
    resolve_lane(queue, port);
    return queue->lanes[static_cast<uint32_t>(port)].dispatch(timeout);
}

// Not exported: reached through IXGameRuntimeCore (com_dispatch.cpp).
HRESULT WINAPI bx_xtq_duplicate_handle(void* handle, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    const auto queue = acquire_queue(handle);
    if (!queue) return E_HANDLE;
    try {
        std::lock_guard lock(queues_mutex);
        *out = add_handle(queue);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI bx_xtq_get_port(void* handle, Port port, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (port > Port::completion) return E_INVALIDARG;
    const auto queue = acquire_queue(handle);
    if (!queue) return E_HANDLE;
    try {
        std::lock_guard lock(queues_mutex);
        const auto id = next_port_handle;
        next_port_handle += 2;
        port_handles.emplace(id, std::make_pair(queue, port));
        *out = reinterpret_cast<void*>(id);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI bx_xtq_create_composite(void* work_port, void* completion_port, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    try {
        std::lock_guard lock(queues_mutex);
        const auto work = port_handles.find(reinterpret_cast<uintptr_t>(work_port));
        const auto completion = port_handles.find(reinterpret_cast<uintptr_t>(completion_port));
        if (work == port_handles.end() || completion == port_handles.end()) return E_HANDLE;
        // Immediate lanes: never used, every submit and dispatch is forwarded.
        auto queue = std::make_shared<Queue>(DispatchMode::immediate, DispatchMode::immediate);
        queue->forward[0] = work->second.first;
        queue->forward_port[0] = work->second.second;
        queue->forward[1] = completion->second.first;
        queue->forward_port[1] = completion->second.second;
        *out = add_handle(queue);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}

HRESULT WINAPI XTaskQueueSubmitDelayedCallback(void* handle, Port port, uint32_t delay_ms, void* context,
                                               CallbackTask::Callback callback);

HRESULT WINAPI XTaskQueueSubmitCallback(void* handle, Port port, void* context, CallbackTask::Callback callback) {
    return XTaskQueueSubmitDelayedCallback(handle, port, 0, context, callback);
}

HRESULT WINAPI XTaskQueueSubmitDelayedCallback(void* handle, Port port, uint32_t delay_ms, void* context,
                                               CallbackTask::Callback callback) {
    if (!handle || port > Port::completion || !callback) return E_INVALIDARG;
    const auto queue = acquire_queue(handle);
    if (!queue) return E_HANDLE;
    // XTaskQueueTerminate page: submitting to a terminated queue fails with E_ABORT.
    if (queue->terminated.load()) return E_ABORT;
    auto task = std::unique_ptr<Task>(new (std::nothrow) CallbackTask(callback, context));
    if (!task) return E_OUTOFMEMORY;
    // delay_ms == 0 is due now, which is the common case and matches the old
    // immediate-submit behaviour. A nonzero delay is a GetTickCount64 deadline.
    task->due_ms = delay_ms == 0 ? 0 : GetTickCount64() + delay_ms;
    if (submit(queue, port, std::move(task))) return S_OK;
    return queue->terminated.load() ? E_ABORT : E_HANDLE;
}

namespace {

// XTaskQueueTerminate (#775). Contract: the public XTaskQueue.h header and the
// XTaskQueueTerminate page. Pending callbacks of both ports are dispatched with canceled = true,
// the work port's first. A marker queued behind the work port's callbacks then queues a second
// marker behind the completion port's ones, and that one calls the termination callback, so it
// runs on the completion port's thread: a thread-pool thread, or the title's own thread that
// calls XTaskQueueDispatch for a manual port.
struct TerminationState {
    QueueRef queue;
    Queue::Lane* work;
    Queue::Lane* completion;
    void* context;
    void (CALLBACK* callback)(void*);
    HANDLE done;   // set when the termination callback has returned; closed by the waiter
    // The lane whose callback called XTaskQueueTerminate with wait, if any: that callback is
    // blocked until termination ends, so the markers do not wait for it.
    const void* waiting_lane;
    std::atomic<bool> finished{false};

    size_t blocked_in(const Queue::Lane* lane) const { return waiting_lane == lane ? 1 : 0; }
    // Runs the termination callback once and releases a waiting caller.
    void finish() {
        if (finished.exchange(true)) return;
        if (callback) callback(context);
        if (done) SetEvent(done);
    }
};

class CompletionMarker final : public Task {
public:
    explicit CompletionMarker(std::shared_ptr<TerminationState> state) : state_(std::move(state)) { control = true; }
    void run(const QueueRef&) override {
        state_->completion->wait_for_other_workers(state_->blocked_in(state_->completion));
        state_->finish();
    }
    void cancel(const QueueRef& queue) override { run(queue); }

private:
    std::shared_ptr<TerminationState> state_;
};

class WorkMarker final : public Task {
public:
    explicit WorkMarker(std::shared_ptr<TerminationState> state) : state_(std::move(state)) { control = true; }
    void run(const QueueRef&) override {
        state_->work->wait_for_other_workers(state_->blocked_in(state_->work));
        auto marker = std::unique_ptr<Task>(new (std::nothrow) CompletionMarker(state_));
        // If the marker cannot be queued, end the termination here.
        if (!marker || !state_->completion->push(std::move(marker), true)) state_->finish();
    }
    void cancel(const QueueRef& queue) override { run(queue); }

private:
    std::shared_ptr<TerminationState> state_;
};

} // namespace

// Not exported: reached through IXGameRuntimeCore slot 22. The handle stays open until
// XTaskQueueCloseHandle. With wait, this returns after the termination callback has run, so
// on a manual port another thread has to dispatch (the page warns that waiting on the thread
// that dispatches can deadlock). A composite queue refuses new submissions and runs its markers
// through the ports it forwards to; it does not terminate those queues.
HRESULT WINAPI bx_xtq_terminate(void* handle, bool wait, void* context, void (CALLBACK* callback)(void*)) {
    if (!handle) return E_INVALIDARG;
    auto queue = acquire_queue(handle);
    if (!queue) return E_HANDLE;
    std::shared_ptr<TerminationState> state;
    try {
        state = std::make_shared<TerminationState>();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    QueueRef work_queue = queue, completion_queue = queue;
    Port work_port = Port::work, completion_port = Port::completion;
    resolve_lane(work_queue, work_port);
    resolve_lane(completion_queue, completion_port);
    state->queue = queue;
    state->work = &work_queue->lanes[static_cast<uint32_t>(work_port)];
    state->completion = &completion_queue->lanes[static_cast<uint32_t>(completion_port)];
    state->context = context;
    state->callback = callback;
    state->done = wait ? CreateEventW(nullptr, TRUE, FALSE, nullptr) : nullptr;
    state->waiting_lane = wait ? tls_running_lane : nullptr;
    if (wait && !state->done) return HRESULT_FROM_WIN32(GetLastError());
    auto marker = std::unique_ptr<Task>(new (std::nothrow) WorkMarker(state));
    if (!marker) {
        if (state->done) CloseHandle(state->done);
        return E_OUTOFMEMORY;
    }
    queue->terminated.store(true);
    // A composite queue only forwards: its own lanes hold nothing to cancel.
    if (!queue->forward[0] && !queue->forward[1]) {
        for (auto& lane : queue->lanes) lane.terminate();
    }
    const HANDLE done = state->done;
    // A port that was closed refuses the marker: there is nothing left to dispatch on it, so
    // termination ends now (a waiting caller is released).
    if (!state->work->push(std::move(marker), false)) state->finish();
    if (wait) {
        WaitForSingleObject(done, INFINITE);
        CloseHandle(done);
    }
    return S_OK;
}

bool WINAPI XTaskQueueGetCurrentProcessTaskQueue(void** out) {
    if (!out) return false;
    *out = nullptr;
    const auto queue = acquire_queue(nullptr);
    if (!queue) return false;
    try {
        std::lock_guard lock(queues_mutex);
        *out = add_handle(queue);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

} // extern "C"
