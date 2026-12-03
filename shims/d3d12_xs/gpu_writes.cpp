/*
 * GPU value writes and waits in title memory (ADR 0009, #773).
 *
 * Write32/64BitValueBottomOfPipeX and ...TopOfPipeX record "when the GPU reaches this point, store
 * this value at this address"; Wait32/64BitValueX "the GPU waits here until the value at this
 * address meets the comparison". On the console the address is title memory, and both take effect
 * at their position in the command list. Here writes are stored and value waits checked by the CPU
 * on title memory (a wait on a fence slot is a host queue Wait instead), so:
 *
 *  - An Execute whose lists carry no writes or waits goes to the host unchanged.
 *  - Otherwise the submission is split at list boundaries. A list's waits come before it: the
 *    host queue waits on a fence (a fence slot itself when the address is one, or a fence this
 *    file signals once the CPU sees the value in title memory). A list's writes come after it:
 *    the queue signals a fence when it has finished the list, and the values are stored then.
 *  - The stores and the memory checks are done by one worker thread per host queue, in
 *    submission order, so the Execute call returns at once: CPU and GPU overlap as on the console.
 *    A wait the worker cannot satisfy within 10 s is released anyway (logged), as is a GPU fence
 *    that does not complete; a host queue never stays blocked for good.
 *
 * Writes into unified title memory (ADR 0011) are recorded in the list instead: when the address
 * has a host buffer that is the title's memory (a placed buffer or a cover, unified_memory.h), the
 * write is recorded there and then with WriteBufferImmediate, which the PC contract runs in order
 * with the list's other work, and the CPU stores nothing. A 64-bit value is two 32-bit writes, low
 * half first (a reader that compares a rising counter sees it late, never early). Both top- and
 * bottom-of-pipe writes use the DEFAULT mode: a marker mode may be written later or not at all
 * (the PC documentation leaves markers to the layer), and a write after the work in front of it
 * is what a reader of a top-of-pipe value accepts too. Not recorded in the list, and stored by
 * the CPU as below: a fence slot (its host fence is signalled with the store), a write recorded
 * after a wait or after a CPU-stored write in the same list (it must not land before either), an
 * address without such a buffer, and every write when unified memory is off or
 * BX_GPU_WRITES_IN_LIST=0. The host buffer a recorded write names is referenced from the
 * recording until the list is reset or released, and again by each submission of the list until
 * the host queue has finished it, so neither a re-executed list nor work still in flight names a
 * buffer released after a remap (unified_memory.h releases its covers some submissions later).
 *
 * Accepted difference for CPU-stored writes: a host command list cannot be split once recorded,
 * so inside one list such a write is stored at the list's end, and a wait is placed at the list's start when no write was
 * recorded before it in that list, or at the list's end (after that list's writes are stored) when
 * one was. A write is never seen before the work in front of it. A wait recorded after a write
 * stays after it: a two-queue handshake, where one list writes then waits for the other queue
 * while the other waits then writes, completes instead of each queue holding the other for the
 * 10 s release (target build, #806 follow-up). Writes recorded after such a wait are stored only
 * once it holds. The price is that GPU work recorded after such a wait in the same list may run
 * before the wait holds.
 */
#include "xbox_facade.h"

#include "console_pipelines.h"
#include "stop_request.h"
#include "title_memory.h"
#include "unified_memory.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace {

struct Write {
    uint64_t address;
    uint64_t value;
    bool wide;
    bool wait = false;                  // Wait*BitValueX: value is the reference
    bool in_list = false;               // a write recorded in the host list: only its place is kept
    D3D12_COMPARISON_FUNC compare = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    uint64_t mask = ~0ull;
};

struct ListWrites {
    ID3D12GraphicsCommandList* list;
    std::vector<Write> writes;
    std::vector<ID3D12Resource*> held;   // host buffers the list's recorded writes name (referenced)
};

std::mutex g_lock;
std::vector<ListWrites> g_lists;

ListWrites* find_locked(ID3D12GraphicsCommandList* list) {
    for (ListWrites& entry : g_lists) {
        if (entry.list == list) return &entry;
    }
    return nullptr;
}

