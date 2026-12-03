/*
 * Conformance test: d3d12_xs counts the bytes it copies from title memory into host resources.
 *
 * Contract (this layer's own, #816): every ExecuteCommandLists counts as one submission, and
 * `title_copy_bytes` logs running byte totals per copy path at submissions 1, 2, 4, ... 1024 and
 * every 1024th after that. Two paths are exercised here, with sizes the test chooses:
 *   - bound_refresh: a vertex buffer bound from plain title memory (VirtualAlloc, no Direct3D
 *     resource) is copied to its host buffer at every submission of the list that binds it, so
 *     after N submissions of a 64 KiB binding the total is N x 64 KiB;
 *   - mapped_sync: a committed UPLOAD buffer the title keeps mapped sends the pages the CPU wrote
 *     since the last copy at every submission (#782): the test writes all 4 KiB of the buffer once
 *     after Map, so submission 1 adds exactly 4096, submission 2 (nothing written) adds nothing,
 *     and after Unmap the total stops growing.
 * Expected values come from these sizes and submission counts, not from the shim.
 *
 * Both are the copy path. Unified title memory (ADR 0011, on by default since ADR 0012) shares
 * such memory with the host instead of copying it, so the test turns it off (BX_UNIFIED_MEMORY=0)
 * before the shim reads the switch. The copy path stays as unified memory's fallback.
 *
 * Slots (Xbox-layout tables, ADR 0009): as in test_d3d12_title_memory_geometry.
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

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9;
constexpr int kListClose = 9, kListIASetVertexBuffers = 48;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

constexpr uint64_t kVertexBytes = 64 * 1024;
constexpr uint64_t kUploadBytes = 4096;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                   \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "FAIL: test_d3d12_title_copy_counters:%d: ", __LINE__);   \
            std::fprintf(stderr, __VA_ARGS__);                                             \
            std::fprintf(stderr, "\n");                                                    \
        }                                                                                  \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

struct QueueDescX {
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags, EngineOrPipeIndex, QueueIndex;
};
struct ListDescX {
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags, NodeMask, ResourceBarrierBatchSize;
};

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using CreateAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const ListDescX*, void*, void*, REFIID, void**);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using SetVbFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

std::string read_log() {
    char path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return {};
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0) text.append(buffer, got);
        std::fclose(f);
    }
    return text;
}

// The value of `key=` in the title_copy_bytes record for `submissions`, or -1 when there is none.
long long counter(const std::string& log, unsigned submissions, const char* key) {
    char needle[64];
    std::snprintf(needle, sizeof(needle), "submissions=%u ", submissions);
    size_t start = 0;
    while (start < log.size()) {
        size_t end = log.find('\n', start);
        if (end == std::string::npos) end = log.size();
        const std::string line = log.substr(start, end - start);
        if (line.find("\"event\":\"title_copy_bytes\"") != std::string::npos && line.find(needle) != std::string::npos) {
            const std::string k = std::string(" ") + key + "=";
            const size_t at = line.find(k);
            if (at == std::string::npos) return -1;
            return std::strtoll(line.c_str() + at + k.size(), nullptr, 10);
        }
        start = end + 1;
    }
    return -1;
}

} // namespace

int main() {
    if (GetEnvironmentVariableA("BX_LOG_FILE", nullptr, 0) == 0) {
        std::fprintf(stderr, "FAIL: test_d3d12_title_copy_counters: BX_LOG_FILE is not set; run through bx-cli run --log\n");
        return 1;
    }
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "0");   // the copy path is what is counted here
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_title_copy_counters: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    void* upload = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             __uuidof(ID3D12CommandAllocator), &allocator);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = kUploadBytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                   __uuidof(ID3D12Resource), &upload);
    CHECK(hr == S_OK && upload, "committed UPLOAD buffer hr=0x%08lx", static_cast<unsigned long>(hr));

    auto* vertex_memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, kVertexBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!queue || !allocator || !list || !fence || !upload || !vertex_memory) {
        std::fprintf(stderr, "FAIL: test_d3d12_title_copy_counters: setup\n");
        return 1;
    }

    // One list that binds 64 KiB of plain title memory as a vertex buffer. It records nothing
    // else, so each submission refreshes exactly that range.
    const D3D12_VERTEX_BUFFER_VIEW view{reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(vertex_memory),
                                        static_cast<UINT>(kVertexBytes), 16};
    slot<SetVbFn>(list, kListIASetVertexBuffers)(list, 0, 1, &view);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    UINT64 fence_value = 0;
    auto submit = [&]() {
        void* one[] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, one);
        ++fence_value;
        CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, fence_value) == S_OK, "queue Signal");
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, fence_value, done) == S_OK, "fence event");
        CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0, "GPU work completes");
        CloseHandle(done);
    };

    // Submissions 1 and 2: the upload buffer is mapped (a persistent map, as titles keep them).
    void* mapped = nullptr;
    const D3D12_RANGE nothing_read{0, 0};
    hr = slot<MapFn>(upload, kResMap)(upload, 0, &nothing_read, &mapped);
    CHECK(hr == S_OK && mapped, "upload Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (mapped) std::memset(mapped, 0x3C, static_cast<size_t>(kUploadBytes));   // every byte of the buffer, once
    submit();
    submit();
    // Submissions 3 and 4: unmapped, with nothing written.
    const D3D12_RANGE nothing_written{0, 0};
    slot<UnmapFn>(upload, kResUnmap)(upload, 0, &nothing_written);
    submit();
    submit();

    const std::string log = read_log();
    for (unsigned n : {1u, 2u, 4u}) {
        const long long bound = counter(log, n, "bound_refresh");
        CHECK(bound == static_cast<long long>(n * kVertexBytes),
              "after %u submissions bound_refresh=%lld, want %llu (%u x the 64 KiB binding)", n, bound,
              static_cast<unsigned long long>(n * kVertexBytes), n);
    }
    const long long sync1 = counter(log, 1, "mapped_sync"), sync2 = counter(log, 2, "mapped_sync");
    const long long sync4 = counter(log, 4, "mapped_sync");
    // What the CPU wrote is sent once: the buffer's 4 KiB at submission 1, nothing at submission 2.
    CHECK(sync1 == static_cast<long long>(kUploadBytes), "submission 1 sends the 4096 bytes written after Map (mapped_sync=%lld)",
          sync1);
    CHECK(sync2 == sync1, "submission 2 sends nothing: no page changed since (%lld -> %lld)", sync1, sync2);
    CHECK(sync4 == sync2, "unmapped, the buffer is no longer copied at submit (%lld -> %lld)", sync2, sync4);
    CHECK(counter(log, 3, "bound_refresh") == -1, "no record at submission 3 (logged at powers of two)");

    VirtualFree(vertex_memory, 0, MEM_RELEASE);
    for (void* object : {upload, fence, list, allocator, queue, dev}) slot<ReleaseFn>(object, kRelease)(object);
    std::printf("%s: test_d3d12_title_copy_counters (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
