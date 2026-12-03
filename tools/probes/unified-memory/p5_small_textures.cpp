// Probe P5 (Milestone 0): what many small textures cost on the host layer, committed versus reserved.
// Standalone and synthetic. Footprint is the process's phys_footprint, read through bx_host.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <vector>

using InitFn = LONG (*)(void);
using StatsFn = int (*)(uint64_t*);
static StatsFn g_stats;
static ID3D12Device* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;

static double footprint_mib() {
    uint64_t s[5] = {};
    g_stats(s);
    return static_cast<double>(s[0]) / (1024.0 * 1024.0);
}

static void settle() {
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    WaitForSingleObject(g_event, 30000);
    Sleep(1000);
}

static D3D12_RESOURCE_DESC texture(DXGI_FORMAT format, UINT w, UINT h, bool reserved) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Layout = reserved ? D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return d;
}

static void measure(const char* name, DXGI_FORMAT format, UINT w, UINT h, bool reserved, int count) {
    const D3D12_RESOURCE_DESC d = texture(format, w, h, reserved);
    const D3D12_RESOURCE_ALLOCATION_INFO info = g_dev->GetResourceAllocationInfo(0, 1, &d);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    std::vector<ID3D12Resource*> made;
    made.reserve(count);
    const double before = footprint_mib();
    HRESULT hr = S_OK;
    for (int i = 0; i < count; ++i) {
        ID3D12Resource* r = nullptr;
        hr = reserved ? g_dev->CreateReservedResource(&d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r))
                      : g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                       __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
        if (FAILED(hr) || !r) break;
        made.push_back(r);
    }
    settle();
    const double after = footprint_mib();
    std::printf("INFO: %d %s %ux%u %s textures (host says %llu bytes each, last hr 0x%08lx): %+.0f MiB, %.1f KiB each\n",
                static_cast<int>(made.size()), reserved ? "reserved, unmapped" : "committed", w, h, name,
                static_cast<unsigned long long>(info.SizeInBytes), static_cast<unsigned long>(hr), after - before,
                made.empty() ? 0.0 : (after - before) * 1024.0 / static_cast<double>(made.size()));
    for (ID3D12Resource* r : made) r->Release();
    settle();
    std::printf("INFO:   after releasing them: %+.0f MiB against the figure before\n", footprint_mib() - before);
    std::fflush(stdout);
}

int main() {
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
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    settle();
    constexpr int kCount = 10000;
    measure("RGBA16F", DXGI_FORMAT_R16G16B16A16_FLOAT, 16, 4, false, kCount);
    measure("RGBA16F", DXGI_FORMAT_R16G16B16A16_FLOAT, 16, 4, true, kCount);
    measure("BC1", DXGI_FORMAT_BC1_UNORM, 128, 128, false, kCount);
    measure("BC1", DXGI_FORMAT_BC1_UNORM, 128, 128, true, kCount);
    measure("BC7", DXGI_FORMAT_BC7_UNORM, 64, 64, false, kCount);
    std::printf("RESULT: done\n");
    return 0;
}
