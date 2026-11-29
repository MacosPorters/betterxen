/*
 * Console-only DXGI formats and console-only view combinations: the Xbox-layout device entry
 * points that carry a format to the host and are otherwise plain forwarders. See
 * console_formats.h for the formats and the reason.
 *
 * Covered here: the three GetResourceAllocationInfo forms, CreatePlacedResource,
 * CreateReservedResource and the four view-creation methods. Committed resources and the placed
 * (X) resources and views translate in committed.cpp and placed_x.cpp. Pipeline-state formats are
 * not translated yet: no console pipeline is created on the host so far.
 */
#include "console_formats.h"

#include "xbox_facade.h"
#include "console_translate.h"

#include <atomic>
#include <cstdio>
#include <vector>

void bx_note_console_format(DXGI_FORMAT format, const char* where) {
    static std::atomic<uint32_t> noted{0};   // one bit per console-only format
    const int f = static_cast<int>(format);
    const uint32_t bit = 1u << (f >= 189 ? f - 189 + 8 : f - 116);
    if (noted.fetch_or(bit) & bit) return;
    char detail[200];
    std::snprintf(detail, sizeof(detail),
                  "console-only format %d is translated for the host (view and clear format %d, resource format %d; first seen in %s)",
                  f, static_cast<int>(bx_host_format(format)), static_cast<int>(bx_host_resource_format(format)), where);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_format", detail);
}

/* The console allows D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL together with ALLOW_UNORDERED_ACCESS,
 * and a title writes the depth plane from a compute shader through an R32_FLOAT unordered-access
 * view. PC Direct3D 12 forbids the combination. D3DMetal accepts the resource, answers the view
 * with a Metal texture view that Metal refuses ("texture view pixelFormat
 * (MTLPixelFormatDepth32Float) not castable"), and Metal aborts the process.
 *
 * Until that write path is emulated, such a descriptor gets a null view of the same description
 * (Direct3D 12 defines it: reads return zero, writes are discarded) and the call is logged as
 * unimplemented, so the gap is visible in every run report instead of ending the process. */
