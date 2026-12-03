/*
 * Command-list operations that name a title buffer with an offset (#866).
 *
 * With unified title memory (unified_memory.h, ADR 0011) a placed buffer's host buffer is the
 * title's memory, starting some bytes before the title's buffer. When the title later maps other
 * pages under the buffer, that host buffer keeps the old pages (the buffer is stale). Each
 * operation here resolves its buffers when it is recorded (bx_xbox_resolve_buffer): to the host
 * buffer with the bias added, or, for a stale buffer, to a host buffer over the pages mapped there
 * now. An operand that cannot be resolved (out of the buffer's range, or memory the host cannot
 * wrap) skips the operation, logged as unified_operand_unavailable.
 *
 * Stated limit: an operation recorded before a remap and executed after it uses the pages that
 * were mapped when it was recorded. A recorded host command list cannot be changed afterwards.
 */
#include "xbox_facade.h"

#include "bx_log.h"

#include <atomic>
#include <cstdio>

namespace {

UINT64 query_bytes(D3D12_QUERY_TYPE type) {
    switch (type) {
    case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
        return sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
    case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
        return sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
    case static_cast<D3D12_QUERY_TYPE>(10):   // D3D12_QUERY_TYPE_PIPELINE_STATISTICS1: 14 UINT64s
        return 14 * sizeof(UINT64);
    default:   // occlusion, binary occlusion, timestamp: one UINT64
        return sizeof(UINT64);
    }
}

template <bool Wide>
void atomic_copy(void* self, ID3D12Resource* dst, UINT64 dst_offset, ID3D12Resource* src, UINT64 src_offset, UINT dependents,
                 ID3D12Resource* const* dependent_resources, const D3D12_SUBRESOURCE_RANGE_UINT64* dependent_ranges) {
    const UINT64 bytes = Wide ? sizeof(UINT64) : sizeof(UINT);
    BxXboxUnwrapArray<ID3D12Resource> unwrapped(dependent_resources, dependents);
    if (!unwrapped.ok()) return;
    ID3D12Resource* d = bx_xbox_unwrap_as<ID3D12Resource>(dst);
    ID3D12Resource* s = bx_xbox_unwrap_as<ID3D12Resource>(src);
    // Source and destination stay distinct host resources (each excludes the other).
    if (!bx_xbox_resolve_buffer(s, src_offset, bytes, d) || !bx_xbox_resolve_buffer(d, dst_offset, bytes, s)) {
        bx_xbox_log_unresolved_buffer(Wide ? "AtomicCopyBufferUINT64 skipped" : "AtomicCopyBufferUINT skipped");
        return;
    }
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList1>(self);
    if (Wide) {
        list->AtomicCopyBufferUINT64(d, dst_offset, s, src_offset, dependents, unwrapped.data(), dependent_ranges);
    } else {
        list->AtomicCopyBufferUINT(d, dst_offset, s, src_offset, dependents, unwrapped.data(), dependent_ranges);
    }
}

} // namespace

extern "C" {

void bx_xbox_log_unresolved_buffer(const char* what) {
    static std::atomic<uint64_t> n{0};
    const uint64_t k = ++n;
    if (k > 65536 ? (k % 65536) != 0 : (k & (k - 1)) != 0) return;
    char detail[240];
    std::snprintf(detail, sizeof(detail),
                  "%s: a title buffer range is out of bounds or the pages now mapped under it cannot be wrapped; "
                  "total=%llu",
                  what, static_cast<unsigned long long>(k));
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "unified_operand_unavailable", detail);
}

bool bx_xbox_resolve_footprint(D3D12_TEXTURE_COPY_LOCATION& location, ID3D12Resource* other) {
    if (location.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT || !location.pResource) return true;
    D3D12_RESOURCE_DESC desc{};
    if (!bx_xbox_unified_buffer(location.pResource, nullptr, &desc, nullptr)) {
        location.PlacedFootprint.Offset += bx_xbox_buffer_bias(location.pResource);
        return true;
    }
    // The bytes the footprint can touch: whole rows of every slice (a block row holds several
    // texel rows, so Height rows is an upper bound), and no more than the buffer holds from there.
    const D3D12_SUBRESOURCE_FOOTPRINT& f = location.PlacedFootprint.Footprint;
    UINT64 offset = location.PlacedFootprint.Offset;
    UINT64 bytes = static_cast<UINT64>(f.RowPitch) * (f.Height ? f.Height : 1) * (f.Depth ? f.Depth : 1);
    if (offset < desc.Width && bytes > desc.Width - offset) bytes = desc.Width - offset;
    ID3D12Resource* host = location.pResource;
    if (!bytes || !bx_xbox_resolve_buffer(host, offset, bytes, other)) {
        bx_xbox_log_unresolved_buffer("CopyTextureRegion skipped");
        return false;
    }
    location.pResource = host;
    location.PlacedFootprint.Offset = offset;
    return true;
}

void STDMETHODCALLTYPE bx_xbox_list_resolve_query_data(void* self, ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT start,
                                                       UINT count, ID3D12Resource* dst, UINT64 dst_offset) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "ResolveQueryData");
    ID3D12Resource* host = bx_xbox_unwrap_as<ID3D12Resource>(dst);
    if (count && !bx_xbox_resolve_buffer(host, dst_offset, query_bytes(type) * count)) {
        bx_xbox_log_unresolved_buffer("ResolveQueryData skipped");
        return;
    }
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->ResolveQueryData(bx_xbox_unwrap_as<ID3D12QueryHeap>(heap), type, start, count,
                                                                    host, dst_offset);
}

void STDMETHODCALLTYPE bx_xbox_list_set_predication(void* self, ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetPredication");
    ID3D12Resource* host = bx_xbox_unwrap_as<ID3D12Resource>(buffer);
    // The predicate is one UINT64. Without it predication stays as it was set before.
    if (!bx_xbox_resolve_buffer(host, offset, sizeof(UINT64))) {
        bx_xbox_log_unresolved_buffer("SetPredication skipped");
        return;
    }
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->SetPredication(host, offset, op);
}

void STDMETHODCALLTYPE bx_xbox_list_atomic_copy_buffer_uint(void* self, ID3D12Resource* dst, UINT64 dst_offset,
                                                            ID3D12Resource* src, UINT64 src_offset, UINT dependents,
                                                            ID3D12Resource* const* dependent_resources,
                                                            const D3D12_SUBRESOURCE_RANGE_UINT64* dependent_ranges) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "AtomicCopyBufferUINT");
    atomic_copy<false>(self, dst, dst_offset, src, src_offset, dependents, dependent_resources, dependent_ranges);
}

void STDMETHODCALLTYPE bx_xbox_list_atomic_copy_buffer_uint64(void* self, ID3D12Resource* dst, UINT64 dst_offset,
                                                              ID3D12Resource* src, UINT64 src_offset, UINT dependents,
                                                              ID3D12Resource* const* dependent_resources,
                                                              const D3D12_SUBRESOURCE_RANGE_UINT64* dependent_ranges) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "AtomicCopyBufferUINT64");
    atomic_copy<true>(self, dst, dst_offset, src, src_offset, dependents, dependent_resources, dependent_ranges);
}

} // extern "C"
