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
 * Known limits. The texel size differs, so a host resource of a substituted format cannot take
 * the title's raw texel bytes (part of uploading placed texture contents, which is separate
 * work), the sizes GetResourceAllocationInfo and GetCopyableFootprints report are the host
 * format's, and GetDesc on such a resource reports the host format.
 */
#ifndef BX_D3D12_XS_CONSOLE_FORMATS_H
#define BX_D3D12_XS_CONSOLE_FORMATS_H

#include <dxgiformat.h>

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

/* A structure with a `Format` member (resource description, clear value, view description) as
 * the host must see it. of() returns the caller's pointer unchanged when nothing needs
 * translating, so the common case costs one comparison and no copy. */
template <typename T>
class BxHostFormat {
public:
    const T* of(const T* in, const char* where) { return translate(in, where, false); }
    /* For D3D12_RESOURCE_DESC and D3D12_RESOURCE_DESC1. */
    const T* of_resource(const T* in, const char* where) { return translate(in, where, true); }

private:
    const T* translate(const T* in, const char* where, bool resource) {
        if (!in || !bx_is_console_only_format(in->Format)) return in;
        bx_note_console_format(in->Format, where);
        value_ = *in;
        value_.Format = resource ? bx_host_resource_format(in->Format) : bx_host_format(in->Format);
        return &value_;
    }
    T value_;
};

#endif