bool writable(uint64_t address, size_t size) {
    return bx_title_memory_present(address, size, true);
}

void record(void* self, const Write& op) {
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    std::lock_guard<std::mutex> guard(g_lock);
    ListWrites* entry = find_locked(list);
    if (!entry) {
        g_lists.push_back({list, {}, {}});
        entry = &g_lists.back();
    }
    entry->writes.push_back(op);
}

// Whether writes may be recorded in the list (BX_GPU_WRITES_IN_LIST=0 turns it off).
bool in_list_wanted() {
    static const bool wanted = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("BX_GPU_WRITES_IN_LIST", v, sizeof(v)) == 1 && v[0] == '0');
    }();
    return wanted;
}

// Records the write in `list` itself when its address is unified title memory (see the top of the
// file). False when it is to be stored by the CPU instead.
bool write_in_list(ID3D12GraphicsCommandList* list, uint64_t address, uint64_t value, bool wide) {
    if (!in_list_wanted() || !bx_unified_enabled() || (address & 3) || bx_xbox_fence_slot(address, nullptr)) return false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (ListWrites* entry = find_locked(list)) {
            for (const Write& w : entry->writes) {
                // A write after a wait waits for it; a write after a CPU-stored write would land
                // before it (that one is stored at the list's end).
                if (w.wait || !w.in_list) return false;
            }
        }
    }
    const UINT bytes = wide ? 8 : 4;
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    ID3D12Resource* buffer = nullptr;
    if (!bx_xbox_title_memory_gpu_va(address, bytes, &host, &buffer)) return false;
    ID3D12GraphicsCommandList2* list2 = nullptr;
    if (FAILED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), reinterpret_cast<void**>(&list2))) || !list2) {
        if (buffer) buffer->Release();
        return false;
    }
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[2] = {{host, static_cast<UINT>(value)}, {host + 4, static_cast<UINT>(value >> 32)}};
    list2->WriteBufferImmediate(wide ? 2 : 1, params, nullptr);
    list2->Release();
    if (buffer) {
        std::lock_guard<std::mutex> guard(g_lock);
        ListWrites* entry = find_locked(list);
        if (!entry) {
            g_lists.push_back({list, {}, {}});
            entry = &g_lists.back();
        }
        bool have = false;
        for (ID3D12Resource* r : entry->held) have = have || r == buffer;
        if (have) {
            buffer->Release();
        } else {
            entry->held.push_back(buffer);
        }
    }
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "gpu_value_writes",
                    "Write*BitValue*X into unified title memory are recorded in the command list (WriteBufferImmediate), "
                    "in order with its work; BX_GPU_WRITES_IN_LIST=0 stores them by the CPU after the list");
    }
    return true;
}

void record(void* self, uint64_t address, uint64_t value, bool wide) {
    Write op{address, value, wide};
    op.in_list = write_in_list(bx_xbox_host<ID3D12GraphicsCommandList>(self), address, value, wide);
    record(self, op);
}

bool satisfied(const Write& w) {
    const uint64_t raw = w.wide ? reinterpret_cast<const std::atomic<uint64_t>*>(w.address)->load()
                                : reinterpret_cast<const std::atomic<uint32_t>*>(w.address)->load();
    const uint64_t v = raw & w.mask;
    switch (w.compare) {
    case D3D12_COMPARISON_FUNC_NEVER: return false;
    case D3D12_COMPARISON_FUNC_LESS: return v < w.value;
    case D3D12_COMPARISON_FUNC_EQUAL: return v == w.value;
    case D3D12_COMPARISON_FUNC_LESS_EQUAL: return v <= w.value;
    case D3D12_COMPARISON_FUNC_GREATER: return v > w.value;
    case D3D12_COMPARISON_FUNC_NOT_EQUAL: return v != w.value;
    case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return v >= w.value;
    default: return true;
    }
}

constexpr DWORD kLimitMs = 10000;

