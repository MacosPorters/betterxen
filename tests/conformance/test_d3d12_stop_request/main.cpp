/*
 * A stop request ends a GPU-busy process with no GPU work left (#823).
 *
 * On Apple Silicon, a process killed while the GPU still runs its work can stay in the kernel's
 * exit for good, holding wired GPU memory until reboot. So `bx-cli run` names a file in
 * BX_STOP_FILE and creates it to stop the guest. d3d12_xs then drops further submissions, waits
 * for its host queues to finish, and ends the process with exit code 143.
 *
 * The test runs itself twice. The child keeps a direct queue busy with large buffer copies, each
 * submission waiting only for the one before the last. The parent points BX_STOP_FILE at a file of
 * its own, starts the child, lets it submit for 3 s, creates the file and expects:
 *   1. the child ends within 30 s, with exit code 143;
 *   2. the child's log has the stop request, the drain of its queue, and "no GPU work left";
 *   3. no stall marker (BX_STOP_FILE + ".stalled") was written.
 * The parent never kills the child. If the child is still running after 30 s (no stop request
 * support), the parent creates a second file the child polls itself, so the child stops submitting,
 * waits for its own work and returns; the test then fails.
 *
 * Then a stalled queue: a second child submits one empty list, then makes its queue wait for a
 * fence that only the child's own helper thread signals, once the quit file appears. A drain fence
 * queued behind that wait cannot complete. The parent stops it the same way and expects:
 *   4. the stall marker appears within 30 s of the stop request, while the child is still running
 *      (d3d12_xs told the launcher the GPU is stalled and did not end the process);
 *   5. once the parent creates the quit file, the child releases its queue and returns 0 itself;
 *   6. the log says the GPU is stalled and that the stall was reported.
 *
 * Device: D3D12XboxCreateDevice with an all-zero parameter block gives the PC-layout device.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

alignas(8) const unsigned char kCreateParams[80] = {};
constexpr UINT64 kCopyBytes = 64ull << 20;
constexpr int kCopiesPerList = 8;
constexpr DWORD kChildLimitMs = 30000;
constexpr DWORD kStopExitCode = 143;

std::string temp_file(const char* name) {
    char dir[MAX_PATH];
    const DWORD n = GetTempPathA(sizeof(dir), dir);
    std::string path = n ? std::string(dir, n) : std::string(".\\");
    char suffix[64];
    std::snprintf(suffix, sizeof(suffix), "bx-stop-test-%lu-%s", static_cast<unsigned long>(GetCurrentProcessId()), name);
    return path + suffix;
}

bool exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string read_file(const char* path) {
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0) text.append(buffer, got);
        std::fclose(f);
    }
    return text;
}

D3D12_RESOURCE_DESC buffer_desc(UINT64 size) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

/* The child: submits copies until its quit file appears, then waits for its work and returns 1.
 * With stop request support it never gets there: d3d12_xs ends it with exit code 143. */
