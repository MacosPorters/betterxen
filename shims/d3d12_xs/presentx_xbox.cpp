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
 * is the title's own, through the frame events (frame_pacing.cpp). Plane 1, source and
 * destination rectangles, colour spaces and scaling are not applied (logged once).
 */
#include "xbox_facade.h"
#include "console_translate.h"

#include <dxgi1_4.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <cstdlib>
#include <cwchar>
#include <cstring>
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


// Diagnostics (off unless BX_PRESENT_DUMP=<folder>): every BX_PRESENT_DUMP_EVERY-th present (default
// 64, at most 32 files) the presented buffer is copied to a readback buffer and written as a BMP,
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

void dump_frame(ID3D12CommandQueue* queue, ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc, UINT64 frame,
                const wchar_t* tag = L"frame") {
    static int written = 0;
    if (written >= 160 || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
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
            std::swprintf(path, MAX_PATH, L"%ls\\%ls_%06llu.bmp", dump_folder(), tag, static_cast<unsigned long long>(frame));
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
    (void)parameters;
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
    const D3D12_RESOURCE_DESC desc = source->GetDesc();
    {   // diagnostic: which buffer is presented
        static ID3D12Resource* last = nullptr;
        static std::atomic<int> shown{0};
        if (source != last && shown.fetch_add(1) < 12) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "presented buffer %p %llux%u format=%d planes=%u resources=%u", static_cast<void*>(source),
                          static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<int>(desc.Format), plane_count,
                          planes[0].ResourceCount);
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_target", detail);
        }
        last = source;
    }
    if (!g.swapchain && !create_locked(queue, desc)) {
        g.failed = true;
        return S_OK;   // the title keeps running; frames are not shown (logged)
    }
    static std::atomic<bool> logged_extra{false};
    if ((plane_count > 1 || planes[0].pSrcViewRects || planes[0].pDestPlacementBase) && !logged_extra.exchange(true)) {
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "presentx_xbox",
                    "plane 1, view rectangles, placement and scaling are not applied; plane 0 is copied as is");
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
    if (copyable) {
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
    g.list->Close();
    ID3D12CommandList* lists[] = {g.list};
    g.queue->ExecuteCommandLists(1, lists);
    back->Release();
    hr = g.swapchain->Present(0, 0);
    g.fence_values[index] = g.next_value++;
    g.queue->Signal(g.fence, g.fence_values[index]);
    const UINT64 n = ++g.presents;
    if (dump_folder() && copyable && n % dump_every() == 0) dump_frame(g.queue, source, desc, n);
    if (dump_folder() && n % dump_every() == 0) {   // diagnostic: the targets translated draws went into
        ID3D12Resource* targets[8];
        const int count = bx_console_debug_targets(targets, 8);
        for (int k = 0; k < count; ++k) {
            if (targets[k] == source) continue;
            wchar_t tag[32];
            std::swprintf(tag, 32, L"target%d", k);
            dump_frame(g.queue, targets[k], targets[k]->GetDesc(), n, tag);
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
