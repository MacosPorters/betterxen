/*
 * Committed resources with title-visible memory (ADR 0009).
 *
 * On the console the D3D12 runtime allocates a committed resource's memory through XMemAlloc
 * with AllocatorId eXALLOCAllocatorId_D3D (128) and ObjectType Resource (4) (authorized GDK
 * documentation, "Direct3D 12 XMemAlloc object types"). Titles hook XMemAlloc to place that
 * memory themselves, and some check afterwards how much of their own pool those requests used.
 *
 * Here the host committed resource holds the contents. The resource also gets the same
 * XMemAlloc request, and its GPU virtual address is the address that request returned, so title
 * hooks and title address checks see what they would see on the console. The page size the
 * console runtime requests is not documented: this layer asks for 2 MB pages for allocations of
 * at least 2 MB and 64 KB pages otherwise (measured against one title; logged per resource).
 *
 * The size of that request is the console's, not the host's, where the console layout is known:
 * a 2D render-target or unordered-access texture with one mip and one sample is laid out by the
 * console in 64 KB tiles (swizzle mode 64KB_R_X for every size; authorized GDK XG library). A
 * title that sizes its pool for those requests and checks what is left over sees the amount it
 * expects. The compression metadata XG adds after the tiles of a render target (8 KB to 96 KB in
 * the cases measured) is not included; every other resource keeps the host's size.
 *
 * The host gets the PC part of the description, heap flags and initial state: console formats,
 * layouts and Xbox-only bits are translated or removed and logged (console_formats.h, #770), and
 * a refused host call is logged.
 */
#include "xbox_facade.h"

#include "console_formats.h"

#include <atomic>
#include <cstdio>
#include <cstring>

extern "C" __declspec(dllimport) PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes);

