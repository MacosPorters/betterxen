/*
 * Conformance test: host memory for GPU-written placed textures is mapped at their first use (#782).
 *
 * d3d12_xs backs a texture a title places in its memory (CreatePlacedResourceX) with a host
 * texture. On the target build about 1.5 GB of render target, depth and UAV textures are made and
 * never used. A GPU-written 2D texture of at least 64 KiB is now a reserved resource, and its
 * memory is mapped at the first use the shim sees while a list is recorded (a barrier, a bound
 * target, a view in a translated draw, a copy). The mapping is waited for, so it is in place before
 * the list runs; a write into a reserved texture without memory would be dropped.
 *
 * The program places three 512x512 textures in its own memory (VirtualAlloc, 1 MiB apart):
 *   C: RGBA8 with ALLOW_RENDER_TARGET, used;  D: D32_FLOAT with ALLOW_DEPTH_STENCIL, used;
 *   U: RGBA8 with ALLOW_RENDER_TARGET, never used.
 * One list moves C to RENDER_TARGET and D to DEPTH_WRITE (the barrier is their first use), clears
 * C to (0.25, 0.5, 0.75, 1) and D to 0.625 through views, and copies both into readback buffers.
 * Expected, from the program alone:
 *   - every texel of C reads (64, 128, 191, 255) and every texel of D reads 0.625 (the clears were
 *     kept, so the memory was mapped before the list ran);
 *   - the shim logs that GPU-written textures are reserved, and exactly two first-use mappings,
 *     the second with "reserved=3 mapped=2" (U is reserved and never mapped).
 * Before this change GPU-written textures were committed: no such log lines (the readbacks pass).
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 20 CreateRenderTargetView, 21 CreateDepthStencilView,
 * 27 CreateCommittedResource, 36 CreateFence, 44 CreatePlacedResourceX, 48 CreateCommandQueueX,
 * 73 CreateCommandListX; descriptor heap 9 GetCPUDescriptorHandleForHeapStart; resource 8 Map;
 * command list 9 Close, 16 CopyTextureRegion, 26 ResourceBarrier, 51 ClearDepthStencilView,
 * 52 ClearRenderTargetView; queue 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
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
constexpr int kDevCreatePlacedResourceX = 44, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8;
constexpr int kListClose = 9, kListCopyTextureRegion = 16, kListCopyResource = 17, kListResourceBarrier = 26;
constexpr int kDevCreateDescriptorHeap = 14, kDevCreateRenderTargetView = 20, kDevCreateDepthStencilView = 21;
constexpr int kHeapGetCpuStart = 9, kListClearDepthStencilView = 51, kListClearRenderTargetView = 52;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT kSize = 512, kPitch = kSize * 4;
constexpr UINT64 kBytes = UINT64(kPitch) * kSize;
constexpr UINT64 kApart = 1 << 20;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::fprintf(stderr, "FAIL: test_d3d12_lazy_written_textures:%d: ", __LINE__);    \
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
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*,
                                                    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(void*, void*, void*);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateDsvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using ClearRtvFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT,
                                            const D3D12_RECT*);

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

D3D12_RESOURCE_DESC texture(UINT size, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = size;
    d.Height = size;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);   // the console's linear layout
    d.Flags = flags;
    return d;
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


} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_lazy_written_textures: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;
    const std::string before = read_log();

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                             &allocator);
    if (allocator) {
        slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    }
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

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
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    void* readback_c = nullptr;
    void* readback_d = nullptr;
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback_c);
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback_d);

    void* rtv_heap = nullptr;
    void* dsv_heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hd, __uuidof(ID3D12DescriptorHeap), &rtv_heap);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hd, __uuidof(ID3D12DescriptorHeap), &dsv_heap);

    auto* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 3 * kApart, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!queue || !allocator || !list || !fence || !readback_c || !readback_d || !rtv_heap || !dsv_heap || !memory) {
        std::fprintf(stderr, "FAIL: test_d3d12_lazy_written_textures: setup\n");
        return 1;
    }
    const uint64_t base = reinterpret_cast<uint64_t>(memory);
    auto placed = slot<CreatePlacedXFn>(dev, kDevCreatePlacedResourceX);
    const D3D12_RESOURCE_DESC color = texture(kSize, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_RESOURCE_DESC depth = texture(kSize, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    depth.Format = DXGI_FORMAT_D32_FLOAT;
    depth.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    void* c = nullptr;
    void* d = nullptr;
    void* u = nullptr;
    hr = placed(dev, base, &color, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &c);
    CHECK(hr == S_OK && c, "CreatePlacedResourceX C hr=0x%08lx", static_cast<unsigned long>(hr));
    hr = placed(dev, base + kApart, &depth, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &d);
    CHECK(hr == S_OK && d, "CreatePlacedResourceX D hr=0x%08lx", static_cast<unsigned long>(hr));
    hr = placed(dev, base + 2 * kApart, &color, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &u);
    CHECK(hr == S_OK && u, "CreatePlacedResourceX U hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!c || !d) return 1;

    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = slot<HeapStartFn>(dsv_heap, kHeapGetCpuStart)(dsv_heap);
    slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, c, nullptr, rtv);
    slot<CreateDsvFn>(dev, kDevCreateDepthStencilView)(dev, d, nullptr, dsv);

    auto barrier = slot<BarrierFn>(list, kListResourceBarrier);
    D3D12_RESOURCE_BARRIER b[2] = {transition(c, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                   transition(d, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_DEPTH_WRITE)};
    barrier(list, 2, b);
    const FLOAT clear[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    slot<ClearRtvFn>(list, kListClearRenderTargetView)(list, rtv, clear, 0, nullptr);
    slot<ClearDsvFn>(list, kListClearDepthStencilView)(list, dsv, D3D12_CLEAR_FLAG_DEPTH, 0.625f, 0, 0, nullptr);
    b[0] = transition(c, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[1] = transition(d, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(list, 2, b);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fc{};
    fc.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kPitch};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fd{};
    fd.Footprint = {DXGI_FORMAT_R32_TYPELESS, kSize, kSize, 1, kPitch};
    D3D12_TEXTURE_COPY_LOCATION src_c{static_cast<ID3D12Resource*>(c), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src_d{static_cast<ID3D12Resource*>(d), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION dst_c{static_cast<ID3D12Resource*>(readback_c), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst_c.PlacedFootprint = fc;
    D3D12_TEXTURE_COPY_LOCATION dst_d{static_cast<ID3D12Resource*>(readback_d), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst_d.PlacedFootprint = fd;
    auto copy_region = slot<CopyRegionFn>(list, kListCopyTextureRegion);
    copy_region(list, &dst_c, 0, 0, 0, &src_c, nullptr);
    copy_region(list, &dst_d, 0, 0, 0, &src_d, nullptr);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");
    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0, "the clears and copies complete");
    CloseHandle(done);

    const D3D12_RANGE all{0, static_cast<SIZE_T>(kBytes)};
    void* data = nullptr;
    CHECK(slot<MapFn>(readback_c, kResMap)(readback_c, 0, &all, &data) == S_OK && data, "readback C Map");
    if (data) {
        const uint8_t want[4] = {64, 128, 191, 255};
        UINT64 wrong = 0, first = kBytes;
        for (UINT64 i = 0; i < kBytes; ++i) {
            const uint8_t got = static_cast<const uint8_t*>(data)[i];
            const int diff = static_cast<int>(got) - static_cast<int>(want[i % 4]);
            if (diff < -1 || diff > 1) {   // UNORM rounding of 0.75 may give 191 or 192
                if (!wrong) first = i;
                ++wrong;
            }
        }
        CHECK(wrong == 0, "C holds the clear colour (%llu of %llu bytes differ, first at %llu)",
              static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(kBytes), static_cast<unsigned long long>(first));
    }
    data = nullptr;
    CHECK(slot<MapFn>(readback_d, kResMap)(readback_d, 0, &all, &data) == S_OK && data, "readback D Map");
    if (data) {
        UINT64 wrong = 0, first = kBytes / 4;
        for (UINT64 i = 0; i < kBytes / 4; ++i) {
            float got;
            std::memcpy(&got, static_cast<const uint8_t*>(data) + i * 4, 4);
            if (got != 0.625f) {
                if (!wrong) first = i;
                ++wrong;
            }
        }
        CHECK(wrong == 0, "D holds the clear depth (%llu of %llu texels differ, first at %llu)",
              static_cast<unsigned long long>(wrong), static_cast<unsigned long long>(kBytes / 4), static_cast<unsigned long long>(first));
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "GPU-written textures of 64 KiB or more are reserved") == 1, "the shim reports reserved GPU-written textures");
        CHECK(count_of(mine, "texture memory mapped at first use") == 2, "exactly two first-use mappings (C, D): %zu",
              count_of(mine, "texture memory mapped at first use"));
        CHECK(mine.find("reserved=3 mapped=2") != std::string::npos, "three textures reserved (C, D, U), two mapped (not U)");
        CHECK(mine.find("refused a reserved texture") == std::string::npos && mine.find("not mapped") == std::string::npos,
              "no refusal or failed mapping is logged");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {c, d, u, rtv_heap, dsv_heap, readback_c, readback_d, fence, list, allocator, queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    slot<ReleaseFn>(dev, kRelease)(dev);
    VirtualFree(memory, 0, MEM_RELEASE);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_lazy_written_textures (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_lazy_written_textures (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
