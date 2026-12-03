/*
 * A stop the title cannot be killed into (#823): see stop_request.h.
 */
#include "stop_request.h"

#include "bx_log.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr DWORD kPollMs = 100;
/* How long the queues get to finish what they have. Work a healthy title submits takes
 * milliseconds; a queue still busy after this is stalled. */
constexpr DWORD kDrainLimitMs = 10000;
/* How long submissions already past the check get to return from the host. */
constexpr DWORD kInflightLimitMs = 5000;

/* How long after the stop request a drain that has not finished counts as a stall, even when a host
 * call of the drain itself does not return. */
constexpr DWORD kStallReportMs = kInflightLimitMs + kDrainLimitMs + 2000;

std::atomic<bool> g_stopping{false};
std::atomic<bool> g_stall_reported{false};
std::atomic<int> g_inflight{0};
std::mutex g_queues_lock;
std::vector<ID3D12CommandQueue*> g_queues;   // one reference each, kept for the process
std::string g_stop_file;

void log_line(bx_log_level_t level, const char* detail) { bx_log_emit(level, "d3d12_xs", "stop_request", detail); }

/* Tells the launcher the GPU is stalled (#823): creates BX_STOP_FILE + ".stalled", holding
 * `detail`. bx-cli then waits longer before any signal, so the title's own hang watchdog can end
 * the process instead of a kill that leaves it stuck exiting. Returns whether the file was made. */
bool report_stall(const char* detail) {
    const std::string marker = g_stop_file + kStallSuffix;
    HANDLE file = CreateFileA(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(file, detail, static_cast<DWORD>(std::strlen(detail)), &written, nullptr) &&
                    WriteFile(file, "\n", 1, &written, nullptr);
    CloseHandle(file);
    return ok;
}

/* Logs that the stop is left to the launcher, after telling it the GPU is stalled. Once. */
void leave_stalled(const char* what) {
    if (g_stall_reported.exchange(true)) return;
    const bool told = report_stall(what);
    char detail[320];
    std::snprintf(detail, sizeof(detail), "%s: the GPU is stalled; the stop is left to the launcher (%s)", what,
                  told ? "stall reported in the stop file's .stalled marker"
                       : "cannot create the .stalled marker; the launcher will not wait longer");
    log_line(BX_LOG_WARN, detail);
}

/* Waits for every remembered queue to finish its work. Returns how many did not, in time. */
int drain(char* detail, size_t detail_size) {
    std::vector<ID3D12CommandQueue*> queues;
    {
        std::lock_guard<std::mutex> guard(g_queues_lock);
        queues = g_queues;
    }
    struct Pending {
        ID3D12Fence* fence;
        HANDLE event;
    };
    std::vector<Pending> pending;
    int failed = 0;
    for (ID3D12CommandQueue* queue : queues) {
        ID3D12Device* device = nullptr;
        ID3D12Fence* fence = nullptr;
        HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (event && SUCCEEDED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) &&
            SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence))) &&
            SUCCEEDED(queue->Signal(fence, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event))) {
            pending.push_back({fence, event});
        } else {
            ++failed;
            if (fence) fence->Release();
            if (event) CloseHandle(event);
        }
        if (device) device->Release();
    }
    const ULONGLONG deadline = GetTickCount64() + kDrainLimitMs;
    for (const Pending& p : pending) {
        const ULONGLONG now = GetTickCount64();
        const DWORD left = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        if (WaitForSingleObject(p.event, left) != WAIT_OBJECT_0) ++failed;
    }
    // A fence still pending stays alive: the host may signal it later.
    for (const Pending& p : pending) {
        if (p.fence->GetCompletedValue() >= 1) {
            p.fence->Release();
            CloseHandle(p.event);
        }
    }
    std::snprintf(detail, detail_size, "%zu host queue(s), %d not drained within %lu ms", queues.size(), failed,
                  static_cast<unsigned long>(kDrainLimitMs));
    return failed;
}

/* Reports a stall when the drain has not decided in time, also when a host call of the drain
 * never returns. A drain that finishes later still ends the process. */
DWORD WINAPI stall_deadline(void*) {
    Sleep(kStallReportMs);
    char detail[96];
    std::snprintf(detail, sizeof(detail), "the drain did not finish within %lu ms of the stop request",
                  static_cast<unsigned long>(kStallReportMs));
    leave_stalled(detail);
    return 0;
}

DWORD WINAPI watch(void*) {
    while (GetFileAttributesA(g_stop_file.c_str()) == INVALID_FILE_ATTRIBUTES) Sleep(kPollMs);
    g_stopping.store(true);
    log_line(BX_LOG_INFO, "stop requested by the launcher: no further submissions; draining the host queues");
    if (HANDLE timer = CreateThread(nullptr, 0, stall_deadline, nullptr, 0, nullptr)) CloseHandle(timer);
    const ULONGLONG inflight_deadline = GetTickCount64() + kInflightLimitMs;
    while (g_inflight.load() > 0 && GetTickCount64() < inflight_deadline) Sleep(1);
    char detail[192];
    if (g_inflight.load() > 0) {
        std::snprintf(detail, sizeof(detail), "%d submission(s) still inside the host after %lu ms", g_inflight.load(),
                      static_cast<unsigned long>(kInflightLimitMs));
        leave_stalled(detail);
        return 0;
    }
    char drained[128];
    if (drain(drained, sizeof(drained)) != 0) {
        leave_stalled(drained);
        return 0;
    }
    std::snprintf(detail, sizeof(detail), "%s: no GPU work left; ending the process (exit %u)", drained, kStopExitCode);
    log_line(BX_LOG_INFO, detail);
    // TerminateProcess, not ExitProcess: the title's threads may hold locks or wait for work that
    // was dropped, and DLL detach would run the title's and the host's teardown on top of them.
    g_stall_reported.store(true);   // no stall report from here on
    TerminateProcess(GetCurrentProcess(), kStopExitCode);
    return 0;
}

bool enabled() {
    static const bool on = [] {
        char path[MAX_PATH];
        const DWORD n = GetEnvironmentVariableA("BX_STOP_FILE", path, sizeof(path));
        if (n == 0 || n >= sizeof(path)) return false;
        g_stop_file.assign(path, n);
        HANDLE thread = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr);
        if (!thread) {
            log_line(BX_LOG_WARN, "cannot start the stop-request watcher; a stop will be a kill");
            return false;
        }
        CloseHandle(thread);
        return true;
    }();
    return on;
}

} // namespace

bool bx_stop_begin_submission(ID3D12CommandQueue* queue) {
    if (!enabled()) return true;
    g_inflight.fetch_add(1);
    if (g_stopping.load()) {
        g_inflight.fetch_sub(1);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) log_line(BX_LOG_INFO, "a submission after the stop request is dropped (logged once)");
        return false;
    }
    if (queue) {
        std::lock_guard<std::mutex> guard(g_queues_lock);
        bool known = false;
        for (ID3D12CommandQueue* q : g_queues) known = known || q == queue;
        if (!known) {
            queue->AddRef();
            g_queues.push_back(queue);
        }
    }
    return true;
}

void bx_stop_submission_done() {
    if (enabled()) g_inflight.fetch_sub(1);
}
