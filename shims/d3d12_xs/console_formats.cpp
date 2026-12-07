/*
 * Console-only DXGI formats and console-only view combinations: the Xbox-layout device entry
 * points that carry a format to the host and are otherwise plain forwarders. See
 * console_formats.h for the formats and the reason.
 *
 * Covered here: the three GetResourceAllocationInfo forms, the two GetCopyableFootprints forms,
 * CreatePlacedResource / 1 / 2, CreateReservedResource / 1 / 2, CreateHeap / 1, CreateCommandQueue
 * / 1 and the four view-creation methods. Resource descriptions also lose their console layouts
 * and Xbox-only flag bits, heap descriptions their Xbox-only heap flag, queue descriptions their
 * console priority, and initial states their Xbox-only bits (#770). Committed resources and the
 * placed (X) resources and views translate in committed.cpp and placed_x.cpp, barriers and copies
 * in xbox_facade.cpp, pipeline formats in pipelines.cpp and console_pipelines.cpp.
 */
#include "console_formats.h"

#include "xbox_facade.h"
#include "console_pipelines.h"
#include "gdk_xg.h"

#include <atomic>
#include <cstdio>
#include <vector>

namespace {
/* The format a view has: its own, or the resource's when the view names none. */
DXGI_FORMAT view_format(ID3D12Resource* host_resource, DXGI_FORMAT format) {
    if (format != DXGI_FORMAT_UNKNOWN || !host_resource) return format;
    return host_resource->GetDesc().Format;
}
/* A reserved resource description as the host must see it. A reserved texture on PC must use a
 * 64 KB swizzle, so the console layout it had becomes that, not UNKNOWN. */
class ReservedDesc {
public:
    const D3D12_RESOURCE_DESC* of(const D3D12_RESOURCE_DESC* desc, const char* where) {
        const D3D12_RESOURCE_DESC* host = translated_.of_resource(desc, where);
        if (host && desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER && static_cast<UINT>(desc->Layout) >= kBxXboxLayoutFirst) {
            tiled_ = *host;
            tiled_.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
            host = &tiled_;
        }
        return host;
    }

private:
    BxHostFormat<D3D12_RESOURCE_DESC> translated_;
    D3D12_RESOURCE_DESC tiled_{};
};

/* A heap description without the Xbox-only heap flag. */
const D3D12_HEAP_DESC* host_heap_desc(const D3D12_HEAP_DESC* desc, D3D12_HEAP_DESC& copy, const char* where) {
    if (!desc || bx_host_heap_flags(desc->Flags) == desc->Flags) return desc;
    copy = *desc;
    copy.Flags = bx_host_heap_flags(desc->Flags, where);
    return &copy;
}

/* A command queue description without the console priority bits. */
const D3D12_COMMAND_QUEUE_DESC* host_queue_desc(const D3D12_COMMAND_QUEUE_DESC* desc, D3D12_COMMAND_QUEUE_DESC& copy,
                                                const char* where) {
    if (!desc || bx_host_queue_flags(desc->Flags) == desc->Flags) return desc;
    copy = *desc;
    copy.Flags = bx_host_queue_flags(desc->Flags, where);
    return &copy;
}
} // namespace

namespace {
/* True the first time `value` of `field` is translated at the entry point `where` (a string
 * literal, so its address names the site). A fixed lock-free table, because barriers translate on
 * every call: a crowded table, or a hash collision, only leaves a later first translation unlogged. */
bool first_at_site(const char* where, uint32_t field, uint32_t value) {
    constexpr size_t kSlots = 1024;
    static std::atomic<uint64_t> seen[kSlots];
    uint64_t key = reinterpret_cast<uintptr_t>(where) * 0x9E3779B97F4A7C15ull ^ (static_cast<uint64_t>(field) << 32 | value);
    key ^= key >> 29;
    if (key == 0) key = 1;
    for (size_t i = 0, at = key % kSlots; i < 32; ++i, at = (at + 1) % kSlots) {   // bounded probe
        uint64_t current = seen[at].load(std::memory_order_relaxed);
        if (current == key) return false;
        if (current == 0) {
            if (seen[at].compare_exchange_strong(current, key)) return true;
            if (current == key) return false;
        }
    }
    return false;
}
} // namespace

