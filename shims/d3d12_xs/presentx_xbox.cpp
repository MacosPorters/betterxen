/*
 * ID3D12CommandQueue::PresentX as titles call it on the Xbox-layout queue (authorized GDK
 * documentation: PresentX(PlaneCount, const D3D12XBOX_PRESENT_PLANE_PARAMETERS*,
 * const D3D12XBOX_PRESENT_PARAMETERS*)). This is separate from presentx.h, BetterXen's own
 * swapchain bridge for synthetic fixtures.
 *
 * On the first present, a host DXGI flip-model swapchain is created on the title's top-level
 * window (the visible window owned by this process), sized to plane 0's first resource. Each
 * present copies that resource into the current back buffer when formats and sizes match, and
 * otherwise leaves the back buffer unchanged (logged once), then presents with sync interval 0: frame pacing
 * is the title's own, through the frame events (frame_pacing.cpp).
 *
 * Several planes, or source and destination rectangles, are composed the way the console's display
 * hardware composes them (authorized GDK documentation, "Hardware overlays"): plane 0 is the
 * background plane and plane 1 the HUD plane in front of it; content is premultiplied alpha; a
 * plane's source rectangle (pSrcViewRects) is in texels of its resource, its destination rectangle
 * (pDestPlacementBase, D3D12XBOX_VIEW_RECT) is normalized to the output; a plane left out is black
 * with alpha 0. Each plane is drawn, scaled with a bilinear filter, over transparent black in plane
 * order with the blend ONE, INV_SRC_ALPHA into a texture of the swapchain's size, which is copied
 * to the back buffer. The shaders are compiled at the first such present with the GDK's PC
 * dxcompiler.dll (bx_console_compile_hlsl); without it plane 0 is copied as before (logged). Colour
 * spaces other than RGB full G2.2 P709 (the SDR case) are composed as SDR, in plane order (logged
 * once); for HDR the documentation puts the scene in plane 1 and the UI in plane 0.
 */
#include "console_pipelines.h"
#include "stop_request.h"
#include "xbox_facade.h"

#include <dxgi1_4.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct PlaneParameters {   // D3D12XBOX_PRESENT_PLANE_PARAMETERS
    UINT64 Token;
    UINT ResourceCount;
    ID3D12Resource** ppResources;
    D3D12_RECT* pSrcViewRects;
    void* pDestPlacementBase;
    UINT ColorSpace;
    UINT ScaleFilter;
    UINT ExtendedDescCount;
    void* pExtendedDescs;
    UINT Flags;
};
static_assert(sizeof(PlaneParameters) == 72, "D3D12XBOX_PRESENT_PLANE_PARAMETERS layout");

constexpr UINT kBuffers = 3;

struct Presenter {
    std::mutex lock;
    bool failed = false;
    ID3D12CommandQueue* queue = nullptr;       // host queue the swapchain was made for
    IDXGISwapChain3* swapchain = nullptr;
    ID3D12CommandAllocator* allocators[kBuffers] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fence_values[kBuffers] = {};
    UINT64 next_value = 1;
    HANDLE event = nullptr;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT width = 0, height = 0;
    UINT64 presents = 0;
};
Presenter g;

std::atomic<uint64_t> g_fps_presents{0};
std::atomic<bool> g_fps_thread_started{false};

DWORD WINAPI fps_title_thread(LPVOID param) {
    HWND window = static_cast<HWND>(param);
    char base[128] = "BetterXen";
    DWORD_PTR got = 0;
    if (SendMessageTimeoutA(window, WM_GETTEXT, sizeof(base), reinterpret_cast<LPARAM>(base),
                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 100, &got) &&
        got > 0 && base[0]) {
        base[sizeof(base) - 1] = '\0';
    }
    ULONGLONG last_ms = GetTickCount64();
    uint64_t last_n = g_fps_presents.load(std::memory_order_relaxed);
    while (IsWindow(window)) {
        Sleep(500);
        const ULONGLONG now_ms = GetTickCount64();
        const ULONGLONG dt_ms = now_ms - last_ms;
        if (dt_ms < 200) continue;
        const uint64_t cur_n = g_fps_presents.load(std::memory_order_relaxed);
        const uint64_t dn = cur_n - last_n;
        const double fps = static_cast<double>(dn) * 1000.0 / static_cast<double>(dt_ms);
        const double frame_ms = dn ? static_cast<double>(dt_ms) / static_cast<double>(dn) : 0.0;
        char title[256];
        std::snprintf(title, sizeof(title), "%s | %.1f FPS (%.1f ms)", base, fps, frame_ms);
        SendMessageTimeoutA(window, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(title), SMTO_ABORTIFHUNG | SMTO_NORMAL, 50,
                            nullptr);
        last_ms = now_ms;
        last_n = cur_n;
    }
    return 0;
}

