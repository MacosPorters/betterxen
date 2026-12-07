/* Console-only DXGI formats.
 *
 * The Xbox Series DXGI_FORMAT enumeration (GDK d3d12_xs.h) has values the PC enumeration does
 * not have: 116-120, 189 and 190. A PC Direct3D 12 implementation does not know them. A layer on
 * Metal turns one into an invalid Metal pixel format, and Metal then aborts the process ("Texture
 * Descriptor Validation: MTLTextureDescriptor has invalid pixelFormat"), so no error code ever
 * comes back. Every format that reaches the host therefore goes through bx_host_format first.
 *
 * The host format is the nearest one the host can create that holds at least the same precision:
 *
 *   116 R10G10B10_7E3_A2_FLOAT   -> R16G16B16A16_FLOAT
 *   117 R10G10B10_6E4_A2_FLOAT   -> R16G16B16A16_FLOAT
 *   118 D16_UNORM_S8_UINT        -> D32_FLOAT_S8X24_UINT      (depth + stencil; views, clear values)
 *                                -> R32G8X24_TYPELESS         (the texture itself, see below)
 *   119 R16_UNORM_X8_TYPELESS    -> R32_FLOAT_X8X24_TYPELESS  (its depth plane, read)
 *   120 X16_TYPELESS_G8_UINT     -> X32_TYPELESS_G8X24_UINT   (its stencil plane, read)
 *   189 R10G10B10_SNORM_A2_UNORM -> R16G16B16A16_SNORM
 *   190 R4G4_UNORM               -> R8G8_UNORM
 *
 * A depth texture that is also read is created typeless on the host, with the concrete format
 * named by each view: a layer on Metal creates a fully typed depth-stencil texture without the ability
 * to be viewed in another format, and Metal aborts on the depth-plane view. The title's own
 * D32 buffers already follow that pattern (R32G8X24_TYPELESS texture, D32_FLOAT_S8X24_UINT view).
 * bx_host_resource_format is therefore used for resource descriptions and bx_host_format for
 * everything else.
 *
 * Known limits. A substituted vertex-input format can be wider than the console one (an element
 * keeps its offset and the stride its size, so the host reads that element wrongly: better than an
 * abort, logged as console_format). The texel size differs, so a host resource of a substituted format cannot take
 * the title's raw texel bytes (part of uploading placed texture contents, which is separate
 * work), the sizes GetResourceAllocationInfo and GetCopyableFootprints report are the host
 * format's, and GetDesc on such a resource reports the host format.
 */
#ifndef BX_D3D12_XS_CONSOLE_FORMATS_H
#define BX_D3D12_XS_CONSOLE_FORMATS_H

#include <windows.h>
#include <d3d12.h>
#include <dxgiformat.h>

#include <vector>

constexpr int kBxFormatR10G10B10_7E3_A2_FLOAT = 116;
constexpr int kBxFormatR10G10B10_6E4_A2_FLOAT = 117;
constexpr int kBxFormatD16_UNORM_S8_UINT = 118;
constexpr int kBxFormatR16_UNORM_X8_TYPELESS = 119;
constexpr int kBxFormatX16_TYPELESS_G8_UINT = 120;
constexpr int kBxFormatR10G10B10_SNORM_A2_UNORM = 189;
constexpr int kBxFormatR4G4_UNORM = 190;

constexpr bool bx_is_console_only_format(DXGI_FORMAT format) {
    const int f = static_cast<int>(format);
    return (f >= 116 && f <= 120) || f == 189 || f == 190;
}

constexpr DXGI_FORMAT bx_host_format(DXGI_FORMAT format) {
    switch (static_cast<int>(format)) {
    case kBxFormatR10G10B10_7E3_A2_FLOAT:
    case kBxFormatR10G10B10_6E4_A2_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case kBxFormatD16_UNORM_S8_UINT: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    case kBxFormatR16_UNORM_X8_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case kBxFormatX16_TYPELESS_G8_UINT: return DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    case kBxFormatR10G10B10_SNORM_A2_UNORM: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case kBxFormatR4G4_UNORM: return DXGI_FORMAT_R8G8_UNORM;
    default: return format;
    }
}