void bx_note_console_format(DXGI_FORMAT format, const char* where) {
    const int f = static_cast<int>(format);
    if (!first_at_site(where, 0xFF, static_cast<uint32_t>(f))) return;
    char detail[200];
    std::snprintf(detail, sizeof(detail),
                  "console-only format %d is translated for the host (view and clear format %d, resource format %d; first seen in %s)",
                  f, static_cast<int>(bx_host_format(format)), static_cast<int>(bx_host_resource_format(format)), where);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_format", detail);
}

void bx_note_xbox_bits(BxXboxField field, UINT before, UINT after, const char* where) {
    if (before == after) return;
    static const char* const kNames[] = {"layout", "resource flag", "heap flag", "resource state", "command queue flag",
                                         "resource barrier flag"};
    const int i = static_cast<int>(field);
    // Logged once per entry point for each console layout (swizzle mode) and each removed bit.
    if (field == BxXboxField::Layout) {
        if (!first_at_site(where, i, before & 0x1F)) return;
    } else {
        bool first = false;
        for (uint32_t removed = before & ~after; removed; removed &= removed - 1) {
            first |= first_at_site(where, i, removed & (0u - removed));
        }
        if (!first) return;
    }
    char detail[224];
    std::snprintf(detail, sizeof(detail),
                  "Xbox-only %s value 0x%x is not passed to the host: 0x%x becomes 0x%x (first seen in %s)", kNames[i],
                  field == BxXboxField::Layout ? before : before & ~after, before, after, where);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "xbox_bits_for_host", detail);
}

/* The console allows D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL together with ALLOW_UNORDERED_ACCESS,
 * and a title writes the depth plane from a compute shader through an R32_FLOAT unordered-access
 * view. PC Direct3D 12 forbids the combination. A layer on Metal that accepts the resource answers the
 * view with a Metal texture view that Metal refuses ("texture view pixelFormat
 * (MTLPixelFormatDepth32Float) not castable"), and Metal aborts the process.
 *
 * Until that write path is emulated, such a descriptor gets a null view of the same description
 * (Direct3D 12 defines it: reads return zero, writes are discarded) and the call is logged as
 * unimplemented, so the gap is visible in every run report instead of ending the process. */
