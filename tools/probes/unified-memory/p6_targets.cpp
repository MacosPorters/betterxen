// Probe P6 (Milestone 0): what GPU-written textures cost on the host layer while they are never used.
// Standalone and synthetic. Footprint is the process's phys_footprint, read through bx_host.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
static ID3D12Resource* g_a;
static ID3D12Resource* g_b;

static double footprint_mib() {
    uint64_t s[5] = {};
    g_stats(s);
    return static_cast<double>(s[0]) / (1024.0 * 1024.0);
}

// An unrelated GPU submission (a 16-byte buffer copy), then a pause.
static void submit_something() {
    g_list->CopyBufferRegion(g_b, 0, g_a, 0, 16);
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    WaitForSingleObject(g_event, 30000);
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    Sleep(1500);
}

static ID3D12Resource* small_buffer(D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = 4096;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

static void measure(const char* name, DXGI_FORMAT format, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags, int count) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    const UINT64 each = g_dev->GetResourceAllocationInfo(0, 1, &d).SizeInBytes;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    std::vector<ID3D12Resource*> made;
    const double before = footprint_mib();
    HRESULT hr = S_OK;
    for (int i = 0; i < count; ++i) {
        ID3D12Resource* r = nullptr;
        hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                            reinterpret_cast<void**>(&r));
        if (FAILED(hr) || !r) break;
        made.push_back(r);
    }
    const double created = footprint_mib();
    submit_something();
    const double later = footprint_mib();
    const double nominal = static_cast<double>(each) * static_cast<double>(made.size()) / (1024.0 * 1024.0);
    std::printf("INFO: %d never-used %ux%u %s textures (host says %.0f MiB in all, last hr 0x%08lx): footprint %+.0f MiB at creation, "
                "%+.0f MiB after an unrelated GPU submission\n",
                static_cast<int>(made.size()), w, h, name, nominal, static_cast<unsigned long>(hr), created - before, later - before);
    for (ID3D12Resource* r : made) r->Release();
    submit_something();
    std::printf("INFO:   after releasing them: %+.0f MiB against the figure before\n", footprint_mib() - before);
    std::fflush(stdout);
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
    g_a = small_buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_b = small_buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    submit_something();
    // One case per process (argv[1]): a host may keep and reuse its pools, so cases run in one
    // process hide each other's cost.
    struct Case {
        const char* name;
        DXGI_FORMAT format;
        UINT w, h;
        D3D12_RESOURCE_FLAGS flags;
        int count;
    };
    const Case cases[] = {
        {"render-target BGRA8", DXGI_FORMAT_B8G8R8A8_UNORM, 3840, 2160, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, 30},
        {"unordered-access RGBA8", DXGI_FORMAT_R8G8B8A8_UNORM, 3840, 2160, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, 30},
        {"depth D32", DXGI_FORMAT_D32_FLOAT, 3840, 2160, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, 30},
        {"plain RGBA8", DXGI_FORMAT_R8G8B8A8_UNORM, 3840, 2160, D3D12_RESOURCE_FLAG_NONE, 30},
        {"plain RGBA16F", DXGI_FORMAT_R16G16B16A16_FLOAT, 16, 4, D3D12_RESOURCE_FLAG_NONE, 10000},
        {"plain BC1", DXGI_FORMAT_BC1_UNORM, 128, 128, D3D12_RESOURCE_FLAG_NONE, 10000},
        {"plain BC7", DXGI_FORMAT_BC7_UNORM, 64, 64, D3D12_RESOURCE_FLAG_NONE, 10000},
    };
    const int only = argc > 1 ? std::atoi(argv[1]) : 0;
    if (only < 0 || only >= static_cast<int>(sizeof(cases) / sizeof(cases[0]))) return 2;
    const Case& c = cases[only];
    measure(c.name, c.format, c.w, c.h, c.flags, c.count);
    std::printf("RESULT: done\n");
    return 0;
}