void bx_xbox_create_host_uav(ID3D12Device* device, ID3D12Resource* host, ID3D12Resource* counter,
                             const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE host_dest,
                             const char* method) {
    BxHostFormat<D3D12_UNORDERED_ACCESS_VIEW_DESC> translated;
    desc = translated.of(desc, method);
    if (host && (host->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        BX_STUB_LOG("d3d12_xs.dll", "CreateUnorderedAccessView(depth-stencil resource)");
        // A null view needs a description; without one the descriptor is left as it was.
        if (desc) device->CreateUnorderedAccessView(nullptr, nullptr, desc, host_dest);
        return;
    }
    device->CreateUnorderedAccessView(host, counter, desc, host_dest);
}

namespace {

/* An array of resource descriptions as the host must see it. */
template <typename Desc>
class HostDescs {
public:
    HostDescs(const Desc* in, UINT count, const char* where) : descs_(in) {
        if (!in) return;
        for (UINT i = 0; i < count; ++i) {
            if (!bx_is_console_only_format(in[i].Format)) continue;
            if (copy_.empty()) copy_.assign(in, in + count);
            bx_note_console_format(in[i].Format, where);
            copy_[i].Format = bx_host_resource_format(in[i].Format);
        }
        if (!copy_.empty()) descs_ = copy_.data();
    }
    const Desc* get() const { return descs_; }

private:
    const Desc* descs_;
    std::vector<Desc> copy_;
};

} // namespace

extern "C" {

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info(void* self, UINT mask, UINT count,
                                                                                             const D3D12_RESOURCE_DESC* descs) {
    BX_D3D_TRACE("XboxDevice", "GetResourceAllocationInfo");
    const HostDescs<D3D12_RESOURCE_DESC> host(descs, count, "GetResourceAllocationInfo");
    D3D12_RESOURCE_ALLOCATION_INFO result{};
    bx_xbox_host<ID3D12Device>(self)->GetResourceAllocationInfo(&result, mask, count, host.get());
    return result;
}

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info1(
    void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each) {
    BX_D3D_TRACE("XboxDevice", "GetResourceAllocationInfo1");
    const HostDescs<D3D12_RESOURCE_DESC> host(descs, count, "GetResourceAllocationInfo1");
    D3D12_RESOURCE_ALLOCATION_INFO result{};
    bx_xbox_host<ID3D12Device4>(self)->GetResourceAllocationInfo1(&result, mask, count, host.get(), each);
    return result;
}

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info2(
    void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC1* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each) {
    BX_D3D_TRACE("XboxDevice", "GetResourceAllocationInfo2");
    const HostDescs<D3D12_RESOURCE_DESC1> host(descs, count, "GetResourceAllocationInfo2");
    D3D12_RESOURCE_ALLOCATION_INFO result{};
    bx_xbox_host<ID3D12Device8>(self)->GetResourceAllocationInfo2(&result, mask, count, host.get(), each);
    return result;
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource(void* self, ID3D12Heap* heap, UINT64 offset,
                                                                const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES state,
                                                                const D3D12_CLEAR_VALUE* clear, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedResource");
    BxHostFormat<D3D12_RESOURCE_DESC> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    HRESULT hr = bx_xbox_host<ID3D12Device>(self)->CreatePlacedResource(
        bx_xbox_unwrap_as<ID3D12Heap>(heap), offset, host_desc.of_resource(desc, "CreatePlacedResource"), state,
        host_clear.of(clear, "CreatePlacedResource"), riid, ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreatePlacedResource", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                  D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                  REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateReservedResource");
    BxHostFormat<D3D12_RESOURCE_DESC> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    HRESULT hr = bx_xbox_host<ID3D12Device>(self)->CreateReservedResource(
        host_desc.of_resource(desc, "CreateReservedResource"), state, host_clear.of(clear, "CreateReservedResource"), riid, ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateReservedResource", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

void STDMETHODCALLTYPE bx_xbox_device_create_shader_resource_view(void* self, ID3D12Resource* resource,
                                                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateShaderResourceView");
    BxHostFormat<D3D12_SHADER_RESOURCE_VIEW_DESC> host;
    bx_xbox_host<ID3D12Device>(self)->CreateShaderResourceView(bx_xbox_unwrap_as<ID3D12Resource>(resource),
                                                               host.of(desc, "CreateShaderResourceView"),
                                                               bx_xbox_host_cpu_handle(dest));
    bx_console_note_srv(dest.ptr, bx_xbox_unwrap_as<ID3D12Resource>(resource), desc);
    bx_console_mark_srv(dest.ptr, bx_xbox_unwrap_as<ID3D12Resource>(resource), desc);
}

void STDMETHODCALLTYPE bx_xbox_device_create_unordered_access_view(void* self, ID3D12Resource* resource, ID3D12Resource* counter,
                                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                                   D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateUnorderedAccessView");
    bx_xbox_create_host_uav(bx_xbox_host<ID3D12Device>(self), bx_xbox_unwrap_as<ID3D12Resource>(resource),
                            bx_xbox_unwrap_as<ID3D12Resource>(counter), desc, bx_xbox_host_cpu_handle(dest),
                            "CreateUnorderedAccessView");
}

void STDMETHODCALLTYPE bx_xbox_device_create_render_target_view(void* self, ID3D12Resource* resource,
                                                                const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateRenderTargetView");
    BxHostFormat<D3D12_RENDER_TARGET_VIEW_DESC> host;
    bx_xbox_host<ID3D12Device>(self)->CreateRenderTargetView(bx_xbox_unwrap_as<ID3D12Resource>(resource),
                                                             host.of(desc, "CreateRenderTargetView"),
                                                             bx_xbox_host_cpu_handle(dest));
    if (bx_console_translation_enabled()) {
        DXGI_FORMAT f = desc ? bx_host_format(desc->Format) : DXGI_FORMAT_UNKNOWN;
        if (f == DXGI_FORMAT_UNKNOWN && resource) f = bx_xbox_unwrap_as<ID3D12Resource>(resource)->GetDesc().Format;
        bx_console_rtv_created(bx_xbox_host_cpu_handle(dest).ptr, f, bx_xbox_unwrap_as<ID3D12Resource>(resource));
    }
}

void STDMETHODCALLTYPE bx_xbox_device_create_depth_stencil_view(void* self, ID3D12Resource* resource,
                                                                const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateDepthStencilView");
    BxHostFormat<D3D12_DEPTH_STENCIL_VIEW_DESC> host;
    bx_xbox_host<ID3D12Device>(self)->CreateDepthStencilView(bx_xbox_unwrap_as<ID3D12Resource>(resource),
                                                             host.of(desc, "CreateDepthStencilView"),
                                                             bx_xbox_host_cpu_handle(dest));
    if (bx_console_translation_enabled()) {
        DXGI_FORMAT f = desc ? bx_host_format(desc->Format) : DXGI_FORMAT_UNKNOWN;
        if (f == DXGI_FORMAT_UNKNOWN && resource) f = bx_xbox_unwrap_as<ID3D12Resource>(resource)->GetDesc().Format;
        bx_console_dsv_created(bx_xbox_host_cpu_handle(dest).ptr, f);
    }
}

} // extern "C"
