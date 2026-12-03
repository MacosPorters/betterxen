// Probe P7 (Milestone 0): can GPU-written textures be reserved resources on the host layer, cost nothing
// while unmapped, and work once tiles are mapped? One case per process: argv[1] = 0 render target,
// 1 depth, 2 unordered access. Standalone and synthetic.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using InitFn = LONG (*)(void);
using StatsFn = int (*)(uint64_t*);
static StatsFn g_stats;
static ID3D12Device* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;

static double footprint_mib() {
    uint64_t s[5] = {};
    g_stats(s);
    return static_cast<double>(s[0]) / (1024.0 * 1024.0);
}

static bool wait_queue() {
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    return WaitForSingleObject(g_event, 30000) == WAIT_OBJECT_0;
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

static ID3D12Resource* buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

static D3D12_RESOURCE_DESC texture(DXGI_FORMAT format, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
    d.Flags = flags;
    return d;
}

// One heap behind every tile of `tex`.
static HRESULT map_all(ID3D12Resource* tex, ID3D12Heap** out) {
    UINT total = 0, count = 1;
    D3D12_PACKED_MIP_INFO packed{};
    D3D12_TILE_SHAPE shape{};
    D3D12_SUBRESOURCE_TILING tiling{};
    g_dev->GetResourceTiling(tex, &total, &packed, &shape, &count, 0, &tiling);
    if (!total) return E_FAIL;
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = static_cast<UINT64>(total) * 65536;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    const HRESULT hr = g_dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(out));
    if (FAILED(hr) || !*out) return FAILED(hr) ? hr : E_FAIL;
    D3D12_TILED_RESOURCE_COORDINATE at{};
    D3D12_TILE_REGION_SIZE size{};
    size.NumTiles = total;
    const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
    const UINT start = 0, range = total;
    g_queue->UpdateTileMappings(tex, 1, &at, &size, *out, 1, &flags, &start, &range, D3D12_TILE_MAPPING_FLAG_NONE);
    wait_queue();
    return S_OK;
}