constexpr DXGI_FORMAT bx_host_resource_format(DXGI_FORMAT format) {
    return static_cast<int>(format) == kBxFormatD16_UNORM_S8_UINT ? DXGI_FORMAT_R32G8X24_TYPELESS : bx_host_format(format);
}

/* Logs the first translation of each console-only format (console_formats.cpp). */
void bx_note_console_format(DXGI_FORMAT format, const char* where);

/* Xbox-only values in the other fields a resource, heap or queue description carries (#770).
 *
 * The console's d3d12_xs.h extends several PC enumerations with values the PC enumerations do not
 * have, and in two places gives a bit a different meaning from the PC header's:
 *
 *   D3D12_TEXTURE_LAYOUT   0x100-0x11F D3D12XBOX_TEXTURE_LAYOUT_SWIZZLE_MODE_*, with a bank rotation
 *                          in bits 12-15 (D3D12XBOX_BANK_ROTATED_SWIZZLE_MODE). PC: 0-3 only.
 *   D3D12_RESOURCE_FLAGS   0x1-0x20 as on PC. 0x80 is RAYTRACING_ACCELERATION_STRUCTURE on the
 *                          console but VIDEO_ENCODE_REFERENCE_ONLY on PC (where the acceleration
 *                          structure flag is 0x100). 0x100 and 0x200 are FORCE_*_TEXTURE_COMPATIBILITY,
 *                          and 0x10000-0x4000000, 0x40000000 and 0x80000000 are D3D12XBOX_RESOURCE_FLAG_*.
 *   D3D12_HEAP_FLAGS       0x2 is D3D12XBOX_HEAP_FLAG_ALLOW_INDIRECT_BUFFERS; PC has no 0x2.
 *   D3D12_RESOURCE_STATES  PRESENT is 0x100000 on the console and 0 (COMMON) on PC;
 *                          0x02000000-0x40000000 are D3D12XBOX_RESOURCE_STATE_PRESERVE_*.
 *   D3D12_COMMAND_QUEUE_FLAGS  bits 24-27 are D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_*.
 *   D3D12_RESOURCE_BARRIER_FLAGS  0x1 BEGIN_ONLY and 0x2 END_ONLY as on PC; 0x10000 is
 *                          D3D12XBOX_RESOURCE_BARRIER_FLAG_PREVENT_PIPELINE_FLUSH.
 *
 * None of them has a host meaning this layer can give, so the host gets the PC part only: a console
 * layout becomes UNKNOWN for a texture and ROW_MAJOR for a buffer, the console resource flags keep
 * 0x1-0x20 only (an acceleration structure buffer is an ordinary unordered-access buffer on PC),
 * console PRESENT becomes PC PRESENT, a barrier keeps BEGIN_ONLY and END_ONLY only, and the other
 * console bits are removed. Each removed bit is
 * logged the first time it is seen (xbox_bits_for_host). */
constexpr UINT kBxXboxLayoutFirst = 0x100;
constexpr UINT kBxPcResourceFlags = 0x3F;   // ALLOW_RENDER_TARGET .. ALLOW_SIMULTANEOUS_ACCESS: same bits on both
constexpr UINT kBxXboxHeapFlags = 0x2;
constexpr UINT kBxXboxStatePresent = 0x100000;
constexpr UINT kBxXboxStatePreserve = 0x7E000000;
constexpr UINT kBxXboxQueuePriority = 0x0F000000;
constexpr UINT kBxPcBarrierFlags = 0x3;   // BEGIN_ONLY | END_ONLY: same bits on both