int child(const char* quit_file) {
    ID3D12Device* device = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, kCreateParams, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    if (FAILED(hr) || !device) {
        std::printf("child: device hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return 2;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocators[2] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    ID3D12Resource* buffers[2] = {};
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const D3D12_RESOURCE_DESC desc = buffer_desc(kCopyBytes);
    hr = device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    for (auto*& a : allocators) {
        if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&a));
    }
    if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&list));
    if (SUCCEEDED(hr)) hr = list->Close();
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    for (auto*& b : buffers) {
        if (SUCCEEDED(hr)) hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&b));
    }
    if (FAILED(hr)) {
        std::printf("child: setup hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return 2;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::printf("child: submitting\n");
    UINT64 value = 0;
    while (!exists(quit_file)) {
        // Allocator value%2 was last used by submission value-1; wait for it before reuse.
        if (value >= 2 && fence->GetCompletedValue() < value - 1) {
            fence->SetEventOnCompletion(value - 1, event);
            WaitForSingleObject(event, INFINITE);
        }
        ID3D12CommandAllocator* allocator = allocators[value % 2];
        allocator->Reset();
        list->Reset(allocator, nullptr);
        for (int i = 0; i < kCopiesPerList; ++i) list->CopyBufferRegion(buffers[(i + 1) % 2], 0, buffers[i % 2], 0, kCopyBytes);
        list->Close();
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        queue->Signal(fence, ++value);
    }
    fence->SetEventOnCompletion(value, event);
    WaitForSingleObject(event, INFINITE);
    std::printf("child: quit file seen after %llu submissions; no stop request ended this process\n",
                static_cast<unsigned long long>(value));
    return 1;
}

struct Gate {
    ID3D12Fence* fence;
    const char* quit_file;
};

DWORD WINAPI release_gate(void* param) {
    const Gate* gate = static_cast<const Gate*>(param);
    std::printf("stalled child: release thread running\n");
    while (!exists(gate->quit_file)) Sleep(50);
    std::printf("stalled child: quit file seen; signalling the gate fence\n");
    gate->fence->Signal(1);   // from the CPU: the queue's wait ends
    std::printf("stalled child: gate fence signalled\n");
    return 0;
}

bool wait_fence(ID3D12Fence* fence, UINT64 value, HANDLE event, DWORD limit_ms) {
    if (fence->GetCompletedValue() >= value) return true;
    fence->SetEventOnCompletion(value, event);
    return WaitForSingleObject(event, limit_ms) == WAIT_OBJECT_0;
}

/* The stalled child: its one queue waits for a fence nobody signals until the quit file appears,
 * so a stop request cannot drain it. Returns 0 once it released and finished its queue itself. */
int stalled_child(const char* quit_file) {
    ID3D12Device* device = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, kCreateParams, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    if (FAILED(hr) || !device) {
        std::printf("stalled child: device hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return 2;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* done = nullptr;
    ID3D12Fence* gate = nullptr;
    hr = device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&allocator));
    if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&list));
    if (SUCCEEDED(hr)) hr = list->Close();
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&done));
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&gate));
    if (FAILED(hr)) {
        std::printf("stalled child: setup hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return 2;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    // One submission, so d3d12_xs knows the queue and drains it on a stop request.
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(done, 1);
    if (!wait_fence(done, 1, event, 10000)) {
        std::printf("stalled child: the first submission did not finish\n");
        return 2;
    }
    Gate release{gate, quit_file};
    HANDLE thread = CreateThread(nullptr, 0, release_gate, &release, 0, nullptr);
    if (!thread) {
        std::printf("stalled child: cannot start the release thread\n");
        return 2;
    }
    queue->Wait(gate, 1);
    std::printf("stalled child: the queue waits for a fence nobody signals until the quit file\n");
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
    queue->Signal(done, 2);
    const bool finished = wait_fence(done, 2, event, 30000);
    std::printf("stalled child: queue released, %s\n", finished ? "its work finished" : "its work did not finish in 30 s");
    return finished ? 0 : 3;
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && std::strcmp(argv[1], "child") == 0) return child(argv[2]);
    if (argc >= 3 && std::strcmp(argv[1], "stalled") == 0) return stalled_child(argv[2]);

    int failed = 0, checks = 0;
    auto check = [&](bool ok, const char* what) {
        ++checks;
        if (!ok) {
            ++failed;
            std::fprintf(stderr, "FAIL: test_d3d12_stop_request: %s\n", what);
        }
    };

    const std::string stop_file = temp_file("stop");
    const std::string quit_file = temp_file("quit");
    DeleteFileA(stop_file.c_str());
    DeleteFileA(quit_file.c_str());
    SetEnvironmentVariableA("BX_STOP_FILE", stop_file.c_str());   // the child's, not the launcher's

    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof(self));
    std::string command = std::string("\"") + self + "\" child \"" + quit_file + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        std::fprintf(stderr, "FAIL: test_d3d12_stop_request: cannot start the child (%lu)\n", GetLastError());
        return 1;
    }
    Sleep(3000);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    if (code != STILL_ACTIVE) {
        std::fprintf(stderr, "FAIL: test_d3d12_stop_request: the child ended before the stop request (exit %lu)\n", code);
        return 1;
    }
    const ULONGLONG requested = GetTickCount64();
    if (FILE* f = std::fopen(stop_file.c_str(), "wb")) {
        std::fputs("stop\n", f);
        std::fclose(f);
    }
    const bool ended = WaitForSingleObject(pi.hProcess, kChildLimitMs) == WAIT_OBJECT_0;
    check(ended, "the child ends itself within 30 s of the stop request");
    if (!ended) {
        if (FILE* f = std::fopen(quit_file.c_str(), "wb")) std::fclose(f);
        WaitForSingleObject(pi.hProcess, INFINITE);   // the child waits for its own work; never killed
    }
    GetExitCodeProcess(pi.hProcess, &code);
    std::printf("child exit code %lu, %llu ms after the stop request\n", code,
                static_cast<unsigned long long>(GetTickCount64() - requested));
    check(code == kStopExitCode, "the child's exit code is 143, a drained stop");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    char log_path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", log_path, sizeof(log_path));
    if (n && n < sizeof(log_path)) {
        const std::string log = read_file(log_path);
        check(log.find("stop requested by the launcher") != std::string::npos, "the log has the stop request");
        check(log.find("1 host queue(s), 0 not drained") != std::string::npos, "the log has the child's queue drained");
        check(log.find("no GPU work left") != std::string::npos, "the log says the process ended with no GPU work left");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }
    check(!exists(stop_file + ".stalled"), "a drained stop writes no stall marker");
    DeleteFileA(stop_file.c_str());
    DeleteFileA(quit_file.c_str());

    // A queue that cannot drain.
    const std::string stall_stop = temp_file("stall-stop");
    const std::string stall_marker = stall_stop + ".stalled";
    const std::string stall_quit = temp_file("stall-quit");
    DeleteFileA(stall_stop.c_str());
    DeleteFileA(stall_marker.c_str());
    DeleteFileA(stall_quit.c_str());
    SetEnvironmentVariableA("BX_STOP_FILE", stall_stop.c_str());
    command = std::string("\"") + self + "\" stalled \"" + stall_quit + "\"";
    STARTUPINFOA ssi{};
    ssi.cb = sizeof(ssi);
    PROCESS_INFORMATION spi{};
    if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &ssi, &spi)) {
        std::fprintf(stderr, "FAIL: test_d3d12_stop_request: cannot start the stalled child (%lu)\n", GetLastError());
        return 1;
    }
    Sleep(2000);
    GetExitCodeProcess(spi.hProcess, &code);
    if (code != STILL_ACTIVE) {
        std::fprintf(stderr, "FAIL: test_d3d12_stop_request: the stalled child ended before the stop request (exit %lu)\n", code);
        return 1;
    }
    const ULONGLONG stall_requested = GetTickCount64();
    if (FILE* f = std::fopen(stall_stop.c_str(), "wb")) {
        std::fputs("stop\n", f);
        std::fclose(f);
    }
    bool marked = false;
    while (!(marked = exists(stall_marker)) && GetTickCount64() - stall_requested < kChildLimitMs &&
           WaitForSingleObject(spi.hProcess, 100) == WAIT_TIMEOUT) {
    }
    const bool alive_when_marked = marked && WaitForSingleObject(spi.hProcess, 0) == WAIT_TIMEOUT;
    std::printf("stall marker %s %llu ms after the stop request (stop file %s)\n", marked ? "written" : "not written",
                static_cast<unsigned long long>(GetTickCount64() - stall_requested),
                exists(stall_stop) ? "present" : "missing");
    check(marked, "a stop that cannot drain its queue writes the stall marker within 30 s");
    check(alive_when_marked, "the stalled child is still running when the marker appears (it did not end itself)");
    if (FILE* f = std::fopen(stall_quit.c_str(), "wb")) std::fclose(f);
    const bool stall_ended = WaitForSingleObject(spi.hProcess, kChildLimitMs) == WAIT_OBJECT_0;
    check(stall_ended, "the stalled child ends itself within 30 s of its queue being released");
    if (!stall_ended) WaitForSingleObject(spi.hProcess, INFINITE);   // never killed
    GetExitCodeProcess(spi.hProcess, &code);
    std::printf("stalled child exit code %lu\n", code);
    check(code == 0, "the stalled child returns 0 itself once released (not 143: no drained stop)");
    CloseHandle(spi.hThread);
    CloseHandle(spi.hProcess);
    if (n && n < sizeof(log_path)) {
        const std::string log = read_file(log_path);
        check(log.find("1 host queue(s), 1 not drained") != std::string::npos, "the log has the child's queue not drained");
        check(log.find("the GPU is stalled") != std::string::npos, "the log says the GPU is stalled");
        check(log.find("stall reported in the stop file's .stalled marker") != std::string::npos,
              "the log says the stall was reported to the launcher");
    }
    DeleteFileA(stall_stop.c_str());
    DeleteFileA(stall_marker.c_str());
    DeleteFileA(stall_quit.c_str());
    if (failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_stop_request (%d of %d checks failed)\n", failed, checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_stop_request (%d of %d checks passed)\n", checks, checks);
    return 0;
}
