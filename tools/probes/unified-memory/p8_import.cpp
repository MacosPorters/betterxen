// Probe P8: can existing memory become a D3D12 heap (OpenExistingHeapFromFileMapping / FromAddress),
// so that a view of the mapping and the GPU see the same bytes? argv[1]: 0 = committed section,
// 1 = reserved section (pages committed through the view, as a page pool does). Standalone and synthetic.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using InitFn = LONG (*)(void);
using StatsFn = int (*)(uint64_t*);
static StatsFn g_stats;
static ID3D12Device3* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;
static int g_failed;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
    std::fflush(stdout);
}

static double footprint_mib() {
    uint64_t s[5] = {};
    g_stats(s);
    return static_cast<double>(s[0]) / (1024.0 * 1024.0);
}

static bool submit() {
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    const bool done = WaitForSingleObject(g_event, 30000) == WAIT_OBJECT_0;
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    return done;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 size, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

static ID3D12Resource* committed(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    const D3D12_RESOURCE_DESC d = buffer_desc(size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

// A buffer placed on `heap` at `offset`; tries without and then with the cross-adapter flag.
static ID3D12Resource* placed(ID3D12Heap* heap, UINT64 offset, UINT64 size, const char* what) {
    ID3D12Resource* r = nullptr;
    HRESULT hr = E_FAIL;
    const D3D12_RESOURCE_FLAGS tries[] = {D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    for (D3D12_RESOURCE_FLAGS f : tries) {
        const D3D12_RESOURCE_DESC d = buffer_desc(size, f);
        hr = g_dev->CreatePlacedResource(heap, offset, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                         reinterpret_cast<void**>(&r));
        std::printf("INFO: %s: placed buffer with flags 0x%x: hr 0x%08lx\n", what, static_cast<unsigned>(f), static_cast<unsigned long>(hr));
        if (f != D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS && r) break;
        if (f == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS && r) {   // informational only
            r->Release();
            r = nullptr;
        }
    }
    return r;
}

// GPU -> CPU and CPU -> GPU through `cpu` (the caller's own pointer to the bytes behind `res`).
static void coherence(ID3D12Resource* res, uint8_t* cpu, ID3D12Resource* upload, uint8_t* up, ID3D12Resource* readback, uint8_t* rb,
                      const char* what) {
    constexpr UINT64 kLen = 65536;
    char line[200];
    bool gpu_to_cpu = true, cpu_to_gpu = true;
    for (int round = 0; round < 4; ++round) {
        for (UINT64 i = 0; i < kLen; ++i) up[i] = static_cast<uint8_t>(i * 7 + round * 31 + 1);
        g_list->CopyBufferRegion(res, 0, upload, 0, kLen);
        gpu_to_cpu &= submit();
        gpu_to_cpu &= std::memcmp(cpu, up, kLen) == 0;
        for (UINT64 i = 0; i < kLen; ++i) cpu[i] = static_cast<uint8_t>(i * 13 + round * 17 + 5);
        std::memset(rb, 0, kLen);
        g_list->CopyBufferRegion(readback, 0, res, 0, kLen);
        cpu_to_gpu &= submit();
        cpu_to_gpu &= std::memcmp(cpu, rb, kLen) == 0;
    }
    std::snprintf(line, sizeof line, "%s: the caller's memory shows what the GPU wrote (4 rounds)", what);
    check(gpu_to_cpu, line);
    std::snprintf(line, sizeof line, "%s: the GPU reads what the caller wrote, with no Map (4 rounds)", what);
    check(cpu_to_gpu, line);
}

int main(int argc, char** argv) {
    const bool reserve = argc > 1 && std::atoi(argv[1]) == 1;
    HMODULE host = LoadLibraryA("bx_host.dll");
    auto init = host ? reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_init"))) : nullptr;
    g_stats = host ? reinterpret_cast<StatsFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_stats"))) : nullptr;
    if (!init || init() != 0 || !g_stats) {
        std::printf("FAIL: bx_host\n");
        return 1;
    }
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device3), reinterpret_cast<void**>(&g_dev)))) {
        std::printf("FAIL: D3D12 device (ID3D12Device3)\n");
        return 1;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_queue));
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&g_alloc));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                             reinterpret_cast<void**>(&g_list));
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ID3D12Resource* upload = committed(D3D12_HEAP_TYPE_UPLOAD, 1 << 20, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* readback = committed(D3D12_HEAP_TYPE_READBACK, 1 << 20, D3D12_RESOURCE_STATE_COPY_DEST);
    uint8_t* up = nullptr;
    uint8_t* rb = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&up));
    readback->Map(0, nullptr, reinterpret_cast<void**>(&rb));
    g_list->CopyBufferRegion(readback, 0, upload, 0, 16);
    submit();

    // --- A. a 1 GiB section, opened as a heap ---
    constexpr UINT64 kSection = 1ull << 30;
    constexpr UINT64 kAt = 65536ull * 4099;   // a page well inside
    std::printf("INFO: section kind: %s\n", reserve ? "reserved (SEC_RESERVE), pages committed through the view" : "committed (SEC_COMMIT)");
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | (reserve ? SEC_RESERVE : SEC_COMMIT),
                                        static_cast<DWORD>(kSection >> 32), static_cast<DWORD>(kSection), nullptr);
    check(section != nullptr, "1 GiB section created");
    const double base = footprint_mib();
    ID3D12Heap* heap = nullptr;
    HRESULT hr = g_dev->OpenExistingHeapFromFileMapping(section, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    std::printf("INFO: OpenExistingHeapFromFileMapping: hr 0x%08lx\n", static_cast<unsigned long>(hr));
    check(SUCCEEDED(hr) && heap, "the section opened as a D3D12 heap");
    if (heap) {
        const D3D12_HEAP_DESC hd = heap->GetDesc();
        std::printf("INFO: heap: %llu MiB, type %d, CPU page property %d, flags 0x%x, alignment %llu\n",
                    static_cast<unsigned long long>(hd.SizeInBytes >> 20), static_cast<int>(hd.Properties.Type),
                    static_cast<int>(hd.Properties.CPUPageProperty), static_cast<unsigned>(hd.Flags),
                    static_cast<unsigned long long>(hd.Alignment));
        std::printf("INFO: footprint after opening the heap: %+.0f MiB\n", footprint_mib() - base);
        // Two views of the same 64 KiB page, as a page pool maps one page at several addresses.
        auto* v1 = static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, static_cast<DWORD>(kAt >> 32), static_cast<DWORD>(kAt), 65536));
        auto* v2 = static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, static_cast<DWORD>(kAt >> 32), static_cast<DWORD>(kAt), 65536));
        bool mapped = v1 && v2;
        if (mapped && reserve) mapped = VirtualAlloc(v1, 65536, MEM_COMMIT, PAGE_READWRITE) && VirtualAlloc(v2, 65536, MEM_COMMIT, PAGE_READWRITE);
        check(mapped, "two views of one 64 KiB page of the section");
        ID3D12Resource* res = mapped ? placed(heap, kAt, 65536, "section heap") : nullptr;
        check(res != nullptr, "a buffer placed on the section heap at that page");
        if (res) {
            coherence(res, v1, upload, up, readback, rb, "section heap");
            check(std::memcmp(v1, v2, 65536) == 0, "the second view shows the same bytes");
            DWORD got = 0;
            char self[MAX_PATH] = {};
            GetModuleFileNameA(nullptr, self, MAX_PATH);
            HANDLE file = CreateFileA(self, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            const bool read_ok = file != INVALID_HANDLE_VALUE && ReadFile(file, v1, 4096, &got, nullptr) && got == 4096;
            std::memset(rb, 0, 4096);
            g_list->CopyBufferRegion(readback, 0, res, 0, 4096);
            submit();
            check(read_ok && std::memcmp(rb, v1, 4096) == 0 && rb[0] == 'M' && rb[1] == 'Z', "ReadFile into the view is what the GPU then reads");
            std::printf("INFO: footprint after using one page of the 1 GiB heap: %+.0f MiB\n", footprint_mib() - base);
            // A page the views never touched, written only by the GPU, then seen by a later view.
            constexpr UINT64 kOther = 65536ull * 9001;
            ID3D12Resource* other = placed(heap, kOther, 65536, "section heap, untouched page");
            if (other) {
                for (UINT64 i = 0; i < 65536; ++i) up[i] = static_cast<uint8_t>(i * 3 + 9);
                g_list->CopyBufferRegion(other, 0, upload, 0, 65536);
                submit();
                auto* v3 = static_cast<uint8_t*>(
                    MapViewOfFile(section, FILE_MAP_ALL_ACCESS, static_cast<DWORD>(kOther >> 32), static_cast<DWORD>(kOther), 65536));
                if (v3 && reserve) VirtualAlloc(v3, 65536, MEM_COMMIT, PAGE_READWRITE);
                check(v3 && std::memcmp(v3, up, 65536) == 0, "a page first written by the GPU shows those bytes in a view mapped afterwards");
            } else {
                check(false, "a buffer placed on an untouched page of the section heap");
            }
        }
        // A reserved BC1 texture with its tiles on the section heap.
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = 512;
        td.Height = 512;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = DXGI_FORMAT_BC1_UNORM;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        ID3D12Resource* tex = nullptr;
        hr = g_dev->CreateReservedResource(&td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&tex));
        const bool tiles = !(argc > 2 && std::strcmp(argv[2], "notiles") == 0);
        if (!tiles) {
            std::printf("INFO: tile check skipped on request\n");
        } else if (tex) {
            std::printf("INFO: reserved texture created; mapping two tiles to the section heap\n");
            std::fflush(stdout);
            constexpr UINT64 kTile = 65536ull * 12000;
            D3D12_TILED_RESOURCE_COORDINATE at{};
            D3D12_TILE_REGION_SIZE size{};
            size.NumTiles = 2;   // 512x512 BC1 = 128 KiB = 2 tiles
            const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
            const UINT start = static_cast<UINT>(kTile / 65536), range = 2;
            g_queue->UpdateTileMappings(tex, 1, &at, &size, heap, 1, &flags, &start, &range, D3D12_TILE_MAPPING_FLAG_NONE);
            g_queue->Signal(g_fence, ++g_value);
            g_fence->SetEventOnCompletion(g_value, g_event);
            std::printf("INFO: tile mapping %s\n", WaitForSingleObject(g_event, 20000) == WAIT_OBJECT_0 ? "completed" : "did not complete in 20 s");
            std::fflush(stdout);
            uint32_t* words = reinterpret_cast<uint32_t*>(up);
            for (UINT i = 0; i < 128 * 128 * 2; ++i) words[i] = 0x9E3779B9u * (i + 1);
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = tex;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = upload;
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Footprint = {DXGI_FORMAT_BC1_UNORM, 512, 512, 1, 128 * 8};
            g_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            const bool done = submit();
            auto* tv = static_cast<uint8_t*>(
                MapViewOfFile(section, FILE_MAP_ALL_ACCESS, static_cast<DWORD>(kTile >> 32), static_cast<DWORD>(kTile), 131072));
            if (tv && reserve) VirtualAlloc(tv, 131072, MEM_COMMIT, PAGE_READWRITE);
            unsigned nonzero = 0;
            if (tv)
                for (UINT i = 0; i < 131072; ++i) nonzero += tv[i] != 0;
            std::printf("INFO: reserved BC1 texture with tiles on the section heap: upload %s; %u of 131072 bytes of those section pages are non-zero\n",
                        done ? "done" : "timed out", nonzero);
            check(done && nonzero > 100000, "texture tiles mapped to the section heap live in the section's pages");
        } else {
            std::printf("INFO: reserved texture not created (hr 0x%08lx); tile check skipped\n", static_cast<unsigned long>(hr));
        }
    }

    // --- B. VirtualAlloc memory, opened as a heap ---
    constexpr SIZE_T kMem = 64u << 20;
    auto* mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, kMem, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    ID3D12Heap* aheap = nullptr;
    hr = g_dev->OpenExistingHeapFromAddress(mem, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&aheap));
    std::printf("INFO: OpenExistingHeapFromAddress: hr 0x%08lx\n", static_cast<unsigned long>(hr));
    check(SUCCEEDED(hr) && aheap, "VirtualAlloc memory opened as a D3D12 heap");
    if (aheap) {
        ID3D12Resource* res = placed(aheap, 65536 * 5, 65536, "address heap");
        check(res != nullptr, "a buffer placed on the address heap");
        if (res) coherence(res, mem + 65536 * 5, upload, up, readback, rb, "address heap");
    }
    std::printf("RESULT: %d failed\n", g_failed);
    return g_failed ? 1 : 0;
}