void store(const Write& w) {
    if (!writable(w.address, w.wide ? 8 : 4)) {
        static std::atomic<int> bad{0};
        if (bad.fetch_add(1) < 8) {
            char detail[96];
            std::snprintf(detail, sizeof(detail), "address 0x%llx is not writable title memory; value dropped",
                          static_cast<unsigned long long>(w.address));
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_writes", detail);
        }
        return;
    }
    if (w.wide) {
        reinterpret_cast<std::atomic<uint64_t>*>(w.address)->store(w.value, std::memory_order_release);
    } else {
        reinterpret_cast<std::atomic<uint32_t>*>(w.address)->store(static_cast<uint32_t>(w.value), std::memory_order_release);
    }
    ID3D12Fence* fence = nullptr;
    if (w.wide && bx_xbox_fence_slot(w.address, &fence)) fence->Signal(w.value);
}

// Waits on the CPU for `w` to hold in title memory, without spinning a core: a few yields, then
// 1 ms sleeps. False after kLimitMs.
bool poll(const Write& w) {
    const ULONGLONG start = GetTickCount64();
    for (unsigned n = 0; !satisfied(w); ++n) {
        if (GetTickCount64() - start > kLimitMs) return false;
        if (n < 64) {
            SwitchToThread();
        } else {
            Sleep(1);
        }
    }
    return true;
}

// One per host queue that carried a write or a wait.
struct QueueState {
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Fence* gpu = nullptr;     // signalled by the queue after a list that carries writes
    uint64_t gpu_value = 0;
    ID3D12Fence* cpu = nullptr;     // signalled by the worker once a memory wait holds
    uint64_t cpu_value = 0;
    std::mutex submit;              // keeps one Execute's splits, signals and items together

    struct Item {
        bool is_wait = false;
        uint64_t value = 0;         // gpu value to wait for (writes) or cpu value to signal (wait)
        std::vector<Write> writes;  // in list order
        Write wait{};
        std::vector<ID3D12Resource*> release;   // released once the GPU has reached `value`
    };
    std::mutex items_lock;
    std::condition_variable ready;
    std::deque<Item> items;

    void push(Item item) {
        {
            std::lock_guard<std::mutex> guard(items_lock);
            items.push_back(std::move(item));
        }
        ready.notify_one();
    }

    void run() {
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (;;) {
            Item item;
            {
                std::unique_lock<std::mutex> guard(items_lock);
                ready.wait(guard, [this] { return !items.empty(); });
                item = std::move(items.front());
                items.pop_front();
            }
            if (item.is_wait) {
                if (!poll(item.wait)) {
                    char detail[128];
                    std::snprintf(detail, sizeof(detail), "wait on 0x%llx not satisfied after 10 s; the queue goes on",
                                  static_cast<unsigned long long>(item.wait.address));
                    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_wait", detail);
                }
                cpu->Signal(item.value);
                continue;
            }
            bool done = gpu->GetCompletedValue() >= item.value;
            if (!done && event && SUCCEEDED(gpu->SetEventOnCompletion(item.value, event))) {
                done = WaitForSingleObject(event, kLimitMs) == WAIT_OBJECT_0;
            }
            if (!done && !item.writes.empty()) {
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_writes",
                            "the host GPU did not finish a list carrying writes within 10 s; values stored anyway");
            }
            for (const Write& w : item.writes) store(w);
            if (done) {
                for (ID3D12Resource* r : item.release) r->Release();
            } else if (!item.release.empty()) {
                // Work that may still name them is not known to be finished: kept, not released.
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_writes",
                            "the host GPU did not finish a submission within 10 s; the buffers its recorded writes name are kept");
            }
        }
    }
};

std::mutex g_states_lock;
std::vector<QueueState*> g_states;   // never freed: a worker may still run for a queue being released

QueueState* state_for(ID3D12CommandQueue* queue) {
    std::lock_guard<std::mutex> guard(g_states_lock);
    for (QueueState* s : g_states) {
        if (s->queue == queue) return s;
    }
    ID3D12Device* device = nullptr;
    if (FAILED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) return nullptr;
    auto* s = new QueueState;
    s->queue = queue;
    const bool ok =
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&s->gpu))) &&
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&s->cpu)));
    device->Release();
    if (!ok) {
        if (s->gpu) s->gpu->Release();
        if (s->cpu) s->cpu->Release();
        delete s;
        return nullptr;
    }
    std::thread([s] { s->run(); }).detach();
    g_states.push_back(s);
    return s;
}