void bx_xbox_create_host_uav(ID3D12Device* device, ID3D12Resource* host, ID3D12Resource* counter,
                             const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE host_dest,
                             const char* method, uint64_t mark_handle) {
    BxHostFormat<D3D12_UNORDERED_ACCESS_VIEW_DESC> translated;
    desc = translated.of(desc, method);
    // A buffer that is the title's own memory starts some bytes into its host buffer
    // (xbox_facade.h, bx_xbox_buffer_for_view); so does a counter kept in one.
    D3D12_UNORDERED_ACCESS_VIEW_DESC biased{};
    if (desc && host && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        const bool raw = (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
        bool block = false;
        const UINT element = raw ? 4
                             : desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride
                                                                : bx_texture_element_bytes(desc->Format, &block);
        biased = *desc;
        host = bx_xbox_buffer_for_view(device, host, block ? 0 : element, &biased.Buffer.FirstElement, true);
        // The counter is resolved where its pages are now (#866). If it cannot be, the view keeps
        // the counter's old pages (logged): a view without its counter would be a different view.
        UINT64 counter_offset = biased.Buffer.CounterOffsetInBytes;
        if (bx_xbox_resolve_buffer(counter, counter_offset, sizeof(UINT))) {
            biased.Buffer.CounterOffsetInBytes = counter_offset;
        } else {
            bx_xbox_log_unresolved_buffer("CreateUnorderedAccessView kept its counter on the old pages");
            biased.Buffer.CounterOffsetInBytes += bx_xbox_buffer_bias(counter);
        }
        desc = &biased;
    }
    if (host && (host->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
        BX_STUB_LOG("d3d12_xs.dll", "CreateUnorderedAccessView(depth-stencil resource)");
        // A null view needs a description; without one the descriptor is left as it was.
        if (desc) device->CreateUnorderedAccessView(nullptr, nullptr, desc, host_dest);
        // The console marker is the same null view: resolving it at submission must not make the
        // view the host cannot have (Metal ends the process on it).
        if (mark_handle && desc) bx_console_mark_uav(mark_handle, nullptr, nullptr, desc);
        return;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC matched{};
    desc = bx_match_host_rt_view(host, desc, matched);
    device->CreateUnorderedAccessView(host, counter, desc, host_dest);
    // Translated shaders find the view through its marker (console_descriptors.cpp), with the host
    // resource and description the view was made with.
    if (mark_handle) bx_console_mark_uav(mark_handle, host, counter, desc);
}

namespace {

/* An array of resource descriptions as the host must see it. */
template <typename Desc>
class HostDescs {
public:
    HostDescs(const Desc* in, UINT count, const char* where) : descs_(in) {
        if (!in) return;
        for (UINT i = 0; i < count; ++i) {
            if (!bx_resource_desc_is_xbox(in[i])) continue;
            if (copy_.empty()) copy_.assign(in, in + count);
            bx_make_host_resource_desc(copy_[i], where);
        }
        if (!copy_.empty()) descs_ = copy_.data();
    }
    const Desc* get() const { return descs_; }

private:
    const Desc* descs_;
    std::vector<Desc> copy_;
};

D3D12_RESOURCE_DESC as_desc(const D3D12_RESOURCE_DESC& d) { return d; }
D3D12_RESOURCE_DESC as_desc(const D3D12_RESOURCE_DESC1& d) {
    D3D12_RESOURCE_DESC out{};
    out.Dimension = d.Dimension;
    out.Alignment = d.Alignment;
    out.Width = d.Width;
    out.Height = d.Height;
    out.DepthOrArraySize = d.DepthOrArraySize;
    out.MipLevels = d.MipLevels;
    out.Format = d.Format;
    out.SampleDesc = d.SampleDesc;
    out.Layout = d.Layout;
    out.Flags = d.Flags;
    return out;
}

/* Descriptions the GDK's XG answers: an explicit console layout, or a texture left at
   D3D12_TEXTURE_LAYOUT_UNKNOWN, which selects the console's default tiling. A title sizes its loads
   from these answers (#708: a 128x4 RGBA16 texture is 16 KB in 4 KB tiles; the host's 4 KB answer
   made it request a quarter of the compressed chunk). Buffers and the PC layouts (row major,
   64 KB swizzles) keep the host's answer. */
bool xg_sized(const D3D12_RESOURCE_DESC& desc) {
    return bx_is_console_texture_layout(desc) || bx_is_console_default_texture(desc);
}

/* Allocation info for descriptions that include a console texture (xg_sized). The console sizes
   come from the GDK's XG (gdk_xg.h); other descriptions keep the host's answer, one at a time. The
   total follows Direct3D 12: each resource at its alignment, in order; the total alignment is the
   largest. Returns false (the host answers everything) when no description is a console texture
   or XG is not loaded. */
template <typename Desc>
bool console_allocation(ID3D12Device* device, UINT mask, UINT count, const Desc* descs, D3D12_RESOURCE_ALLOCATION_INFO* total,
                        D3D12_RESOURCE_ALLOCATION_INFO1* each, const char* method) {
    if (!descs || !count || !bx_gdk_xg_available()) return false;
    bool any = false;
    for (UINT i = 0; i < count && !any; ++i) any = xg_sized(as_desc(descs[i]));
    if (!any) return false;
    uint64_t offset = 0, max_alignment = 0;
    for (UINT i = 0; i < count; ++i) {
        const D3D12_RESOURCE_DESC desc = as_desc(descs[i]);
        uint64_t size = 0, alignment = 0;
        if (!xg_sized(desc) || !bx_gdk_xg_layout_size(desc, &size, &alignment)) {
            D3D12_RESOURCE_DESC host = desc;
            bx_make_host_resource_desc(host, method);
            D3D12_RESOURCE_ALLOCATION_INFO one{};
            device->GetResourceAllocationInfo(&one, mask, 1, &host);
            size = one.SizeInBytes;
            alignment = one.Alignment;
        } else {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 24) {
                char detail[192];
                std::snprintf(detail, sizeof(detail), "%s %llux%ux%u mips=%u format=%d layout=0x%x: console size %llu, alignment %llu",
                              method, static_cast<unsigned long long>(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels,
                              static_cast<int>(desc.Format), static_cast<UINT>(desc.Layout), static_cast<unsigned long long>(size),
                              static_cast<unsigned long long>(alignment));
                bx_log_emit(BX_LOG_INFO, "d3d12_xs", "console_allocation", detail);
            }
        }
        if (size == UINT64_MAX || !alignment) return false;
        offset = (offset + alignment - 1) / alignment * alignment;
        if (each) each[i] = D3D12_RESOURCE_ALLOCATION_INFO1{offset, alignment, size};
        offset += size;
        if (alignment > max_alignment) max_alignment = alignment;
    }
    total->SizeInBytes = offset;
    total->Alignment = max_alignment;
    return true;
}

} // namespace

extern "C" {

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info(void* self, UINT mask, UINT count,
                                                                                             const D3D12_RESOURCE_DESC* descs) {
    BX_D3D_TRACE("XboxDevice", "GetResourceAllocationInfo");
    D3D12_RESOURCE_ALLOCATION_INFO result{};
    if (console_allocation(bx_xbox_host<ID3D12Device>(self), mask, count, descs, &result, nullptr, "GetResourceAllocationInfo")) {
        return result;
    }
    const HostDescs<D3D12_RESOURCE_DESC> host(descs, count, "GetResourceAllocationInfo");
    bx_xbox_host<ID3D12Device>(self)->GetResourceAllocationInfo(&result, mask, count, host.get());
    return result;
}

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info1(
    void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each) {
    BX_D3D_TRACE("XboxDevice", "GetResourceAllocationInfo1");
    D3D12_RESOURCE_ALLOCATION_INFO result{};
    if (console_allocation(bx_xbox_host<ID3D12Device>(self), mask, count, descs, &result, each, "GetResourceAllocationInfo1")) {
        return result;
    }
    const HostDescs<D3D12_RESOURCE_DESC> host(descs, count, "GetResourceAllocationInfo1");
    bx_xbox_host<ID3D12Device4>(self)->GetResourceAllocationInfo1(&result, mask, count, host.get(), each);
    return result;
}

D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE bx_xbox_device_get_resource_allocation_info2(
    void* self, UINT mask, UINT count, const D3D12_RESOURCE_DESC1* descs, D3D12_RESOURCE_ALLOCATION_INFO1* each) {
    BX_D3D_TRACE("XboxDevice", "GetResourceAllocationInfo2");
    D3D12_RESOURCE_ALLOCATION_INFO result{};
    if (console_allocation(bx_xbox_host<ID3D12Device>(self), mask, count, descs, &result, each, "GetResourceAllocationInfo2")) {
        return result;
    }
    const HostDescs<D3D12_RESOURCE_DESC1> host(descs, count, "GetResourceAllocationInfo2");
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
        bx_xbox_unwrap_as<ID3D12Heap>(heap), offset, host_desc.of_resource(desc, "CreatePlacedResource"),
        bx_host_state(state, "CreatePlacedResource"),
        host_clear.of(clear, "CreatePlacedResource"), riid, ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreatePlacedResource", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                  D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                  REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateReservedResource");
    ReservedDesc host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    HRESULT hr = bx_xbox_host<ID3D12Device>(self)->CreateReservedResource(
        host_desc.of(desc, "CreateReservedResource"), bx_host_state(state, "CreateReservedResource"),
        host_clear.of(clear, "CreateReservedResource"), riid, ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateReservedResource", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

void STDMETHODCALLTYPE bx_xbox_device_create_shader_resource_view(void* self, ID3D12Resource* resource,
                                                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateShaderResourceView");
    BxHostFormat<D3D12_SHADER_RESOURCE_VIEW_DESC> host;
    ID3D12Resource* host_resource = bx_xbox_unwrap_as<ID3D12Resource>(resource);
    const D3D12_SHADER_RESOURCE_VIEW_DESC* host_desc = host.of(desc, "CreateShaderResourceView");
    D3D12_SHADER_RESOURCE_VIEW_DESC biased{};
    if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {   // the survey call is a diagnostic
        const bool raw = (desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
        bool block = false;
        const UINT e = raw ? 4 : desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride : bx_texture_element_bytes(desc->Format, &block);
        bx_xbox_survey_resource_view(host_resource, block ? 0 : e, raw ? 0 : desc->Buffer.StructureByteStride ? 1 : (e && !block) ? 2 : 3);
        // A buffer that is the title's own memory starts some bytes into its host buffer.
        biased = *host_desc;
        host_resource = bx_xbox_buffer_for_view(bx_xbox_host<ID3D12Device>(self), host_resource, block ? 0 : e, &biased.Buffer.FirstElement);
        host_desc = &biased;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC matched{};
    host_desc = bx_match_host_rt_view(host_resource, host_desc, matched);
    bx_xbox_host<ID3D12Device>(self)->CreateShaderResourceView(host_resource, host_desc, bx_xbox_host_cpu_handle(dest));
    bx_console_mark_srv(dest.ptr, host_resource, host_desc);
}

void STDMETHODCALLTYPE bx_xbox_device_create_unordered_access_view(void* self, ID3D12Resource* resource, ID3D12Resource* counter,
                                                                   const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                                                   D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateUnorderedAccessView");
    if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {   // diagnostic (unified-memory survey)
        const bool raw = (desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
        bool block = false;
        const UINT e = raw ? 4 : desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride : bx_texture_element_bytes(desc->Format, &block);
        bx_xbox_survey_resource_view(bx_xbox_unwrap_as<ID3D12Resource>(resource), block ? 0 : e,
                                     raw ? 0 : desc->Buffer.StructureByteStride ? 1 : (e && !block) ? 2 : 3);
    }
    bx_xbox_create_host_uav(bx_xbox_host<ID3D12Device>(self), bx_xbox_unwrap_as<ID3D12Resource>(resource),
                            bx_xbox_unwrap_as<ID3D12Resource>(counter), desc, bx_xbox_host_cpu_handle(dest),
                            "CreateUnorderedAccessView", dest.ptr);
}

void STDMETHODCALLTYPE bx_xbox_device_create_render_target_view(void* self, ID3D12Resource* resource,
                                                                const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateRenderTargetView");
    BxHostFormat<D3D12_RENDER_TARGET_VIEW_DESC> host;
    ID3D12Resource* host_resource = bx_xbox_unwrap_as<ID3D12Resource>(resource);
    const D3D12_RENDER_TARGET_VIEW_DESC* host_desc = host.of(desc, "CreateRenderTargetView");
    D3D12_RENDER_TARGET_VIEW_DESC matched{};
    host_desc = bx_match_host_rt_view(host_resource, host_desc, matched);
    bx_xbox_host<ID3D12Device>(self)->CreateRenderTargetView(host_resource, host_desc, bx_xbox_host_cpu_handle(dest));
    bx_xbox_note_target_view(bx_xbox_host_cpu_handle(dest).ptr, host_resource);
    bx_console_rtv_created(bx_xbox_host_cpu_handle(dest).ptr, view_format(host_resource, host_desc ? host_desc->Format : DXGI_FORMAT_UNKNOWN));
}

void STDMETHODCALLTYPE bx_xbox_device_create_depth_stencil_view(void* self, ID3D12Resource* resource,
                                                                const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                                                D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateDepthStencilView");
    BxHostFormat<D3D12_DEPTH_STENCIL_VIEW_DESC> host;
    ID3D12Resource* host_resource = bx_xbox_unwrap_as<ID3D12Resource>(resource);
    const D3D12_DEPTH_STENCIL_VIEW_DESC* host_desc = host.of(desc, "CreateDepthStencilView");
    bx_xbox_host<ID3D12Device>(self)->CreateDepthStencilView(host_resource, host_desc, bx_xbox_host_cpu_handle(dest));
    bx_xbox_note_target_view(bx_xbox_host_cpu_handle(dest).ptr, host_resource);
    bx_console_dsv_created(bx_xbox_host_cpu_handle(dest).ptr, view_format(host_resource, host_desc ? host_desc->Format : DXGI_FORMAT_UNKNOWN));
}

/* The entry points below were plain generated forwarders before #770 was finished; each passes
 * the same host-safe description as its older sibling above. */

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_queue(void* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID riid,
                                                              void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommandQueue");
    D3D12_COMMAND_QUEUE_DESC copy{};
    const HRESULT hr = bx_xbox_host<ID3D12Device>(self)->CreateCommandQueue(host_queue_desc(desc, copy, "CreateCommandQueue"),
                                                                            bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateCommandQueue", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_queue1(void* self, const D3D12_COMMAND_QUEUE_DESC* desc, REFIID creator,
                                                               REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommandQueue1");
    D3D12_COMMAND_QUEUE_DESC copy{};
    const HRESULT hr = bx_xbox_host<ID3D12Device9>(self)->CreateCommandQueue1(
        host_queue_desc(desc, copy, "CreateCommandQueue1"), creator, bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateCommandQueue1", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_heap(void* self, const D3D12_HEAP_DESC* desc, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateHeap");
    D3D12_HEAP_DESC copy{};
    const HRESULT hr =
        bx_xbox_host<ID3D12Device>(self)->CreateHeap(host_heap_desc(desc, copy, "CreateHeap"), bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateHeap", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_heap1(void* self, const D3D12_HEAP_DESC* desc, ID3D12ProtectedResourceSession* session,
                                                      REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateHeap1");
    D3D12_HEAP_DESC copy{};
    const HRESULT hr = bx_xbox_host<ID3D12Device4>(self)->CreateHeap1(host_heap_desc(desc, copy, "CreateHeap1"),
                                                                      bx_xbox_unwrap_as(session), bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateHeap1", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

/* The footprints are the host format's and the host layout's (console_formats.h, known limits). */
void STDMETHODCALLTYPE bx_xbox_device_get_copyable_footprints(void* self, const D3D12_RESOURCE_DESC* desc, UINT first, UINT count,
                                                              UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                                              UINT* rows, UINT64* row_bytes, UINT64* total) {
    BX_D3D_TRACE("XboxDevice", "GetCopyableFootprints");
    BxHostFormat<D3D12_RESOURCE_DESC> host;
    bx_xbox_host<ID3D12Device>(self)->GetCopyableFootprints(host.of_resource(desc, "GetCopyableFootprints"), first, count, base,
                                                            layouts, rows, row_bytes, total);
}

void STDMETHODCALLTYPE bx_xbox_device_get_copyable_footprints1(void* self, const D3D12_RESOURCE_DESC1* desc, UINT first, UINT count,
                                                               UINT64 base, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* layouts,
                                                               UINT* rows, UINT64* row_bytes, UINT64* total) {
    BX_D3D_TRACE("XboxDevice", "GetCopyableFootprints1");
    BxHostFormat<D3D12_RESOURCE_DESC1> host;
    bx_xbox_host<ID3D12Device8>(self)->GetCopyableFootprints1(host.of_resource(desc, "GetCopyableFootprints1"), first, count, base,
                                                              layouts, rows, row_bytes, total);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource1(void* self, ID3D12Heap* heap, UINT64 offset,
                                                                 const D3D12_RESOURCE_DESC1* desc, D3D12_RESOURCE_STATES state,
                                                                 const D3D12_CLEAR_VALUE* clear, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedResource1");
    BxHostFormat<D3D12_RESOURCE_DESC1> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    const HRESULT hr = bx_xbox_host<ID3D12Device8>(self)->CreatePlacedResource1(
        bx_xbox_unwrap_as<ID3D12Heap>(heap), offset, host_desc.of_resource(desc, "CreatePlacedResource1"),
        bx_host_state(state, "CreatePlacedResource1"), host_clear.of(clear, "CreatePlacedResource1"), bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreatePlacedResource1", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource2(void* self, ID3D12Heap* heap, UINT64 offset,
                                                                 const D3D12_RESOURCE_DESC1* desc, D3D12_BARRIER_LAYOUT layout,
                                                                 const D3D12_CLEAR_VALUE* clear, UINT32 formats,
                                                                 DXGI_FORMAT* castable, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedResource2");
    BxHostFormat<D3D12_RESOURCE_DESC1> host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    BxHostFormats host_castable;
    const HRESULT hr = bx_xbox_host<ID3D12Device10>(self)->CreatePlacedResource2(
        bx_xbox_unwrap_as<ID3D12Heap>(heap), offset, host_desc.of_resource(desc, "CreatePlacedResource2"), layout,
        host_clear.of(clear, "CreatePlacedResource2"), formats, host_castable.of(formats, castable, "CreatePlacedResource2"),
        bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreatePlacedResource2", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource1(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                   D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear,
                                                                   ID3D12ProtectedResourceSession* session, REFIID riid,
                                                                   void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateReservedResource1");
    ReservedDesc host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    const HRESULT hr = bx_xbox_host<ID3D12Device4>(self)->CreateReservedResource1(
        host_desc.of(desc, "CreateReservedResource1"), bx_host_state(state, "CreateReservedResource1"),
        host_clear.of(clear, "CreateReservedResource1"), bx_xbox_unwrap_as(session), bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateReservedResource1", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_reserved_resource2(void* self, const D3D12_RESOURCE_DESC* desc,
                                                                   D3D12_BARRIER_LAYOUT layout, const D3D12_CLEAR_VALUE* clear,
                                                                   ID3D12ProtectedResourceSession* session, UINT32 formats,
                                                                   DXGI_FORMAT* castable, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateReservedResource2");
    ReservedDesc host_desc;
    BxHostFormat<D3D12_CLEAR_VALUE> host_clear;
    BxHostFormats host_castable;
    const HRESULT hr = bx_xbox_host<ID3D12Device10>(self)->CreateReservedResource2(
        host_desc.of(desc, "CreateReservedResource2"), layout, host_clear.of(clear, "CreateReservedResource2"),
        bx_xbox_unwrap_as(session), formats, host_castable.of(formats, castable, "CreateReservedResource2"),
        bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateReservedResource2", hr);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

} // extern "C"
