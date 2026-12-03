/*
 * Conformance test: buffers a title keeps mapped reach the GPU whatever their size, by the pages
 * the CPU changed, and a Map with a null read range keeps what the title wrote (#782).
 *
 * Contract (the console's memory model; D3D12 Map/Unmap documentation): a committed buffer's Map
 * returns its memory, which on the console the CPU and GPU share. A title keeps upload and readback
 * buffers mapped for their whole life and writes through the pointer at any time; what it wrote
 * before a submission is what that submission's GPU work reads, and GPU results are what a later
 * Map with a read range shows.
 *
 * With unified memory off (BX_UNIFIED_MEMORY=0, set here before the device is made) d3d12_xs keeps
 * a host copy of every such buffer. Before this change it copied every mapped buffer of up to
 * 16 MiB whole before each submission and never copied a larger one, and Map with a null read
 * range copied the host copy over the whole of title memory, losing what the title had written
 * through its pointer since the last submission.
 *
 * The program makes three committed buffers: W (UPLOAD, 32 MiB) and G (READBACK, 32 MiB), both kept
 * mapped from creation on, and R (READBACK, 64 KiB) for reading results. Expected, from the
 * program alone:
 *   1. bytes written through W's pointer at offset 100 and at offset 20 MiB are what GPU copies out
 *      of W read at the next submission;
 *   2. bytes written at W + 20 MiB, then a second Map of W with a null read range: the bytes are
 *      still there after Map, and the GPU reads them;
 *   3. bytes written through G's pointer at 1 MiB reach the GPU; a GPU copy into G at 24 MiB shows
 *      at G + 24 MiB after a Map with that read range, also after a further submission (the sync
 *      does not overwrite GPU results in pages the CPU did not write);
 *   4. the shim's `title_memory_sync` line of the first submission scanned both 32 MiB buffers
 *      (largest=33554432) and sent exactly the two 4 KiB pages written (sent_bytes=8192).
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX, 73 CreateCommandListX;
 * resource 8 Map, 9 Unmap; command list 9 Close, 10 Reset, 15 CopyBufferRegion; queue
 * 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9;
constexpr int kListClose = 9, kListReset = 10, kListCopyBufferRegion = 15;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT64 kBig = 32ull << 20;
constexpr UINT64 kSmall = 64 * 1024;
constexpr UINT64 kPage = 4096;
constexpr UINT64 kAt20 = 20ull << 20, kAt1 = 1ull << 20, kAt24 = 24ull << 20;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::fprintf(stderr, "FAIL: test_d3d12_mapped_buffer_sync:%d: ", __LINE__);     \
            std::fprintf(stderr, __VA_ARGS__);                                              \
            std::fprintf(stderr, "\n");                                                     \
        }                                                                                   \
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
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

D3D12_RESOURCE_DESC buffer_desc(UINT64 width) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = width;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

uint8_t pattern(UINT64 i, unsigned seed) { return static_cast<uint8_t>(i * 13 + seed * 71 + (i >> 8) * 5 + 3); }
void fill(uint8_t* at, UINT64 n, unsigned seed) {
    for (UINT64 i = 0; i < n; ++i) at[i] = pattern(i, seed);
}
UINT64 wrong(const uint8_t* at, UINT64 n, unsigned seed) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += at[i] != pattern(i, seed);
    return count;
}

struct Gpu {
    void* dev = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    void* readback = nullptr;
    UINT64 value = 0;

    void copy(void* dst, UINT64 dst_offset, void* src, UINT64 src_offset, UINT64 bytes) {
        slot<CopyRegionFn>(list, kListCopyBufferRegion)(list, dst, dst_offset, src, src_offset, bytes);
    }
    bool run() {
        if (slot<CloseFn>(list, kListClose)(list) != S_OK) return false;
        void* lists[] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
        if (slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, ++value) != S_OK) return false;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool waited = slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, value, done) == S_OK &&
                            WaitForSingleObject(done, 10000) == WAIT_OBJECT_0;
        CloseHandle(done);
        return waited && slot<ResetFn>(list, kListReset)(list, allocator, nullptr) == S_OK;
    }
    // What R holds at [0, bytes) after the last run, through Map with that read range.
    const uint8_t* read(UINT64 bytes) {
        void* mapped = nullptr;
        const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
        if (slot<MapFn>(readback, kResMap)(readback, 0, &range, &mapped) != S_OK) return nullptr;
        const D3D12_RANGE none{0, 0};
        slot<UnmapFn>(readback, kResUnmap)(readback, 0, &none);
        return static_cast<const uint8_t*>(mapped);   // title memory of the readback buffer: stays valid
    }
};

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

// The value after `key` on the first line of `event` that contains `having`, or -1.
long long first_value(const std::string& text, const char* event, const char* having, const char* key) {
    const std::string quoted = std::string("\"") + event + "\"";
    for (size_t pos = text.find(quoted); pos != std::string::npos; pos = text.find(quoted, pos + 1)) {
        const size_t eol = text.find('\n', pos);
        const std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        if (line.find(having) == std::string::npos) continue;
        const size_t k = line.find(key);
        if (k == std::string::npos) return -1;
        return std::strtoll(line.c_str() + k + std::strlen(key), nullptr, 10);
    }
    return -1;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "0");     // committed buffers are copies (read at device creation)
    SetEnvironmentVariableA("BX_PLACED_LOG_EVERY", "1");   // a title_memory_sync line at every submission
    const std::string before = read_log();
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    Gpu g;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &g.dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_mapped_buffer_sync: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    slot<CreateQueueXFn>(g.dev, kDevCreateCommandQueueX)(g.dev, &qdesc, __uuidof(ID3D12CommandQueue), &g.queue);
    slot<CreateAllocatorFn>(g.dev, kDevCreateCommandAllocator)(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                               &g.allocator);
    if (g.allocator) {
        slot<CreateListXFn>(g.dev, kDevCreateCommandListX)(g.dev, &ldesc, g.allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &g.list);
    }
    slot<CreateFenceFn>(g.dev, kDevCreateFence)(g.dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &g.fence);
    D3D12_HEAP_PROPERTIES upload_heap{}, readback_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    auto committed = slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource);
    const D3D12_RESOURCE_DESC big = buffer_desc(kBig), small = buffer_desc(kSmall);
    void* w = nullptr;
    void* gb = nullptr;
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &big, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &w);
    committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &big, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &gb);
    committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &small, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
              &g.readback);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !w || !gb || !g.readback) {
        std::fprintf(stderr, "FAIL: test_d3d12_mapped_buffer_sync: setup\n");
        return 1;
    }
    // Both large buffers are mapped once and stay mapped, as titles keep them.
    const D3D12_RANGE nothing{0, 0};
    void* wp = nullptr;
    void* gp = nullptr;
    CHECK(slot<MapFn>(w, kResMap)(w, 0, &nothing, &wp) == S_OK && wp, "W Map");
    CHECK(slot<MapFn>(gb, kResMap)(gb, 0, &nothing, &gp) == S_OK && gp, "G Map");
    if (!wp || !gp) return 1;
    auto* const W = static_cast<uint8_t*>(wp);
    auto* const G = static_cast<uint8_t*>(gp);

    // 1. Written through the pointer, read by the GPU at the next submission.
    fill(W + 100, 256, 1);
    fill(W + kAt20, kPage, 2);
    g.copy(g.readback, 0, w, 100, 256);
    g.copy(g.readback, kPage, w, kAt20, kPage);
    CHECK(g.run(), "submission 1 completes");
    const uint8_t* got = g.read(2 * kPage);
    CHECK(got && wrong(got, 256, 1) == 0, "the GPU reads what the title wrote at W + 100 (%llu of 256 bytes differ)",
          got ? static_cast<unsigned long long>(wrong(got, 256, 1)) : 0ull);
    CHECK(got && wrong(got + kPage, kPage, 2) == 0, "the GPU reads what the title wrote at W + 20 MiB (%llu of 4096 bytes differ)",
          got ? static_cast<unsigned long long>(wrong(got + kPage, kPage, 2)) : 0ull);

    // 2. Written, then a second Map with a null read range: the bytes stay, and the GPU reads them.
    fill(W + kAt20, kPage, 3);
    void* again = nullptr;
    CHECK(slot<MapFn>(w, kResMap)(w, 0, nullptr, &again) == S_OK && again == wp, "second Map of W returns the same memory");
    CHECK(wrong(W + kAt20, kPage, 3) == 0, "Map with a null read range keeps what the title wrote (%llu of 4096 bytes differ)",
          static_cast<unsigned long long>(wrong(W + kAt20, kPage, 3)));
    slot<UnmapFn>(w, kResUnmap)(w, 0, &nothing);   // the first Map stays
    g.copy(g.readback, 0, w, kAt20, kPage);
    CHECK(g.run(), "submission 2 completes");
    got = g.read(kPage);
    CHECK(got && wrong(got, kPage, 3) == 0, "the GPU reads the bytes written before that Map (%llu of 4096 bytes differ)",
          got ? static_cast<unsigned long long>(wrong(got, kPage, 3)) : 0ull);

    // 3. G: the title's write at 1 MiB reaches the GPU; the GPU's write at 24 MiB reaches the title.
    fill(G + kAt1, kPage, 4);
    g.copy(gb, kAt24, w, kAt20, kPage);   // pattern 3
    CHECK(g.run(), "submission 3 completes");
    g.copy(g.readback, 0, gb, kAt1, kPage);
    CHECK(g.run(), "submission 4 completes");   // its sync must leave the GPU's bytes at G + 24 MiB alone
    got = g.read(kPage);
    CHECK(got && wrong(got, kPage, 4) == 0, "the GPU reads what the title wrote at G + 1 MiB (%llu of 4096 bytes differ)",
          got ? static_cast<unsigned long long>(wrong(got, kPage, 4)) : 0ull);
    void* gread = nullptr;
    const D3D12_RANGE at24{static_cast<SIZE_T>(kAt24), static_cast<SIZE_T>(kAt24 + kPage)};
    CHECK(slot<MapFn>(gb, kResMap)(gb, 0, &at24, &gread) == S_OK && gread == gp, "Map of G with a read range");
    CHECK(wrong(G + kAt24, kPage, 3) == 0, "the GPU's write shows at G + 24 MiB (%llu of 4096 bytes differ)",
          static_cast<unsigned long long>(wrong(G + kAt24, kPage, 3)));
    CHECK(wrong(G + kAt1, kPage, 4) == 0, "and the title's bytes at G + 1 MiB are still there");
    slot<UnmapFn>(gb, kResUnmap)(gb, 0, &nothing);

    // 4. What the shim scanned and sent at the first submission.
    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        const long long largest = first_value(mine, "title_memory_sync", "syncs=1 ", "largest=");
        const long long scanned = first_value(mine, "title_memory_sync", "syncs=1 ", "scanned_bytes=");
        const long long sent = first_value(mine, "title_memory_sync", "syncs=1 ", "sent_bytes=");
        CHECK(largest == static_cast<long long>(kBig), "the first sync covered a 32 MiB buffer (largest=%lld)", largest);
        CHECK(scanned == static_cast<long long>(2 * kBig), "it scanned both mapped 32 MiB buffers (scanned_bytes=%lld)", scanned);
        CHECK(sent == static_cast<long long>(2 * kPage), "it sent exactly the two pages written (sent_bytes=%lld, want 8192)", sent);
        CHECK(mine.find("not copied to the host before submit") == std::string::npos, "no buffer is left out for its size");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    slot<UnmapFn>(w, kResUnmap)(w, 0, &nothing);
    slot<UnmapFn>(gb, kResUnmap)(gb, 0, &nothing);
    for (void* object : {w, gb, g.readback, g.fence, g.list, g.allocator, g.queue, g.dev}) slot<ReleaseFn>(object, kRelease)(object);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_mapped_buffer_sync (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_mapped_buffer_sync (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