// A list's wait, before the list: a host Wait on the fence slot itself when the address is one
// and the comparison is >= on the whole value; otherwise on this queue's CPU fence, which the
// worker signals once the value holds.
void enqueue_wait(QueueState* s, const Write& w) {
    ID3D12Fence* fence = nullptr;
    if (w.wide && w.compare == D3D12_COMPARISON_FUNC_GREATER_EQUAL && w.mask == ~0ull && bx_xbox_fence_slot(w.address, &fence)) {
        s->queue->Wait(fence, w.value);
        return;
    }
    if (!writable(w.address, w.wide ? 8 : 4)) {
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_wait", "wait address is not title memory; wait skipped");
        return;
    }
    QueueState::Item item;
    item.is_wait = true;
    item.value = ++s->cpu_value;
    item.wait = w;
    s->queue->Wait(s->cpu, item.value);
    s->push(std::move(item));
}

void execute(void* self, UINT count, ID3D12CommandList* const* lists) {
    auto* queue = bx_xbox_host<ID3D12CommandQueue>(self);
    BxXboxUnwrapArray<ID3D12CommandList> host(lists, count);
    if (!host.ok()) return;
    const BxStopSubmission stop(queue);   // #823: nothing reaches the host after a stop request
    if (!stop.allowed()) return;
    bx_xbox_placed_note_submission();   // releases implicit shadows replaced long enough ago (#782)
    bx_unified_note_submission();       // and shared buffers whose memory the title has remapped
    std::vector<std::vector<Write>> ops(count);
    bool any = false;
    std::vector<ID3D12Resource*> holds;   // referenced for this submission, released when the queue has finished it
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (UINT i = 0; i < count; ++i) {
            if (ListWrites* entry = find_locked(static_cast<ID3D12GraphicsCommandList*>(static_cast<void*>(host.data()[i])))) {
                ops[i] = entry->writes;
                for (const Write& w : ops[i]) any = any || w.wait || !w.in_list;   // in-list writes need nothing here
                for (ID3D12Resource* r : entry->held) {
                    r->AddRef();
                    holds.push_back(r);
                }
            }
        }
    }
    bx_xbox_sync_mapped_buffers();
    bx_xbox_refresh_bound_memory(host.data(), count);
    bx_console_submit(queue, host.data(), count);
    struct Submitted {   // on every return below, after the lists reach the host queue
        ID3D12CommandQueue* queue;
        ~Submitted() { bx_console_submitted(queue); }
    } submitted{queue};
    bx_title_copy_note_submission();
    QueueState* s = any || !holds.empty() ? state_for(queue) : nullptr;
    if (!s) {
        if (any) bx_log_emit(BX_LOG_WARN, "d3d12_xs", "gpu_value_writes", "no fences for this queue; writes and waits dropped");
        // Without a fence the held buffers are never known to be free: their references are kept.
        queue->ExecuteCommandLists(count, host.data());
        return;
    }
    static std::atomic<bool> logged{false};
    if (any && !logged.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "gpu_value_writes",
                    "submissions with Write*/Wait*BitValue*X are split at their lists: waits hold the host queue, "
                    "writes are stored when the host GPU has finished their list");
    }
    std::lock_guard<std::mutex> guard(s->submit);
    UINT start = 0;
    for (UINT i = 0; i < count; ++i) {
        // In recording order: waits before the list's first write go in front of the list; the
        // writes and any later waits go after it, the writes first. A write recorded in the list
        // counts for the place of the waits after it, and is not stored.
        bool has_pre_wait = false, has_write = false, has_cpu_write = false, has_post_wait = false;
        for (const Write& w : ops[i]) {
            if (!w.wait) {
                has_write = true;
                has_cpu_write = has_cpu_write || !w.in_list;
            } else if (has_write) {
                has_post_wait = true;
            } else {
                has_pre_wait = true;
            }
        }
        if (has_pre_wait) {
            if (i > start) queue->ExecuteCommandLists(i - start, host.data() + start);
            start = i;
            for (const Write& w : ops[i]) {
                if (!w.wait) break;
                enqueue_wait(s, w);
            }
        }
        if (has_cpu_write || has_post_wait) {
            queue->ExecuteCommandLists(i + 1 - start, host.data() + start);
            start = i + 1;
            // The writes up to the list's first later wait are stored when the GPU has finished
            // the list; each later wait follows, and the writes recorded after it are stored only
            // once it holds (same GPU fence value: the list is already done by then).
            const uint64_t done = ++s->gpu_value;
            queue->Signal(s->gpu, done);
            QueueState::Item item;
            item.value = done;
            bool seen_write = false;
            for (const Write& w : ops[i]) {
                if (!w.wait) {
                    seen_write = true;
                    if (!w.in_list) item.writes.push_back(w);
                } else if (seen_write) {
                    if (!item.writes.empty()) s->push(std::move(item));
                    item = QueueState::Item{};
                    item.value = done;
                    enqueue_wait(s, w);
                }
            }
            if (!item.writes.empty()) s->push(std::move(item));
        }
    }
    if (start < count) queue->ExecuteCommandLists(count - start, host.data() + start);
    if (!holds.empty()) {
        const uint64_t done = ++s->gpu_value;
        queue->Signal(s->gpu, done);
        QueueState::Item item;
        item.value = done;
        item.release = std::move(holds);
        s->push(std::move(item));
    }
}

} // namespace