namespace {

constexpr ULONGLONG kObjectTypeResource = 4;
constexpr ULONGLONG kAllocatorIdD3D = 128ull << 16;   // XALLOC_ATTRIBUTES.AllocatorId, bits 16-23
constexpr ULONGLONG kPageSize64K = 1ull << 14;        // XALLOC_ATTRIBUTES.PageSize, bits 14-15
constexpr ULONGLONG kPageSize2M = 2ull << 14;
constexpr UINT64 k2M = 2ull << 20;

constexpr UINT64 k64K = 64ull << 10;

// Bytes per element of an uncompressed colour format, 0 for anything else (depth, block
// compressed, video, 96-bit). Formats 116, 117, 189 and 190 are console-only (GDK DXGI_FORMAT).
UINT colour_element_bytes(DXGI_FORMAT f) {
    const UINT v = static_cast<UINT>(f);
    if (v >= DXGI_FORMAT_R32G32B32A32_TYPELESS && v <= DXGI_FORMAT_R32G32B32A32_SINT) return 16;
    if (v >= DXGI_FORMAT_R16G16B16A16_TYPELESS && v <= DXGI_FORMAT_R32G32_SINT) return 8;
    if (v >= DXGI_FORMAT_R10G10B10A2_TYPELESS && v <= DXGI_FORMAT_R32_SINT) return v == DXGI_FORMAT_D32_FLOAT ? 0 : 4;
    if (v >= DXGI_FORMAT_R8G8_TYPELESS && v <= DXGI_FORMAT_R16_SINT) return v == DXGI_FORMAT_D16_UNORM ? 0 : 2;
    if (v >= DXGI_FORMAT_R8_TYPELESS && v <= DXGI_FORMAT_A8_UNORM) return 1;
    if (v >= DXGI_FORMAT_B8G8R8A8_UNORM && v <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return 4;
    if (v == DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM || v == DXGI_FORMAT_R9G9B9E5_SHAREDEXP) return 4;
    if (v >= DXGI_FORMAT_B5G6R5_UNORM && v <= DXGI_FORMAT_B5G5R5A1_UNORM) return 2;
    if (v == DXGI_FORMAT_B4G4R4A4_UNORM) return 2;
    if (v == 116 || v == 117 || v == 189) return 4;   // R10G10B10_7E3_A2_FLOAT, _6E4_A2_FLOAT, _SNORM_A2_UNORM
    if (v == 190) return 1;                            // R4G4_UNORM
    return 0;
}

// The console's size for `desc` (the host's geometry, the title's format) where its layout is
// known, else 0. The tile of a 64 KB swizzle holds 64 KB of elements: 256x256 at 1 byte,
// 256x128 at 2, 128x128 at 4, 128x64 at 8 and 64x64 at 16 (authorized GDK XG library: these
// tile counts match its sizes exactly, before the metadata of a render target).
UINT64 console_tiled_size(const D3D12_RESOURCE_DESC& desc, DXGI_FORMAT title_format) {
    constexpr UINT kTargets = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN ||
        desc.MipLevels != 1 || desc.SampleDesc.Count != 1 || !(desc.Flags & kTargets) ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        return 0;
    }
    UINT tile_w = 0, tile_h = 0;
    switch (colour_element_bytes(title_format)) {
        case 1: tile_w = 256; tile_h = 256; break;
        case 2: tile_w = 256; tile_h = 128; break;
        case 4: tile_w = 128; tile_h = 128; break;
        case 8: tile_w = 128; tile_h = 64; break;
        case 16: tile_w = 64; tile_h = 64; break;
        default: return 0;
    }
    const UINT64 across = (desc.Width + tile_w - 1) / tile_w;
    const UINT64 down = (static_cast<UINT64>(desc.Height) + tile_h - 1) / tile_h;
    return across * down * desc.DepthOrArraySize * k64K;
}

HRESULT finish(ID3D12Device* device, HRESULT hr, REFIID riid, void** ppv, const char* method,
               DXGI_FORMAT title_format) {
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", method, hr);
    if (FAILED(hr) || !ppv || !*ppv) return hr;
    // *ppv is the host resource as `riid`; every ID3D12Resource* interface pointer is the object.
    auto* resource = static_cast<ID3D12Resource*>(*ppv);
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    const D3D12_RESOURCE_ALLOCATION_INFO info = device->GetResourceAllocationInfo(0, 1, &desc);
    const UINT64 host_size = info.SizeInBytes ? info.SizeInBytes : desc.Width;
    const UINT64 console_size = console_tiled_size(desc, title_format);
    const UINT64 size = console_size ? console_size : host_size;
    const ULONGLONG attributes = kObjectTypeResource | kAllocatorIdD3D | (size >= k2M ? kPageSize2M : kPageSize64K);
    void* title = XMemAlloc(static_cast<SIZE_T>(size), attributes);
    // Logged at the 1st, 2nd, 4th, ... resource up to 65,536, then every 65,536th; a failure always.
    static std::atomic<uint64_t> made{0};
    const uint64_t n = title ? ++made : made.load();
    if (!title || (n <= 65536 ? (n & (n - 1)) == 0 : (n % 65536) == 0)) {
        char detail[256];
        std::snprintf(detail, sizeof(detail), "%s dim=%d size=%llu (%s, host %llu) page=%s title_va=%p made=%llu", method,
                      static_cast<int>(desc.Dimension), static_cast<unsigned long long>(size),
                      console_size ? "console 64 KB tiles" : "host", static_cast<unsigned long long>(host_size),
                      size >= k2M ? "2MB" : "64KB", title, static_cast<unsigned long long>(n));
        bx_log_emit(title ? BX_LOG_INFO : BX_LOG_WARN, "d3d12_xs", "committed_title_memory", detail);
    }
    // A buffer whose memory the host can wrap is that memory (#782): the host buffer made above is
    // dropped, and nothing is copied for it later.
    void* shared = nullptr;
    if (title && bx_xbox_title_memory_share(desc, reinterpret_cast<uint64_t>(title), attributes, riid, &shared)) {
        resource->Release();
        *ppv = shared;
        return bx_xbox_wrap_result(hr, riid, ppv);
    }
    if (!title || !bx_xbox_title_memory_attach(resource, reinterpret_cast<uint64_t>(title), size, attributes)) {
        resource->Release();
        *ppv = nullptr;
        return E_OUTOFMEMORY;
    }
    return bx_xbox_wrap_result(hr, riid, ppv);
}

} // namespace

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                   D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                   REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommittedResource");
    BxHostFormat<D3D12_RESOURCE_DESC> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    const DXGI_FORMAT title_format = desc ? desc->Format : DXGI_FORMAT_UNKNOWN;
    desc = host_desc.of_resource(desc, "CreateCommittedResource");
    clear = host_clear.of(clear, "CreateCommittedResource");
    flags = bx_host_heap_flags(flags, "CreateCommittedResource");
    state = bx_host_state(state, "CreateCommittedResource");
    auto* device = bx_xbox_host<ID3D12Device>(self);
    return finish(device, device->CreateCommittedResource(heap, flags, desc, state, clear, riid, ppv), riid, ppv,
                  "CreateCommittedResource", title_format);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource1(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC* desc,
                                                                    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                    ID3D12ProtectedResourceSession* session, REFIID riid,
                                                                    void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommittedResource1");
    BxHostFormat<D3D12_RESOURCE_DESC> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    const DXGI_FORMAT title_format = desc ? desc->Format : DXGI_FORMAT_UNKNOWN;
    desc = host_desc.of_resource(desc, "CreateCommittedResource1");
    clear = host_clear.of(clear, "CreateCommittedResource1");
    flags = bx_host_heap_flags(flags, "CreateCommittedResource1");
    state = bx_host_state(state, "CreateCommittedResource1");
    auto* device = bx_xbox_host<ID3D12Device4>(self);
    return finish(device, device->CreateCommittedResource1(heap, flags, desc, state, clear, bx_xbox_unwrap_as(session), riid, ppv),
                  riid, ppv, "CreateCommittedResource1", title_format);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource2(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc,
                                                                    D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                    ID3D12ProtectedResourceSession* session, REFIID riid,
                                                                    void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommittedResource2");
    BxHostFormat<D3D12_RESOURCE_DESC1> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    const DXGI_FORMAT title_format = desc ? desc->Format : DXGI_FORMAT_UNKNOWN;
    desc = host_desc.of_resource(desc, "CreateCommittedResource2");
    clear = host_clear.of(clear, "CreateCommittedResource2");
    flags = bx_host_heap_flags(flags, "CreateCommittedResource2");
    state = bx_host_state(state, "CreateCommittedResource2");
    auto* device = bx_xbox_host<ID3D12Device8>(self);
    return finish(device, device->CreateCommittedResource2(heap, flags, desc, state, clear, bx_xbox_unwrap_as(session), riid, ppv),
                  riid, ppv, "CreateCommittedResource2", title_format);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource3(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                    D3D12_HEAP_FLAGS flags, const D3D12_RESOURCE_DESC1* desc,
                                                                    D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear,
                                                                    ID3D12ProtectedResourceSession* session, UINT32 formats,
                                                                    DXGI_FORMAT* castable, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommittedResource3");
    BxHostFormat<D3D12_RESOURCE_DESC1> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    const DXGI_FORMAT title_format = desc ? desc->Format : DXGI_FORMAT_UNKNOWN;
    desc = host_desc.of_resource(desc, "CreateCommittedResource3");
    clear = host_clear.of(clear, "CreateCommittedResource3");
    flags = bx_host_heap_flags(flags, "CreateCommittedResource3");
    BxHostFormats host_castable;
    castable = host_castable.of(formats, castable, "CreateCommittedResource3");
    auto* device = bx_xbox_host<ID3D12Device10>(self);
    return finish(device,
                  device->CreateCommittedResource3(heap, flags, desc, layout, clear, bx_xbox_unwrap_as(session), formats,
                                                   castable, riid, ppv),
                  riid, ppv, "CreateCommittedResource3", title_format);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_committed_resource_x(void* self, const D3D12_HEAP_PROPERTIES* heap,
                                                                     D3D12_HEAP_FLAGS flags, const void* xbox_desc,
                                                                     D3D12_RESOURCE_STATES state,
                                                                     const D3D12_CLEAR_VALUE* clear, REFIID riid,
                                                                     void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommittedResourceX");
    if (!xbox_desc) return E_INVALIDARG;
    // D3D12XBOX_RESOURCE_DESC begins with the PC description; DccOptions follows it. DccOptions is
    // a struct of two 32-bit enums, CompressionLevel and ColorTransform; every value of either
    // selects some form of colour compression (CompressionLevel 0 is 64B, not "none").
    D3D12_RESOURCE_DESC desc{};
    std::memcpy(&desc, xbox_desc, sizeof(desc));
    UINT32 dcc[2] = {};
    std::memcpy(dcc, static_cast<const char*>(xbox_desc) + sizeof(desc), sizeof(dcc));
    static std::atomic<UINT> logged{0};
    if (logged.fetch_add(1) < 8) {
        char detail[128];
        std::snprintf(detail, sizeof(detail),
                      "DccOptions CompressionLevel=%u ColorTransform=%u ignored (no colour compression on the host)",
                      dcc[0], dcc[1]);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "CreateCommittedResourceX", detail);
    }
    return bx_xbox_device_create_committed_resource(self, heap, flags, &desc, state, clear, riid, ppv);
}

} // extern "C"
