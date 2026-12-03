/*
 * Conformance test: the host memory behind a placed texture goes when the title unmaps the title
 * memory under it, and the texture still works once the title maps memory there again (#782).
 *
 * Contract (the console's memory model; authorized GDK documentation of CreatePlacedResourceX and
 * XMemMapPhysicalPages): a placed texture is the memory at its address. Once the title unmaps that
 * memory the texture has no contents; once it maps pages there again the texture is those pages,
 * and its views, made before or after, show them.
 *
 * d3d12_xs backs such a texture of 64 KiB or more with a reserved host texture whose memory (one
 * heap) is mapped at its first use. Before this change that memory stayed for as long as the
 * resource lived, whatever the title did with the memory under it. Now it is unmapped and released
 * when the title frees or unmaps the title memory, and mapped again at the texture's next use.
 *
 * The program maps four 64 KiB physical pages into a reservation and places a 256x256 RGBA8
 * render target C there (console linear layout; 256 KiB, four 64 KiB tiles of 128x128 texels by
 * the D3D12 standard tile shape). It
 *   1. transitions C (its first use), clears it through view V1 to (0.25, 0.5, 0.75, 1) and reads it
 *      back: every texel (64, 128, 191, 255);
 *   2. unmaps the pages (XMemMapPhysicalPages with no pages) and submits an empty list;
 *   3. maps the same pages again, makes a second view V2, clears C through V2 to (1, 0, 0, 1) and
 *      reads it back: every texel (255, 0, 0, 255);
 *   4. clears C through V1, the view made before the unmapping, to (0, 1, 0, 1): every texel
 *      (0, 255, 0, 255).
 * Expected from the program alone, besides the texels: the shim logs one `texture_memory_freed`
 * line for C with 262144 bytes (four tiles) and mapped_bytes=0, and two first-use mappings of C's
 * memory (steps 1 and 3). Before this change no `texture_memory_freed` line was logged and C's
 * memory was mapped once.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 20 CreateRenderTargetView, 27 CreateCommittedResource, 36 CreateFence,
 * 44 CreatePlacedResourceX, 48 CreateCommandQueueX, 73 CreateCommandListX; descriptor heap
 * 9 GetCPUDescriptorHandleForHeapStart; resource 8 Map; command list 9 Close, 10 Reset,
 * 16 CopyTextureRegion, 26 ResourceBarrier, 52 ClearRenderTargetView; queue 10 ExecuteCommandLists,
 * 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" {
__declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid, void** ppv);
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemMapPhysicalPages(PVOID, ULONG_PTR, PULONG_PTR);
}

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRenderTargetView = 20;
constexpr int kDevCreateCommittedResource = 27, kDevCreateFence = 36, kDevCreatePlacedResourceX = 44;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73, kHeapGetCpuStart = 9, kResMap = 8;
constexpr int kListClose = 9, kListReset = 10, kListCopyTextureRegion = 16, kListResourceBarrier = 26;
constexpr int kListClearRenderTargetView = 52, kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT kSize = 256, kPitch = kSize * 4;
constexpr UINT64 kBytes = UINT64(kPitch) * kSize;   // 256 KiB
constexpr ULONG_PTR kPages = 4;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::fprintf(stderr, "FAIL: test_d3d12_texture_memory_freed:%d: ", __LINE__);   \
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
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);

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

size_t count_of(const std::string& text, const char* needle) {
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1)) ++n;
    return n;
}

// The value after `key` on the first line of `event`, or -1.
long long first_value(const std::string& text, const char* event, const char* key) {
    const size_t pos = text.find(std::string("\"") + event + "\"");
    if (pos == std::string::npos) return -1;
    const size_t eol = text.find('\n', pos);
    const std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    const size_t k = line.find(key);
    return k == std::string::npos ? -1 : std::strtoll(line.c_str() + k + std::strlen(key), nullptr, 10);
}

D3D12_RESOURCE_BARRIER transition(void* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = static_cast<ID3D12Resource*>(resource);
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

struct Gpu {
    void* dev = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    UINT64 value = 0;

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
    // Clears C through `view` (C moves from `state` to RENDER_TARGET and on to COPY_SOURCE), copies
    // it into `readback` and runs the list.
    bool clear_and_read(void* c, D3D12_RESOURCE_STATES state, D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT* colour, void* readback) {
        auto barrier = slot<BarrierFn>(list, kListResourceBarrier);
        D3D12_RESOURCE_BARRIER b = transition(c, state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        barrier(list, 1, &b);
        slot<ClearRtvFn>(list, kListClearRenderTargetView)(list, view, colour, 0, nullptr);
        b = transition(c, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(list, 1, &b);
        D3D12_TEXTURE_COPY_LOCATION src{static_cast<ID3D12Resource*>(c), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION dst{static_cast<ID3D12Resource*>(readback), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kPitch};
        slot<CopyRegionFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
        return run();
    }
};

// Bytes of `readback` that are not `want` (UNORM rounding of 0.75 may give 191 or 192).
UINT64 wrong_texels(void* readback, const uint8_t want[4]) {
    void* data = nullptr;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(kBytes)};
    if (slot<MapFn>(readback, kResMap)(readback, 0, &all, &data) != S_OK || !data) return kBytes;
    UINT64 wrong = 0;
    for (UINT64 i = 0; i < kBytes; ++i) {
        const int diff = static_cast<int>(static_cast<const uint8_t*>(data)[i]) - static_cast<int>(want[i % 4]);
        wrong += diff < -1 || diff > 1;
    }
    return wrong;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    Gpu g;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &g.dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_texture_memory_freed: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    const std::string before = read_log();

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    slot<CreateQueueXFn>(g.dev, kDevCreateCommandQueueX)(g.dev, &qdesc, __uuidof(ID3D12CommandQueue), &g.queue);
    slot<CreateAllocatorFn>(g.dev, kDevCreateCommandAllocator)(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                               &g.allocator);
    if (g.allocator) {
        slot<CreateListXFn>(g.dev, kDevCreateCommandListX)(g.dev, &ldesc, g.allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &g.list);
    }
    slot<CreateFenceFn>(g.dev, kDevCreateFence)(g.dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &g.fence);
    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = kBytes;
    buf.Height = 1;
    buf.DepthOrArraySize = 1;
    buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto committed = slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource);
    void* readback[3] = {};
    for (void*& r : readback) {
        committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &r);
    }
    void* rtv_heap = nullptr;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    slot<CreateHeapFn>(g.dev, kDevCreateDescriptorHeap)(g.dev, &hd, __uuidof(ID3D12DescriptorHeap), &rtv_heap);

    ULONG_PTR count = kPages;
    ULONG_PTR pages[kPages] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count, pages) && count == kPages;
    auto* base = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, kPages * kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu,
                                                        PAGE_READWRITE));
    const bool mapped = allocated && base && XMemMapPhysicalPages(base, kPages, pages) == base;
    if (!g.queue || !g.allocator || !g.list || !g.fence || !readback[0] || !readback[1] || !readback[2] || !rtv_heap || !mapped) {
        std::fprintf(stderr, "FAIL: test_d3d12_texture_memory_freed: setup\n");
        return 1;
    }

    D3D12_RESOURCE_DESC color{};
    color.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    color.Width = kSize;
    color.Height = kSize;
    color.DepthOrArraySize = 1;
    color.MipLevels = 1;
    color.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    color.SampleDesc.Count = 1;
    color.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);   // the console's linear layout
    color.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* c = nullptr;
    hr = slot<CreatePlacedXFn>(g.dev, kDevCreatePlacedResourceX)(g.dev, reinterpret_cast<uintptr_t>(base), &color, D3D12_RESOURCE_STATE_COMMON,
                                                                nullptr, __uuidof(ID3D12Resource), &c);
    CHECK(hr == S_OK && c, "CreatePlacedResourceX C hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!c) return 1;
    const D3D12_CPU_DESCRIPTOR_HANDLE v1 = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);
    D3D12_CPU_DESCRIPTOR_HANDLE v2{};
    void* rtv_heap2 = nullptr;   // one RTV heap per view: no descriptor increment needed
    slot<CreateHeapFn>(g.dev, kDevCreateDescriptorHeap)(g.dev, &hd, __uuidof(ID3D12DescriptorHeap), &rtv_heap2);
    if (rtv_heap2) v2 = slot<HeapStartFn>(rtv_heap2, kHeapGetCpuStart)(rtv_heap2);
    slot<CreateRtvFn>(g.dev, kDevCreateRenderTargetView)(g.dev, c, nullptr, v1);

    // 1. First use, clear, read.
    const FLOAT blue[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const uint8_t want_blue[4] = {64, 128, 191, 255};
    CHECK(g.clear_and_read(c, D3D12_RESOURCE_STATE_COMMON, v1, blue, readback[0]), "step 1 completes");
    UINT64 wrong = wrong_texels(readback[0], want_blue);
    CHECK(wrong == 0, "C holds the first clear (%llu of %llu bytes differ)", static_cast<unsigned long long>(wrong),
          static_cast<unsigned long long>(kBytes));
    const std::string after_first = read_log();

    // 2. The title unmaps the memory under C; the next submission lets the shim see it.
    CHECK(XMemMapPhysicalPages(base, kPages, nullptr) == base, "the pages under C are unmapped");
    CHECK(g.run(), "step 2 (an empty list) completes");
    const std::string after_free = read_log();

    // 3. The same pages mapped again; a view made now; clear, read.
    CHECK(XMemMapPhysicalPages(base, kPages, pages) == base, "the pages are mapped under C again");
    if (!rtv_heap2) return 1;
    slot<CreateRtvFn>(g.dev, kDevCreateRenderTargetView)(g.dev, c, nullptr, v2);
    const FLOAT red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const uint8_t want_red[4] = {255, 0, 0, 255};
    CHECK(g.clear_and_read(c, D3D12_RESOURCE_STATE_COPY_SOURCE, v2, red, readback[1]), "step 3 completes");
    wrong = wrong_texels(readback[1], want_red);
    CHECK(wrong == 0, "C holds the clear through a view made after the remap (%llu of %llu bytes differ)",
          static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(kBytes));

    // 4. Through the view made before the unmapping.
    const FLOAT green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    const uint8_t want_green[4] = {0, 255, 0, 255};
    CHECK(g.clear_and_read(c, D3D12_RESOURCE_STATE_COPY_SOURCE, v1, green, readback[2]), "step 4 completes");
    wrong = wrong_texels(readback[2], want_green);
    CHECK(wrong == 0, "C holds the clear through the view made before the unmapping (%llu of %llu bytes differ)",
          static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(kBytes));

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        const std::string freed = after_free.substr(after_first.size() <= after_free.size() ? after_first.size() : 0);
        CHECK(count_of(mine, "\"texture_memory_freed\"") == 1, "one texture_memory_freed line (%zu)",
              count_of(mine, "\"texture_memory_freed\""));
        CHECK(count_of(freed, "\"texture_memory_freed\"") == 1, "logged at the submission after the unmapping");
        const long long bytes = first_value(mine, "texture_memory_freed", "now (");
        const long long left = first_value(mine, "texture_memory_freed", "mapped_bytes=");
        CHECK(bytes == 262144, "C's four 64 KiB tiles are unmapped (%lld bytes)", bytes);
        CHECK(left == 0, "no texture memory is left mapped (mapped_bytes=%lld)", left);
        CHECK(count_of(mine, "texture memory mapped at first use") == 2, "C's memory is mapped twice: before and after (%zu)",
              count_of(mine, "texture memory mapped at first use"));
        CHECK(mine.find("not mapped") == std::string::npos, "no failed mapping is logged");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {c, rtv_heap, rtv_heap2, readback[0], readback[1], readback[2], g.fence, g.list, g.allocator, g.queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    slot<ReleaseFn>(g.dev, kRelease)(g.dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_texture_memory_freed (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_texture_memory_freed (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
