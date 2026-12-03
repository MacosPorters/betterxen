// Probe P10 (Stage 0): can a reserved host buffer stand for a stretch of a title's GPU address
// space, its 64 KiB tiles taken from scattered pages of a CPU-visible heap, with the CPU seeing the
// same bytes through the heap and through a title-style address laid over a heap page?
// argv[1]: 0 = behaviour (1 GiB buffer), 1 = sizes, 2 = costs of tile updates. Standalone and synthetic.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using InitFn = LONG (*)(void);
using AliasFn = int (*)(void*, void*, uint64_t, int*, int*);
using StatsFn = int (*)(uint64_t*);
using ReserveFn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapFn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);

static constexpr UINT64 kTile = 65536, kArena = 64ull << 20, kStaging = 1u << 20;
static AliasFn g_alias;
static StatsFn g_stats;
static ID3D12Device* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;
static ID3D12Resource* g_upload;
static ID3D12Resource* g_readback;
static uint8_t* g_up;
static uint8_t* g_rb;
static ID3D12Heap* g_arena;
static uint8_t* g_arena_mem;   // the arena heap's bytes, through a heap-wide buffer
static int g_failed;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
    std::fflush(stdout);
}
static double footprint_mib() {
    uint64_t s[5] = {};
    g_stats(s);
    return static_cast<double>(s[0]) / 1048576.0;
}
static double now_ms() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}
static bool wait_queue() {
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    return WaitForSingleObject(g_event, 60000) == WAIT_OBJECT_0;
}
static bool submit() {
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    const bool done = wait_queue();
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    return done;
}
static D3D12_RESOURCE_DESC buffer_desc(UINT64 size) {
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
static ID3D12Resource* committed(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    const D3D12_RESOURCE_DESC d = buffer_desc(size);
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}
static ID3D12Resource* reserved(UINT64 size, HRESULT* hr) {
    const D3D12_RESOURCE_DESC d = buffer_desc(size);
    ID3D12Resource* r = nullptr;
    *hr = g_dev->CreateReservedResource(&d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}
// `count` tiles of `res` from `first` show `count` consecutive arena tiles from `arena_tile`.
static void map_tiles(ID3D12Resource* res, UINT first, UINT count, UINT arena_tile) {
    D3D12_TILED_RESOURCE_COORDINATE at{};
    at.X = first;
    D3D12_TILE_REGION_SIZE size{};
    size.NumTiles = count;
    const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
    g_queue->UpdateTileMappings(res, 1, &at, &size, g_arena, 1, &flags, &arena_tile, &count, D3D12_TILE_MAPPING_FLAG_NONE);
}
static void unmap_tiles(ID3D12Resource* res, UINT first, UINT count) {
    D3D12_TILED_RESOURCE_COORDINATE at{};
    at.X = first;
    D3D12_TILE_REGION_SIZE size{};
    size.NumTiles = count;
    const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NULL;
    g_queue->UpdateTileMappings(res, 1, &at, &size, nullptr, 1, &flags, nullptr, &count, D3D12_TILE_MAPPING_FLAG_NONE);
}
static uint8_t pattern(UINT64 i, unsigned seed) { return static_cast<uint8_t>(i * 131 + seed * 17 + (i >> 8) * 7 + 3); }
static bool holds(const uint8_t* p, UINT64 len, unsigned seed, UINT64 start = 0) {
    for (UINT64 i = 0; i < len; ++i)
        if (p[i] != pattern(start + i, seed)) return false;
    return true;
}
static bool gpu_write(ID3D12Resource* res, UINT64 offset, UINT64 len, unsigned seed) {
    for (UINT64 i = 0; i < len; ++i) g_up[i] = pattern(i, seed);
    g_list->CopyBufferRegion(res, offset, g_upload, 0, len);
    return submit();
}
static bool gpu_read(ID3D12Resource* res, UINT64 offset, UINT64 len) {
    std::memset(g_rb, 0xEE, len);
    g_list->CopyBufferRegion(g_readback, 0, res, offset, len);
    return submit();
}
// The arena tile behind tile `first + i` of the stretch mapped by scatter(): descending by two.
static UINT arena_of(UINT i) { return 300 - 2 * i; }

static void behaviour() {
    const double f0 = footprint_mib();
    HRESULT hr = E_FAIL;
    ID3D12Resource* mirror = reserved(1ull << 30, &hr);
    std::printf("INFO: reserved buffer of 1 GiB: hr 0x%08lx, footprint %+.0f MiB\n", static_cast<unsigned long>(hr), footprint_mib() - f0);
    check(mirror != nullptr, "a reserved buffer of 1 GiB");
    if (!mirror) return;
    UINT total = 0;
    g_dev->GetResourceTiling(mirror, &total, nullptr, nullptr, nullptr, 0, nullptr);
    std::printf("INFO: it has %u tiles\n", total);

    // Sixteen consecutive tiles of the buffer take scattered arena tiles.
    constexpr UINT kFirst = 1000;
    for (UINT i = 0; i < 16; ++i) map_tiles(mirror, kFirst + i, 1, arena_of(i));
    check(wait_queue(), "16 tiles mapped to scattered arena pages");
    // CPU -> GPU, written after the mapping is in place.
    uint8_t* page3 = g_arena_mem + UINT64(arena_of(3)) * kTile;
    for (UINT64 i = 0; i < kTile; ++i) page3[i] = pattern(i, 1);
    bool ok = gpu_read(mirror, UINT64(kFirst + 3) * kTile, kTile);
    check(ok && holds(g_rb, kTile, 1), "the GPU reads, through the buffer, what the CPU wrote into the arena page afterwards");
    // GPU -> CPU across three tiles that are consecutive in the buffer and scattered in the arena.
    constexpr UINT64 kBias = 0x1230, kLen = 2 * kTile + 0x800;
    ok = gpu_write(mirror, UINT64(kFirst + 5) * kTile + kBias, kLen, 2);
    const bool a = holds(g_arena_mem + UINT64(arena_of(5)) * kTile + kBias, kTile - kBias, 2, 0);
    const bool b = holds(g_arena_mem + UINT64(arena_of(6)) * kTile, kTile, 2, kTile - kBias);
    const bool c = holds(g_arena_mem + UINT64(arena_of(7)) * kTile, kLen - (2 * kTile - kBias), 2, 2 * kTile - kBias);
    check(ok && a && b && c, "a GPU write across three tiles lands in the three scattered arena pages");
    std::printf("INFO: footprint after mapping and using 16 tiles: %+.0f MiB\n", footprint_mib() - f0);

    // A second buffer showing one of the same arena pages.
    ID3D12Resource* second = reserved(64ull << 20, &hr);
    if (second) {
        map_tiles(second, 7, 1, arena_of(3));
        wait_queue();
        ok = gpu_read(second, 7 * kTile, kTile);
        check(ok && holds(g_rb, kTile, 1), "a second reserved buffer over the same arena page reads the same bytes");
    } else {
        check(false, "a second reserved buffer");
    }
    // Remap one tile to another arena page.
    uint8_t* fresh = g_arena_mem + 500 * kTile;
    for (UINT64 i = 0; i < kTile; ++i) fresh[i] = pattern(i, 3);
    map_tiles(mirror, kFirst + 3, 1, 500);
    wait_queue();
    ok = gpu_read(mirror, UINT64(kFirst + 3) * kTile, kTile);
    check(ok && holds(g_rb, kTile, 3), "a tile mapped to another arena page reads that page");
    // An unmapped tile.
    ok = gpu_read(mirror, 5 * kTile, 4096);
    bool zero = ok;
    for (UINT i = 0; i < 4096 && zero; ++i) zero = g_rb[i] == 0;
    std::printf("INFO: a tile never mapped reads %s\n", !ok ? "nothing (the copy did not finish)" : zero ? "zeros" : "other bytes");
    unmap_tiles(mirror, kFirst + 3, 1);
    wait_queue();
    ok = gpu_read(mirror, UINT64(kFirst + 3) * kTile, 4096);
    zero = ok;
    for (UINT i = 0; i < 4096 && zero; ++i) zero = g_rb[i] == 0;
    std::printf("INFO: a tile unmapped again reads %s\n", !ok ? "nothing (the copy did not finish)" : zero ? "zeros" : "other bytes");

    // The same arena page under a title-style address.
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    auto reserve = reinterpret_cast<ReserveFn>(reinterpret_cast<void*>(GetProcAddress(kb, "VirtualAlloc2")));
    auto map = reinterpret_cast<MapFn>(reinterpret_cast<void*>(GetProcAddress(kb, "MapViewOfFile3")));
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, 0, 1 << 20, nullptr);
    MEM_ADDRESS_REQUIREMENTS req{};
    req.Alignment = kTile;
    MEM_EXTENDED_PARAMETER param{};
    param.Type = MemExtendedParameterAddressRequirements;
    param.Pointer = &req;
    auto* slot = reserve && map && section ? static_cast<uint8_t*>(reserve(GetCurrentProcess(), nullptr, kTile,
                                                                         MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &param, 1))
                                           : nullptr;
    bool laid = slot && map(section, GetCurrentProcess(), slot, 0, kTile, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) &&
                VirtualAlloc(slot, kTile, MEM_COMMIT, PAGE_READWRITE);
    int cur = 0, max = 0;
    uint8_t* page9 = g_arena_mem + UINT64(arena_of(9)) * kTile;
    laid = laid && g_alias && g_alias(slot, page9, kTile, &cur, &max) == 0;
    check(laid, "an arena page laid under a title-style address by the native helper");
    if (laid) {
        for (UINT64 i = 0; i < kTile; ++i) slot[i] = pattern(i, 4);
        ok = gpu_read(mirror, UINT64(kFirst + 9) * kTile, kTile);
        check(ok && holds(g_rb, kTile, 4), "a write through the title-style address is what the GPU reads through the buffer");
        ok = gpu_write(mirror, UINT64(kFirst + 9) * kTile + 256, 8192, 5);
        check(ok && holds(slot + 256, 8192, 5), "a GPU write through the buffer shows at the title-style address");
    }
    mirror->Release();
    if (second) second->Release();
    g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
    submit();
    std::printf("INFO: footprint after releasing both buffers: %+.0f MiB\n", footprint_mib() - f0);
}

static void sizes() {
    for (UINT64 gib : {16ull, 64ull, 256ull, 1024ull}) {
        const double f0 = footprint_mib();
        const double t = now_ms();
        HRESULT hr = E_FAIL;
        ID3D12Resource* big = reserved(gib << 30, &hr);
        const double made = now_ms() - t;
        bool ok = false;
        if (big) {
            const UINT last = static_cast<UINT>((gib << 30) / kTile) - 1;
            map_tiles(big, last, 1, 10);
            ok = wait_queue();
            uint8_t* page = g_arena_mem + 10 * kTile;
            for (UINT64 i = 0; i < kTile; ++i) page[i] = pattern(i, static_cast<unsigned>(gib));
            ok = ok && gpu_read(big, UINT64(last) * kTile, kTile) && holds(g_rb, kTile, static_cast<unsigned>(gib));
        }
        std::printf("INFO: reserved buffer of %llu GiB: hr 0x%08lx, %.1f ms to make, footprint %+.0f MiB, its last tile reads an arena page: %s\n",
                    static_cast<unsigned long long>(gib), static_cast<unsigned long>(hr), made, footprint_mib() - f0,
                    big ? (ok ? "yes" : "NO") : "not created");
        std::fflush(stdout);
        if (big) big->Release();
        g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
        submit();
    }
}

static void costs() {
    HRESULT hr = E_FAIL;
    ID3D12Resource* mirror = reserved(4ull << 30, &hr);
    if (!mirror) {
        std::printf("INFO: reserved buffer of 4 GiB not created (hr 0x%08lx)\n", static_cast<unsigned long>(hr));
        return;
    }
    const double f0 = footprint_mib();
    // 1,000 single-tile updates, one call each.
    double t = now_ms();
    for (UINT i = 0; i < 1000; ++i) map_tiles(mirror, 2000 + i, 1, (i * 7) % 1024);
    const double queued = now_ms() - t;
    bool ok = wait_queue();
    std::printf("INFO: 1,000 single-tile updates: %.1f microseconds each to call, %.1f each until all are in place (%s)\n", queued,
                (now_ms() - t), ok ? "done" : "timed out");
    // One call covering 1,024 consecutive tiles.
    t = now_ms();
    map_tiles(mirror, 10000, 1024, 0);
    ok = wait_queue();
    std::printf("INFO: one update of 1,024 consecutive tiles: %.2f ms (%s)\n", now_ms() - t, ok ? "done" : "timed out");
    // One call with 1,024 single-tile ranges, scattered.
    {
        std::vector<D3D12_TILED_RESOURCE_COORDINATE> at(1024);
        std::vector<D3D12_TILE_REGION_SIZE> size(1024);
        std::vector<D3D12_TILE_RANGE_FLAGS> flags(1024, D3D12_TILE_RANGE_FLAG_NONE);
        std::vector<UINT> offsets(1024), counts(1024, 1);
        for (UINT i = 0; i < 1024; ++i) {
            at[i].X = 20000 + i * 3;
            size[i].NumTiles = 1;
            offsets[i] = (i * 389) % 1024;
        }
        t = now_ms();
        g_queue->UpdateTileMappings(mirror, 1024, at.data(), size.data(), g_arena, 1024, flags.data(), offsets.data(), counts.data(),
                                    D3D12_TILE_MAPPING_FLAG_NONE);
        ok = wait_queue();
        std::printf("INFO: one update of 1,024 scattered tiles: %.2f ms (%s)\n", now_ms() - t, ok ? "done" : "timed out");
    }
    t = now_ms();
    unmap_tiles(mirror, 10000, 1024);
    ok = wait_queue();
    std::printf("INFO: unmapping 1,024 consecutive tiles: %.2f ms (%s)\n", now_ms() - t, ok ? "done" : "timed out");
    ok = gpu_read(mirror, 2000ull * kTile, 4096);
    std::printf("INFO: footprint with about 3,000 tiles mapped: %+.0f MiB; a read after the updates %s\n", footprint_mib() - f0,
                ok ? "finished" : "did not finish");
    mirror->Release();
}

int main(int argc, char** argv) {
    HMODULE host = LoadLibraryA("bx_host.dll");
    auto init = host ? reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_init"))) : nullptr;
    g_alias = host ? reinterpret_cast<AliasFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_alias"))) : nullptr;
    g_stats = host ? reinterpret_cast<StatsFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_stats"))) : nullptr;
    if (!init || init() != 0 || !g_stats) {
        std::printf("FAIL: bx_host\n");
        return 1;
    }
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_dev)))) {
        std::printf("FAIL: D3D12 device\n");
        return 1;
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    g_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT va{};
    g_dev->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &va, sizeof(va));
    std::printf("INFO: TiledResourcesTier %d; GPU address bits per resource %u, per process %u\n", static_cast<int>(options.TiledResourcesTier),
                va.MaxGPUVirtualAddressBitsPerResource, va.MaxGPUVirtualAddressBitsPerProcess);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_queue));
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&g_alloc));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                             reinterpret_cast<void**>(&g_list));
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_upload = committed(D3D12_HEAP_TYPE_UPLOAD, kStaging, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_readback = committed(D3D12_HEAP_TYPE_READBACK, kStaging, D3D12_RESOURCE_STATE_COPY_DEST);
    g_upload->Map(0, nullptr, reinterpret_cast<void**>(&g_up));
    g_readback->Map(0, nullptr, reinterpret_cast<void**>(&g_rb));

    // The arena: a CPU-visible heap and a buffer over all of it, for its address.
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = kArena;
    hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    HRESULT hr = g_dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&g_arena));
    ID3D12Resource* whole = nullptr;
    const D3D12_RESOURCE_DESC wd = buffer_desc(kArena);
    if (g_arena) g_dev->CreatePlacedResource(g_arena, 0, &wd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&whole));
    if (whole) whole->Map(0, nullptr, reinterpret_cast<void**>(&g_arena_mem));
    check(g_arena_mem != nullptr, "a CPU-visible arena heap of 64 MiB with its address");
    if (!g_arena_mem) {
        std::printf("RESULT: no arena (heap hr 0x%08lx)\n", static_cast<unsigned long>(hr));
        return 1;
    }
    g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
    submit();

    const int which = argc > 1 ? std::atoi(argv[1]) : 0;
    if (which == 0) behaviour();
    else if (which == 1) sizes();
    else costs();
    std::printf("RESULT: %d failed\n", g_failed);
    return g_failed ? 1 : 0;
}
