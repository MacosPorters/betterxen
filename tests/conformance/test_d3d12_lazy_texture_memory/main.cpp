/*
 * Conformance test: host memory for read-only placed textures is mapped at first use (#782).
 *
 * d3d12_xs backs a texture a title places in its memory (CreatePlacedResourceX) with a host
 * texture. A read-only 2D texture of at least 64 KiB is now a reserved resource whose memory is
 * mapped when a draw first needs its contents or when a GPU copy or resolve of the title writes it.
 * A write into a reserved texture without memory is dropped, so the title's copies must map first.
 *
 * The program places five RGBA8 textures in its own memory (VirtualAlloc, 1 MiB apart):
 *   T1, T2, T5: 512x512, no flags (1 MiB each): reserved;
 *   T3: 64x64 (16 KiB): under 64 KiB, committed as before;
 *   T4: 512x512 with ALLOW_RENDER_TARGET: the GPU writes it; reserved too, and never used here.
 * One command list then copies a pattern from an upload buffer into T1 (CopyTextureRegion), copies
 * T1 into T5 (CopyResource), and copies T1 and T5 into two readback buffers. T2 is never used.
 * Expected, from the program alone:
 *   - both readbacks hold the pattern (the copies' writes were kept);
 *   - the shim logs that textures are reserved, and exactly two first-use mappings, the second
 *     with `reserved=4 mapped=2` (T1, T2, T4 and T5 reserved; T1 and T5 mapped; T2 and T4 never).
 * Before #782 every texture was committed: no such log lines (the readbacks pass).
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 27 CreateCommittedResource, 36 CreateFence, 44 CreatePlacedResourceX, 48 CreateCommandQueueX,
 * 73 CreateCommandListX; resource 8 Map; command list 9 Close, 16 CopyTextureRegion,
 * 17 CopyResource, 26 ResourceBarrier; queue 10 ExecuteCommandLists, 16 Signal; fence 9
 * SetEventOnCompletion.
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
            std::fprintf(stderr, "FAIL: test_d3d12_lazy_texture_memory:%d: ", __LINE__);    \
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

uint8_t pattern(UINT64 i) {
    return static_cast<uint8_t>(i * 7 + (i >> 11) * 3 + 1);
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
        std::printf("SKIP: test_d3d12_lazy_texture_memory: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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

    // Upload and readback buffers.
    D3D12_HEAP_PROPERTIES upload_heap{}, readback_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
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
    void* upload = nullptr;
    void* readback1 = nullptr;
    void* readback5 = nullptr;
    committed(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &upload);
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback1);
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback5);

    // Five placed textures in the program's own memory, 1 MiB apart.
    auto* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 5 * kApart, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!queue || !allocator || !list || !fence || !upload || !readback1 || !readback5 || !memory) {
        std::fprintf(stderr, "FAIL: test_d3d12_lazy_texture_memory: setup\n");
        return 1;
    }
    const uint64_t base = reinterpret_cast<uint64_t>(memory);
    auto placed = slot<CreatePlacedXFn>(dev, kDevCreatePlacedResourceX);
    void* t[5] = {};
    const D3D12_RESOURCE_DESC read_only = texture(kSize, D3D12_RESOURCE_FLAG_NONE);
    const D3D12_RESOURCE_DESC small = texture(64, D3D12_RESOURCE_FLAG_NONE);
    const D3D12_RESOURCE_DESC target = texture(kSize, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    const D3D12_RESOURCE_DESC* descs[5] = {&read_only, &read_only, &small, &target, &read_only};
    for (int i = 0; i < 5; ++i) {
        hr = placed(dev, base + i * kApart, descs[i], D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &t[i]);
        CHECK(hr == S_OK && t[i], "CreatePlacedResourceX T%d hr=0x%08lx", i + 1, static_cast<unsigned long>(hr));
    }
    if (!t[0] || !t[4]) return 1;

    void* mapped = nullptr;
    CHECK(slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &mapped) == S_OK && mapped, "upload Map");
    if (mapped) {
        for (UINT64 i = 0; i < kBytes; ++i) static_cast<uint8_t*>(mapped)[i] = pattern(i);
    }

    // The upload into T1, T1 into T5, both read back.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    fp.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kPitch};
    auto copy_region = slot<CopyRegionFn>(list, kListCopyTextureRegion);
    auto barrier = slot<BarrierFn>(list, kListResourceBarrier);
    D3D12_TEXTURE_COPY_LOCATION tex1{static_cast<ID3D12Resource*>(t[0]), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION tex5{static_cast<ID3D12Resource*>(t[4]), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION up{static_cast<ID3D12Resource*>(upload), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    up.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION rb1{static_cast<ID3D12Resource*>(readback1), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rb1.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION rb5{static_cast<ID3D12Resource*>(readback5), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rb5.PlacedFootprint = fp;
    D3D12_RESOURCE_BARRIER b[2] = {transition(t[0], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
                                   transition(t[4], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
    barrier(list, 2, b);
    copy_region(list, &tex1, 0, 0, 0, &up, nullptr);
    b[0] = transition(t[0], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(list, 1, b);
    slot<CopyResourceFn>(list, kListCopyResource)(list, t[4], t[0]);
    b[0] = transition(t[4], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(list, 1, b);
    copy_region(list, &rb1, 0, 0, 0, &tex1, nullptr);
    copy_region(list, &rb5, 0, 0, 0, &tex5, nullptr);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");
    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 5000) == WAIT_OBJECT_0, "the copies complete");
    CloseHandle(done);

    for (int k = 0; k < 2; ++k) {
        void* rb = k ? readback5 : readback1;
        void* data = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kBytes)};
        CHECK(slot<MapFn>(rb, kResMap)(rb, 0, &all, &data) == S_OK && data, "readback Map");
        UINT64 wrong = 0, first = kBytes;
        if (data) {
            for (UINT64 i = 0; i < kBytes; ++i) {
                if (static_cast<const uint8_t*>(data)[i] != pattern(i)) {
                    if (!wrong) first = i;
                    ++wrong;
                }
            }
        }
        CHECK(data && wrong == 0, "%s holds the uploaded pattern (%llu of %llu bytes differ, first at %llu)",
              k ? "T5 (CopyResource from T1)" : "T1 (CopyTextureRegion from the upload)", static_cast<unsigned long long>(wrong),
              static_cast<unsigned long long>(kBytes), static_cast<unsigned long long>(first));
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "\"detail\":\"textures of 64 KiB or more are reserved") == 1, "the shim reports reserved textures");
        CHECK(count_of(mine, "texture memory mapped at first use") == 2, "exactly two first-use mappings (T1, T5): %zu",
              count_of(mine, "texture memory mapped at first use"));
        CHECK(mine.find("reserved=4 mapped=2") != std::string::npos,
              "four textures reserved (T1, T2, T4, T5; not the small one), two mapped (not T2 or T4)");
        CHECK(mine.find("refused a reserved texture") == std::string::npos && mine.find("not mapped") == std::string::npos,
              "no refusal or failed mapping is logged");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {t[0], t[1], t[2], t[3], t[4], readback5, readback1, upload, fence, list, allocator, queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    slot<ReleaseFn>(dev, kRelease)(dev);
    VirtualFree(memory, 0, MEM_RELEASE);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_lazy_texture_memory (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_lazy_texture_memory (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