constexpr D3D12_TEXTURE_LAYOUT bx_host_layout(D3D12_RESOURCE_DIMENSION dimension, D3D12_TEXTURE_LAYOUT layout) {
    if (static_cast<UINT>(layout) < kBxXboxLayoutFirst) return layout;
    return dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
}
constexpr D3D12_RESOURCE_FLAGS bx_host_resource_flags(D3D12_RESOURCE_FLAGS flags) {
    UINT host = static_cast<UINT>(flags) & kBxPcResourceFlags;
    // PC D3D12 forbids combining ALLOW_DEPTH_STENCIL with ALLOW_UNORDERED_ACCESS (and Metal cannot
    // bind a depth-stencil texture as a UAV; console_formats.cpp already nulls UAVs on depth textures).
    if (host & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) host &= ~static_cast<UINT>(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    return static_cast<D3D12_RESOURCE_FLAGS>(host);
}
constexpr D3D12_HEAP_FLAGS bx_host_heap_flags(D3D12_HEAP_FLAGS flags) {
    return static_cast<D3D12_HEAP_FLAGS>(static_cast<UINT>(flags) & ~kBxXboxHeapFlags);
}
constexpr D3D12_RESOURCE_STATES bx_host_state(D3D12_RESOURCE_STATES state) {
    return static_cast<D3D12_RESOURCE_STATES>(static_cast<UINT>(state) & ~(kBxXboxStatePresent | kBxXboxStatePreserve));
}
constexpr D3D12_COMMAND_QUEUE_FLAGS bx_host_queue_flags(D3D12_COMMAND_QUEUE_FLAGS flags) {
    return static_cast<D3D12_COMMAND_QUEUE_FLAGS>(static_cast<UINT>(flags) & ~kBxXboxQueuePriority);
}
constexpr D3D12_RESOURCE_BARRIER_FLAGS bx_host_barrier_flags(D3D12_RESOURCE_BARRIER_FLAGS flags) {
    return static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(static_cast<UINT>(flags) & kBxPcBarrierFlags);
}

/* Which field a value came from, for the log. */
enum class BxXboxField { Layout, ResourceFlags, HeapFlags, State, QueueFlags, BarrierFlags };

/* Logs the first time each Xbox-only bit (each console layout, for Layout) of `field` is removed
 * for the host (console_formats.cpp). Does nothing when `before == after`. */
void bx_note_xbox_bits(BxXboxField field, UINT before, UINT after, const char* where);

/* The logging forms of the translations above: what every entry point passes to the host. */
inline D3D12_HEAP_FLAGS bx_host_heap_flags(D3D12_HEAP_FLAGS flags, const char* where) {
    const D3D12_HEAP_FLAGS host = bx_host_heap_flags(flags);
    bx_note_xbox_bits(BxXboxField::HeapFlags, flags, host, where);
    return host;
}
inline D3D12_RESOURCE_STATES bx_host_state(D3D12_RESOURCE_STATES state, const char* where) {
    const D3D12_RESOURCE_STATES host = bx_host_state(state);
    bx_note_xbox_bits(BxXboxField::State, state, host, where);
    // The shim can copy an indirect argument on the GPU before dispatching it.
    if (host & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) return host | D3D12_RESOURCE_STATE_COPY_SOURCE;
    return host;
}
inline D3D12_COMMAND_QUEUE_FLAGS bx_host_queue_flags(D3D12_COMMAND_QUEUE_FLAGS flags, const char* where) {
    const D3D12_COMMAND_QUEUE_FLAGS host = bx_host_queue_flags(flags);
    bx_note_xbox_bits(BxXboxField::QueueFlags, flags, host, where);
    return host;
}
inline D3D12_RESOURCE_FLAGS bx_host_resource_flags(D3D12_RESOURCE_FLAGS flags, const char* where) {
    const D3D12_RESOURCE_FLAGS host = bx_host_resource_flags(flags);
    bx_note_xbox_bits(BxXboxField::ResourceFlags, flags, host, where);
    return host;
}
inline D3D12_RESOURCE_BARRIER_FLAGS bx_host_barrier_flags(D3D12_RESOURCE_BARRIER_FLAGS flags, const char* where) {
    const D3D12_RESOURCE_BARRIER_FLAGS host = bx_host_barrier_flags(flags);
    bx_note_xbox_bits(BxXboxField::BarrierFlags, flags, host, where);
    return host;
}
/* A view, footprint, pipeline or castable format as the host must see it, logged the first time. */
inline DXGI_FORMAT bx_host_format(DXGI_FORMAT format, const char* where) {
    if (!bx_is_console_only_format(format)) return format;
    bx_note_console_format(format, where);
    return bx_host_format(format);
}

/* True when a resource uses an Xbox-renderable format that PC D3D12 forbids as a render target
 * (D3D11.3 19.1.4: R9G9B9E5_SHAREDEXP is read-only on PC). Backed with R11G11B10_FLOAT (same
 * 32-bit texel size, unsigned HDR float, full RTV/SRV/UAV support). */
constexpr bool bx_is_xbox_rt_format(DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
    return format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP && (flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
}

/* Rewrites a render-target format (RTVFormats in a PSO, or an RTV view) that PC D3D12 forbids. */
constexpr DXGI_FORMAT bx_host_rt_format(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP ? DXGI_FORMAT_R11G11B10_FLOAT : bx_host_format(format);
}

/* When a view names R9G9B9E5_SHAREDEXP on a host resource promoted to R11G11B10_FLOAT, match the
 * host resource's format so SRV/UAV/RTV creation succeeds. */
template <typename ViewDesc>
const ViewDesc* bx_match_host_rt_view(ID3D12Resource* host_resource, const ViewDesc* in, ViewDesc& scratch) {
    if (!in || in->Format != DXGI_FORMAT_R9G9B9E5_SHAREDEXP) return in;
    if (host_resource && host_resource->GetDesc().Format != DXGI_FORMAT_R11G11B10_FLOAT) return in;
    scratch = *in;
    scratch.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    return &scratch;
}

/* True when a resource description (D3D12_RESOURCE_DESC or D3D12_RESOURCE_DESC1) has a console
 * format, layout or resource flag. */
template <typename Desc>
constexpr bool bx_resource_desc_is_xbox(const Desc& desc) {
    return bx_is_console_only_format(desc.Format) || bx_is_xbox_rt_format(desc.Format, desc.Flags) ||
           bx_host_layout(desc.Dimension, desc.Layout) != desc.Layout ||
           bx_host_resource_flags(desc.Flags) != desc.Flags;
}

/* Rewrites a resource description as the host must see it: format, layout and flags. */
template <typename Desc>
void bx_make_host_resource_desc(Desc& desc, const char* where) {
    if (bx_is_console_only_format(desc.Format)) {
        bx_note_console_format(desc.Format, where);
        desc.Format = bx_host_resource_format(desc.Format);
    } else if (bx_is_xbox_rt_format(desc.Format, desc.Flags)) {
        bx_note_console_format(desc.Format, where);
        desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    }
    const D3D12_TEXTURE_LAYOUT layout = bx_host_layout(desc.Dimension, desc.Layout);
    bx_note_xbox_bits(BxXboxField::Layout, desc.Layout, layout, where);
    desc.Layout = layout;
    desc.Flags = bx_host_resource_flags(desc.Flags, where);
}

/* A structure with a `Format` member (resource description, clear value, view description) as
 * the host must see it. of() returns the caller's pointer unchanged when nothing needs
 * translating, so the common case costs one comparison and no copy. of_resource() also removes
 * the console layout and resource flags of a resource description (see above). */
template <typename T>
class BxHostFormat {
public:
    const T* of(const T* in, const char* where) {
        if (!in || !bx_is_console_only_format(in->Format)) return in;
        bx_note_console_format(in->Format, where);
        value_ = *in;
        value_.Format = bx_host_format(in->Format);
        return &value_;
    }
    /* For D3D12_RESOURCE_DESC and D3D12_RESOURCE_DESC1. */
    const T* of_resource(const T* in, const char* where) {
        if (!in || !bx_resource_desc_is_xbox(*in)) return in;
        value_ = *in;
        bx_make_host_resource_desc(value_, where);
        return &value_;
    }

private:
    T value_;
};

/* A list of formats (castable formats) as the host must see it. of() returns the caller's
 * pointer unchanged when no format needs translating. */
class BxHostFormats {
public:
    DXGI_FORMAT* of(UINT32 count, DXGI_FORMAT* in, const char* where) {
        if (!in) return in;
        bool console = false;
        for (UINT32 i = 0; i < count && !console; ++i) console = bx_is_console_only_format(in[i]);
        if (!console) return in;
        values_.assign(in, in + count);
        for (DXGI_FORMAT& f : values_) f = bx_host_format(f, where);
        return values_.data();
    }

private:
    std::vector<DXGI_FORMAT> values_;
};

#endif