void start_fps_title_thread(HWND window) {
    if (!window || g_fps_thread_started.exchange(true)) return;
    HANDLE h = CreateThread(nullptr, 0, fps_title_thread, window, 0, nullptr);
    if (h) CloseHandle(h);
}


struct FindWindow {
    DWORD pid;
    HWND found;
};
BOOL CALLBACK find_window(HWND window, LPARAM param) {
    auto* f = reinterpret_cast<FindWindow*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == f->pid && IsWindowVisible(window) && !GetWindow(window, GW_OWNER)) {
        f->found = window;
        return FALSE;
    }
    return TRUE;
}

void log_hr(const char* what, HRESULT hr) {
    char detail[160];
    std::snprintf(detail, sizeof(detail), "%s hr=0x%08lx", what, static_cast<unsigned long>(hr));
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", detail);
}

DXGI_FORMAT swapchain_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return f;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

bool create_locked(ID3D12CommandQueue* queue, const D3D12_RESOURCE_DESC& source) {
    FindWindow f{GetCurrentProcessId(), nullptr};
    EnumWindows(find_window, reinterpret_cast<LPARAM>(&f));
    if (!f.found) {
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", "no visible window owned by the title; frames not shown");
        return false;
    }
    start_fps_title_thread(f.found);
    using CreateFactory2 = HRESULT(WINAPI*)(UINT, REFIID, void**);
    HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
    auto create_factory = dxgi ? reinterpret_cast<CreateFactory2>(reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory2"))) : nullptr;
    IDXGIFactory2* factory = nullptr;
    HRESULT hr = create_factory ? create_factory(0, __uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory)) : E_NOINTERFACE;
    if (FAILED(hr)) {
        log_hr("CreateDXGIFactory2", hr);
        return false;
    }
    g.width = static_cast<UINT>(source.Width);
    g.height = source.Height;
    g.format = swapchain_format(source.Format);
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = g.width;
    desc.Height = g.height;
    desc.Format = g.format;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kBuffers;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* chain1 = nullptr;
    hr = factory->CreateSwapChainForHwnd(queue, f.found, &desc, nullptr, nullptr, &chain1);
    factory->Release();
    if (FAILED(hr)) {
        log_hr("CreateSwapChainForHwnd", hr);
        return false;
    }
    hr = chain1->QueryInterface(__uuidof(IDXGISwapChain3), reinterpret_cast<void**>(&g.swapchain));
    chain1->Release();
    if (FAILED(hr)) {
        log_hr("IDXGISwapChain3", hr);
        return false;
    }
    ID3D12Device* device = nullptr;
    hr = queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    for (UINT i = 0; SUCCEEDED(hr) && i < kBuffers; ++i) {
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                            reinterpret_cast<void**>(&g.allocators[i]));
    }
    if (SUCCEEDED(hr)) {
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.allocators[0], nullptr,
                                       __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&g.list));
    }
    if (SUCCEEDED(hr)) hr = g.list->Close();
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g.fence));
    if (device) device->Release();
    g.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr) || !g.event) {
        log_hr("present resources", FAILED(hr) ? hr : E_OUTOFMEMORY);
        return false;
    }
    g.queue = queue;
    char detail[160];
    std::snprintf(detail, sizeof(detail), "swapchain %ux%u format=%d on the title window (title buffer format=%d)", g.width,
                  g.height, static_cast<int>(g.format), static_cast<int>(source.Format));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "presentx_xbox", detail);
    return true;
}

void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    list->ResourceBarrier(1, &b);
}

/* Plane composition (see the file comment). Created at the first present that needs it. */
constexpr UINT kMaxPlanes = 4;

struct Composer {
    bool tried = false;
    bool ready = false;
    ID3D12RootSignature* root = nullptr;
    ID3D12PipelineState* pso = nullptr;
    ID3D12DescriptorHeap* srvs = nullptr;   // shader-visible, kMaxPlanes per back buffer
    ID3D12DescriptorHeap* rtv = nullptr;
    ID3D12Resource* target = nullptr;       // swapchain-sized, the composed frame
    UINT srv_size = 0;
};
Composer c;