void bx_xbox_gpu_writes_reset(IUnknown* host_list) {
    std::vector<ID3D12Resource*> held;   // submissions still in flight hold their own references
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_lists.size(); ++i) {
            if (static_cast<IUnknown*>(g_lists[i].list) == host_list) {
                held = std::move(g_lists[i].held);
                g_lists[i] = std::move(g_lists.back());
                g_lists.pop_back();
                break;
            }
        }
    }
    for (ID3D12Resource* r : held) r->Release();
}

extern "C" {

void STDMETHODCALLTYPE bx_xbox_list_write32_bop_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write32BitValueBottomOfPipeX");
    record(self, address, value, false);
}
void STDMETHODCALLTYPE bx_xbox_list_write64_bop_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value, UINT, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write64BitValueBottomOfPipeX");
    record(self, address, value, true);
}
void STDMETHODCALLTYPE bx_xbox_list_write32_top_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT value, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write32BitValueTopOfPipeX");
    record(self, address, value, false);
}
void STDMETHODCALLTYPE bx_xbox_list_write64_top_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 value, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Write64BitValueTopOfPipeX");
    record(self, address, value, true);
}

void STDMETHODCALLTYPE bx_xbox_list_wait64_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_COMPARISON_FUNC compare,
                                              UINT64 reference, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Wait64BitValueX");
    Write op{address, reference, true};
    op.wait = true;
    op.compare = compare;
    record(self, op);
}
void STDMETHODCALLTYPE bx_xbox_list_wait32_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS address, D3D12_COMPARISON_FUNC compare,
                                              UINT reference, UINT mask, UINT) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Wait32BitValueX");
    Write op{address, reference, false};
    op.wait = true;
    op.compare = compare;
    op.mask = mask;
    record(self, op);
}

void STDMETHODCALLTYPE bx_xbox_queue_execute_command_lists(void* self, UINT count, ID3D12CommandList* const* lists) {
    BX_D3D_TRACE("XboxCommandQueue", "ExecuteCommandLists");
    execute(self, count, lists);
}

void STDMETHODCALLTYPE bx_xbox_queue_execute_command_lists2_x(void* self, UINT count, ID3D12CommandList* const* lists,
                                                              UINT64 token, UINT flags) {
    BX_D3D_TRACE("XboxCommandQueue", "ExecuteCommandLists2X");
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        char detail[128];
        std::snprintf(detail, sizeof(detail), "frame token and kickoff flags (first: token=%llu flags=0x%x) not used by the host",
                      static_cast<unsigned long long>(token), flags);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "execute_command_lists2_x", detail);
    }
    execute(self, count, lists);
}

} // extern "C"