int main(int argc, char** argv) {
    HMODULE host = LoadLibraryA("bx_host.dll");
    auto init = host ? reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_init"))) : nullptr;
    g_stats = host ? reinterpret_cast<StatsFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_stats"))) : nullptr;
    if (!init || init() != 0 || !g_stats) {
        std::printf("FAIL: bx_host\n");
        return 1;
    }
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_dev)))) {
        std::printf("FAIL: D3D12 device\n");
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

    constexpr UINT kW = 1024, kH = 1024;
    ID3D12Resource* upload = buffer(D3D12_HEAP_TYPE_UPLOAD, UINT64(kW) * kH * 4, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* readback = buffer(D3D12_HEAP_TYPE_READBACK, UINT64(kW) * kH * 4, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t* up = nullptr;
    uint32_t* rb = nullptr;
    upload->Map(0, nullptr, reinterpret_cast<void**>(&up));
    readback->Map(0, nullptr, reinterpret_cast<void**>(&rb));
    g_list->CopyBufferRegion(readback, 0, upload, 0, 16);
    submit();

    const int which = argc > 1 ? std::atoi(argv[1]) : 0;
    const char* name = which == 0 ? "render-target BGRA8" : which == 1 ? "depth D32" : "unordered-access RGBA8";
    const DXGI_FORMAT format = which == 0 ? DXGI_FORMAT_B8G8R8A8_UNORM : which == 1 ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    const D3D12_RESOURCE_FLAGS flags = which == 0 ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                                       : which == 1 ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                                                    : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    // --- A. thirty 3840x2160 reserved textures, never mapped: what do they cost? ---
    {
        const D3D12_RESOURCE_DESC big = texture(format, 3840, 2160, flags);
        std::vector<ID3D12Resource*> made;
        HRESULT hr = S_OK;
        const double before = footprint_mib();
        for (int i = 0; i < 30; ++i) {
            ID3D12Resource* r = nullptr;
            hr = g_dev->CreateReservedResource(&big, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
            if (FAILED(hr) || !r) break;
            made.push_back(r);
        }
        g_list->CopyBufferRegion(readback, 0, upload, 0, 16);
        submit();
        Sleep(1500);
        std::printf("INFO: %d reserved, unmapped 3840x2160 %s textures (last hr 0x%08lx): footprint %+.0f MiB after an unrelated GPU submission\n",
                    static_cast<int>(made.size()), name, static_cast<unsigned long>(hr), footprint_mib() - before);
        for (ID3D12Resource* r : made) r->Release();
    }

    // --- B. one 1024x1024 reserved texture: map it, write it the way its kind is written, read it back ---
    const D3D12_RESOURCE_DESC td = texture(format, kW, kH, flags);
    ID3D12Resource* tex = nullptr;
    HRESULT hr = g_dev->CreateReservedResource(&td, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&tex));
    std::printf("%s: reserved 1024x1024 %s texture created (hr 0x%08lx)\n", tex ? "PASS" : "FAIL", name, static_cast<unsigned long>(hr));
    if (!tex) return 1;
    ID3D12Heap* heap = nullptr;
    hr = map_all(tex, &heap);
    std::printf("%s: all its tiles mapped to a heap (hr 0x%08lx)\n", SUCCEEDED(hr) ? "PASS" : "FAIL", static_cast<unsigned long>(hr));
    if (FAILED(hr)) return 1;

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = tex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    D3D12_TEXTURE_COPY_LOCATION out{};
    out.pResource = readback;
    out.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    D3D12_TEXTURE_COPY_LOCATION in{};
    in.pResource = tex;
    in.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    std::memset(rb, 0xEE, UINT64(kW) * kH * 4);
    unsigned wrong = 0;
    bool ok = false;
    if (which == 0 || which == 1) {
        D3D12_DESCRIPTOR_HEAP_DESC dh{};
        dh.Type = which == 0 ? D3D12_DESCRIPTOR_HEAP_TYPE_RTV : D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dh.NumDescriptors = 1;
        ID3D12DescriptorHeap* views = nullptr;
        g_dev->CreateDescriptorHeap(&dh, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&views));
        // The handle is returned by value; widl-style headers differ in how, so read it through the vtable-free helper.
        D3D12_CPU_DESCRIPTOR_HANDLE handle{};
#if defined(__GNUC__)
        views->GetCPUDescriptorHandleForHeapStart(&handle);
#else
        handle = views->GetCPUDescriptorHandleForHeapStart();
#endif
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = which == 0 ? D3D12_RESOURCE_STATE_RENDER_TARGET : D3D12_RESOURCE_STATE_DEPTH_WRITE;
        g_list->ResourceBarrier(1, &b);
        if (which == 0) {
            g_dev->CreateRenderTargetView(tex, nullptr, handle);
            const float colour[4] = {1.0f, 0.5f, 0.25f, 1.0f};   // BGRA8: B=0x40 G=0x80 R=0xFF A=0xFF
            g_list->ClearRenderTargetView(handle, colour, 0, nullptr);
        } else {
            g_dev->CreateDepthStencilView(tex, nullptr, handle);
            g_list->ClearDepthStencilView(handle, D3D12_CLEAR_FLAG_DEPTH, 0.75f, 0, 0, nullptr);
        }
        b.Transition.StateBefore = b.Transition.StateAfter;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_list->ResourceBarrier(1, &b);
        out.PlacedFootprint.Footprint = {which == 0 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R32_FLOAT, kW, kH, 1, kW * 4};
        g_list->CopyTextureRegion(&out, 0, 0, 0, &in, nullptr);
        ok = submit();
        float depth = 0.75f;
        uint32_t expect = 0xFFFF8040u;
        if (which == 1) std::memcpy(&expect, &depth, 4);
        for (UINT i = 0; i < kW * kH; ++i) {
            const uint32_t v = rb[i];
            // BGRA8 clear of (1, 0.5, 0.25, 1): allow the two roundings of 0.5 and 0.25.
            const bool same = which == 1 ? v == expect
                                         : ((v >> 24) == 0xFF && ((v >> 16) & 0xFF) == 0xFF && (((v >> 8) & 0xFF) == 0x80 || ((v >> 8) & 0xFF) == 0x7F) &&
                                            ((v & 0xFF) == 0x40 || (v & 0xFF) == 0x3F));
            wrong += !same;
        }
        std::printf("%s: cleared as a %s and read back: %u of %u texels wrong (first 0x%08x)\n", ok && wrong == 0 ? "PASS" : "FAIL",
                    which == 0 ? "render target" : "depth buffer", wrong, kW * kH, rb[0]);
    } else {
        // No compute shader here: the storage is exercised with a copy in and a copy out.
        for (UINT i = 0; i < kW * kH; ++i) up[i] = 0xFF000000u | (i * 2654435761u >> 8);
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = tex;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = upload;
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, 1, kW * 4};
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        g_list->ResourceBarrier(1, &b);
        g_list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        g_list->ResourceBarrier(1, &b);
        out.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kW, kH, 1, kW * 4};
        g_list->CopyTextureRegion(&out, 0, 0, 0, &in, nullptr);
        ok = submit();
        for (UINT i = 0; i < kW * kH; ++i) wrong += rb[i] != up[i];
        std::printf("%s: copied into and out of (shader writes not tested): %u of %u texels wrong\n", ok && wrong == 0 ? "PASS" : "FAIL", wrong,
                    kW * kH);
    }
    std::printf("RESULT: done\n");
    return 0;
}