const char kComposeRoot[] =
    "#define RS \"RootConstants(num32BitConstants=8, b0), DescriptorTable(SRV(t0)), "
    "StaticSampler(s0, filter=FILTER_MIN_MAG_MIP_LINEAR, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP)\"\n"
    "cbuffer Place : register(b0) { float4 dst; float4 src; };\n";

// A quad over the destination rectangle (normalized, y down), sampling the source rectangle (uv).
const char kComposeVs[] =
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "[RootSignature(RS)] V main(uint id : SV_VertexID) {\n"
    "    float2 c = float2(id & 1, id >> 1);\n"
    "    float2 p = lerp(dst.xy, dst.zw, c);\n"
    "    V o; o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); o.uv = lerp(src.xy, src.zw, c); return o;\n"
    "}\n";

const char kComposePs[] =
    "Texture2D<float4> plane : register(t0);\n"
    "SamplerState linear_clamp : register(s0);\n"
    "[RootSignature(RS)] float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0 {\n"
    "    return plane.Sample(linear_clamp, uv);\n"
    "}\n";

bool composer_ready(ID3D12Device* device) {
    if (c.tried) return c.ready;
    c.tried = true;
    std::vector<uint8_t> vs, ps;
    std::string why;
    const std::string vs_src = std::string(kComposeRoot) + kComposeVs;
    const std::string ps_src = std::string(kComposeRoot) + kComposePs;
    if (!bx_console_compile_hlsl(vs_src.c_str(), false, vs, why) || !bx_console_compile_hlsl(ps_src.c_str(), true, ps, why)) {
        const std::string detail = "plane composition unavailable (" + why + "); plane 0 is copied as is";
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", detail.c_str());
        return false;
    }
    HRESULT hr = device->CreateRootSignature(0, vs.data(), vs.size(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&c.root));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = c.root;
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = TRUE;   // premultiplied alpha: out = src + dst * (1 - src.a)
    b.SrcBlend = D3D12_BLEND_ONE;
    b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    b.BlendOp = D3D12_BLEND_OP_ADD;
    b.SrcBlendAlpha = D3D12_BLEND_ONE;
    b.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = g.format;
    d.SampleDesc.Count = 1;
    if (SUCCEEDED(hr)) hr = device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(&c.pso));
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = kMaxPlanes * kBuffers;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&heap, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&c.srvs));
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = 1;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (SUCCEEDED(hr)) hr = device->CreateDescriptorHeap(&heap, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&c.rtv));
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC t{};
    t.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    t.Width = g.width;
    t.Height = g.height;
    t.DepthOrArraySize = 1;
    t.MipLevels = 1;
    t.Format = g.format;
    t.SampleDesc.Count = 1;
    t.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (SUCCEEDED(hr)) {
        hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &t, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             __uuidof(ID3D12Resource), reinterpret_cast<void**>(&c.target));
    }
    if (FAILED(hr)) {
        log_hr("plane composition resources (plane 0 is copied as is)", hr);
        return false;
    }
    device->CreateRenderTargetView(c.target, nullptr, c.rtv->GetCPUDescriptorHandleForHeapStart());
    c.srv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    c.ready = true;
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "presentx_xbox", "plane composition ready: planes are composed in order, premultiplied alpha");
    return true;
}

/* Records the composition of `count` planes into c.target, then the copy to `back`. */
void compose(ID3D12Device* device, const PlaneParameters* planes, UINT count, UINT index, ID3D12Resource* back) {
    ID3D12GraphicsCommandList* list = g.list;
    ID3D12Resource* sources[kMaxPlanes] = {};
    UINT n = 0;
    for (UINT i = 0; i < count && n < kMaxPlanes; ++i) {
        ID3D12Resource* r = planes[i].ResourceCount && planes[i].ppResources ? bx_xbox_unwrap_as(planes[i].ppResources[0]) : nullptr;
        bool repeated = false;
        for (UINT k = 0; k < n; ++k) repeated = repeated || sources[k] == r;
        sources[n++] = repeated ? nullptr : r;   // a resource shown twice is transitioned once
    }
    for (UINT i = 0; i < n; ++i) {
        if (sources[i]) barrier(list, sources[i], D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    barrier(list, c.target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = c.rtv->GetCPUDescriptorHandleForHeapStart();
    const FLOAT clear[4] = {0, 0, 0, 0};   // a plane left out is black with alpha 0
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(g.width), static_cast<float>(g.height), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(g.width), static_cast<LONG>(g.height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(c.root);
    list->SetPipelineState(c.pso);
    list->SetDescriptorHeaps(1, &c.srvs);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    for (UINT i = 0; i < count && i < kMaxPlanes; ++i) {
        const PlaneParameters& p = planes[i];
        ID3D12Resource* r = p.ResourceCount && p.ppResources ? bx_xbox_unwrap_as(p.ppResources[0]) : nullptr;
        if (!r) continue;
        const D3D12_RESOURCE_DESC rd = r->GetDesc();
        float place[8] = {0, 0, 1, 1, 0, 0, 1, 1};
        if (p.pDestPlacementBase) std::memcpy(place, p.pDestPlacementBase, 4 * sizeof(float));   // D3D12XBOX_VIEW_RECT
        if (p.pSrcViewRects && rd.Width && rd.Height) {
            const D3D12_RECT& s = p.pSrcViewRects[0];
            place[4] = static_cast<float>(s.left) / static_cast<float>(rd.Width);
            place[5] = static_cast<float>(s.top) / static_cast<float>(rd.Height);
            place[6] = static_cast<float>(s.right) / static_cast<float>(rd.Width);
            place[7] = static_cast<float>(s.bottom) / static_cast<float>(rd.Height);
        }
        const UINT slot = index * kMaxPlanes + i;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = c.srvs->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(slot) * c.srv_size;
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = c.srvs->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += static_cast<UINT64>(slot) * c.srv_size;
        device->CreateShaderResourceView(r, nullptr, cpu);
        list->SetGraphicsRoot32BitConstants(0, 8, place, 0);
        list->SetGraphicsRootDescriptorTable(1, gpu);
        list->DrawInstanced(4, 1, 0, 0);
    }
    barrier(list, c.target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(list, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst{back, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION src{c.target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    barrier(list, back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    barrier(list, c.target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    for (UINT i = 0; i < n; ++i) {
        if (sources[i]) barrier(list, sources[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    }
}


// Diagnostics (off unless BX_PRESENT_DUMP=<folder>): every BX_PRESENT_DUMP_EVERY-th present (default
// 64, at most 32 files, from present BX_PRESENT_DUMP_FROM on) the presented buffer is copied to a readback buffer and written as a BMP,
// downscaled 4x, for looking at frames without screen-recording access.
const wchar_t* dump_folder() {
    static wchar_t folder[MAX_PATH] = L"";
    static const bool on = GetEnvironmentVariableW(L"BX_PRESENT_DUMP", folder, MAX_PATH) > 0;
    return on ? folder : nullptr;
}
UINT64 dump_every() {
    static const UINT64 every = [] {
        char v[16];
        const DWORD n = GetEnvironmentVariableA("BX_PRESENT_DUMP_EVERY", v, sizeof(v));
        const unsigned long k = (n > 0 && n < sizeof(v)) ? std::strtoul(v, nullptr, 10) : 64;
        return static_cast<UINT64>(k ? k : 64);
    }();
    return every;
}

/* BX_PRESENT_DUMP_FROM=<frame>: no dump before that present, so the 32 files cover a later phase. */
UINT64 dump_from() {
    static const UINT64 from = [] {
        char v[16];
        const DWORD n = GetEnvironmentVariableA("BX_PRESENT_DUMP_FROM", v, sizeof(v));
        return static_cast<UINT64>((n > 0 && n < sizeof(v)) ? std::strtoul(v, nullptr, 10) : 0);
    }();
    return from;
}

void dump_frame(ID3D12CommandQueue* queue, ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc, UINT64 frame) {
    static int written = 0;
    if (written >= 32 || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
    const DXGI_FORMAT f = desc.Format;
    const bool bgra = f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    const bool rgba = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (!bgra && !rgba) return;
    ID3D12Device* device = nullptr;
    if (FAILED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device)))) return;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT rows = 0;
    UINT64 row_bytes = 0, total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = total;
    buf.Height = 1;
    buf.DepthOrArraySize = 1;
    buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* readback = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 __uuidof(ID3D12Resource), reinterpret_cast<void**>(&readback));
    if (SUCCEEDED(hr)) hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    if (SUCCEEDED(hr)) hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&list));
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (SUCCEEDED(hr)) {
        barrier(list, source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->Close();
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        queue->Signal(fence, 1);
        fence->SetEventOnCompletion(1, done);
        WaitForSingleObject(done, 5000);
        CloseHandle(done);
        const BYTE* data = nullptr;
        if (SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<BYTE**>(&data))))) {
            const UINT w = static_cast<UINT>(desc.Width) / 4, h = desc.Height / 4;
            const UINT stride = (w * 3 + 3) & ~3u;
            std::vector<BYTE> bmp(54 + static_cast<size_t>(stride) * h, 0);
            auto put32 = [&](size_t at, uint32_t v) { std::memcpy(&bmp[at], &v, 4); };
            bmp[0] = 'B'; bmp[1] = 'M';
            put32(2, static_cast<uint32_t>(bmp.size())); put32(10, 54); put32(14, 40);
            put32(18, w); put32(22, h); bmp[26] = 1; bmp[28] = 24; put32(34, static_cast<uint32_t>(stride * h));
            uint64_t sum = 0;
            for (UINT y = 0; y < h; ++y) {
                const BYTE* row = data + fp.Offset + static_cast<UINT64>(y * 4) * fp.Footprint.RowPitch;
                BYTE* out = &bmp[54 + static_cast<size_t>(h - 1 - y) * stride];
                for (UINT x = 0; x < w; ++x) {
                    const BYTE* px = row + static_cast<size_t>(x) * 16;
                    const BYTE r = bgra ? px[2] : px[0], g = px[1], b = bgra ? px[0] : px[2];
                    out[x * 3 + 0] = b; out[x * 3 + 1] = g; out[x * 3 + 2] = r;
                    sum += r + g + b;
                }
            }
            readback->Unmap(0, nullptr);
            wchar_t path[MAX_PATH];
            std::swprintf(path, MAX_PATH, L"%ls\\frame_%06llu.bmp", dump_folder(), static_cast<unsigned long long>(frame));
            HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD wrote = 0;
                WriteFile(file, bmp.data(), static_cast<DWORD>(bmp.size()), &wrote, nullptr);
                CloseHandle(file);
                ++written;
            }
            char detail[128];
            std::snprintf(detail, sizeof(detail), "frame %llu dumped %ux%u, mean channel value %.1f",
                          static_cast<unsigned long long>(frame), w, h, w && h ? double(sum) / (double(w) * h * 3) : 0.0);
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "present_dump", detail);
        }
    }
    if (fence) fence->Release();
    if (list) list->Release();
    if (alloc) alloc->Release();
    if (readback) readback->Release();
    device->Release();
}
} // namespace

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_queue_present_x(void* self, UINT plane_count, const void* planes_raw,
                                                            const void* parameters) {
    BX_D3D_TRACE("XboxCommandQueue", "PresentX");
    // Call and return times for GetFrameStatisticsX, kept for the first plane's pipeline token.
    struct PresentTimes {
        UINT64 token;
        UINT64 call;
        ~PresentTimes() {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            bx_xbox_frame_stats_present(token, call, static_cast<UINT64>(now.QuadPart));
        }
    } times{plane_count && planes_raw ? static_cast<const PlaneParameters*>(planes_raw)[0].Token : 0, 0};
    {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        times.call = static_cast<UINT64>(now.QuadPart);
    }
    const auto* planes = static_cast<const PlaneParameters*>(planes_raw);
    if (plane_count == 0 || !planes || planes[0].ResourceCount == 0 || !planes[0].ppResources) return S_OK;
    ID3D12Resource* source = bx_xbox_unwrap_as(planes[0].ppResources[0]);
    if (!source) return E_INVALIDARG;
    auto* queue = bx_xbox_host<ID3D12CommandQueue>(self);
    std::lock_guard<std::mutex> guard(g.lock);
    if (g.failed) return S_OK;
    const BxStopSubmission stop(g.queue ? g.queue : queue);   // #823: no present after a stop request
    if (!stop.allowed()) return S_OK;
    const D3D12_RESOURCE_DESC desc = source->GetDesc();
    if (!g.swapchain && !create_locked(queue, desc)) {
        g.failed = true;
        return S_OK;   // the title keeps running; frames are not shown (logged)
    }
    // Limits of the composition, logged once each (GDK documentation, D3D12XBOX_PRESENT_PLANE_PARAMETERS
    // and "Hardware overlays and swap resources"): a plane's resources may be a colour texture and
    // a separate alpha texture (an RGBE + A8 pair, colour first), and with several views (split
    // screen) each view has its own source rectangle.
    static std::atomic<bool> logged_pair{false};
    for (UINT i = 0; i < plane_count; ++i) {
        if (planes[i].ResourceCount > 1 && !logged_pair.exchange(true)) {
            char detail[200];
            std::snprintf(detail, sizeof(detail),
                          "plane %u has %u resources (a colour/alpha pair such as RGBE + A8); only its first resource is "
                          "composed, so a separate alpha is not applied",
                          i, planes[i].ResourceCount);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", detail);
        }
    }
    if (parameters) {
        UINT views = 0;   // D3D12XBOX_PRESENT_PARAMETERS::ViewCount, after a FLOAT
        std::memcpy(&views, static_cast<const char*>(parameters) + 4, sizeof(views));
        static std::atomic<bool> logged_views{false};
        if (views > 1 && !logged_views.exchange(true)) {
            char detail[160];
            std::snprintf(detail, sizeof(detail),
                          "PresentX with %u views; only the first view is composed (its source rectangle and placement)", views);
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", detail);
        }
    }
    const bool layered = plane_count > 1 || planes[0].pSrcViewRects || planes[0].pDestPlacementBase;
    if (layered) {
        static std::atomic<bool> logged_hdr{false};
        bool sdr = true;
        for (UINT i = 0; i < plane_count; ++i) sdr = sdr && planes[i].ColorSpace == 0;   // DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
        if (!sdr && !logged_hdr.exchange(true)) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox",
                        "a plane has a colour space other than RGB full G2.2 P709; planes are composed as SDR, in plane order");
        }
        if (plane_count > kMaxPlanes) {
            static std::atomic<bool> logged_many{false};
            if (!logged_many.exchange(true)) bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", "more than 4 planes; the rest are not shown");
        }
    }
    const UINT index = g.swapchain->GetCurrentBackBufferIndex();
    if (g.fence->GetCompletedValue() < g.fence_values[index]) {
        g.fence->SetEventOnCompletion(g.fence_values[index], g.event);
        WaitForSingleObject(g.event, 2000);
    }
    ID3D12Resource* back = nullptr;
    HRESULT hr = g.swapchain->GetBuffer(index, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&back));
    if (FAILED(hr)) {
        log_hr("GetBuffer", hr);
        return S_OK;
    }
    g.allocators[index]->Reset();
    g.list->Reset(g.allocators[index], nullptr);
    const bool copyable = desc.Width == g.width && desc.Height == g.height && swapchain_format(desc.Format) == g.format &&
                          desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1;
    ID3D12Device* device = nullptr;
    queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    const bool composed = (layered || !copyable) && device && composer_ready(device);
    if (composed) {
        compose(device, planes, plane_count, index, back);
    } else if (copyable) {
        // The title's buffer is assumed to be presentable (PRESENT, i.e. COMMON) when PresentX is called.
        barrier(g.list, source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        barrier(g.list, back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{back, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(g.list, back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        barrier(g.list, source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    } else {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "title buffer %llux%u format=%d does not match the swapchain; not copied, the window shows the previous contents",
                          static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<int>(desc.Format));
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "presentx_xbox", detail);
        }
    }
    if (device) device->Release();
    g.list->Close();
    ID3D12CommandList* lists[] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    back->Release();
    hr = g.swapchain->Present(0, 0);
    g.fence_values[index] = g.next_value++;
    g.queue->Signal(g.fence, g.fence_values[index]);
    const UINT64 n = ++g.presents;
    g_fps_presents.fetch_add(1, std::memory_order_relaxed);
    if (dump_folder() && n >= dump_from() && n % dump_every() == 0) {
        if (composed) {
            dump_frame(g.queue, c.target, c.target->GetDesc(), n);   // the composed frame
        } else if (copyable) {
            dump_frame(g.queue, source, desc, n);
        }
    }
    if ((n & (n - 1)) == 0) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "frames presented=%llu last hr=0x%08lx", static_cast<unsigned long long>(n),
                      static_cast<unsigned long>(hr));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "presentx_frames", detail);
    }
    return S_OK;
}
