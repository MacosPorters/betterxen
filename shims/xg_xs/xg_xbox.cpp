/*
 * The XG texture-address contract as titles call it (authorized GDK documentation, xg_xs.h):
 * XGCreateTextureComputer(const XG_RESOURCE_DESC*, XGTextureAddressComputer**) and
 * XGSuggestSwizzleMode(const XG_RESOURCE_DESC*, flags, XG_TEXTURE_LAYOUT*). Only the structure
 * layouts, enum values and the method order are taken from there; no header text is reproduced.
 *
 * Linear layouts (explicit LINEAR, row-major, and an undefined swizzle) are mip-major, with
 * rows aligned to 256 bytes and mips to 512. The resource size is that linear size: it is not
 * rounded up to 64 KiB. A default layout (UNKNOWN, 0) is the suggested swizzle instead
 * (SW_4KB_S for a colour texture, SW_64KB_Z when the format has a stencil plane). Depth-stencil
 * formats get a separate depth plane and stencil plane. Every method uses the same layout, so
 * sizes, offsets, texel addresses and copies agree with each other. Data a title stores
 * pre-tiled for the console's swizzle modes is not detiled by this layer.
 *
 * An explicit request for XG_TEXTURE_LAYOUT_SWIZZLE_MODE_64KB_S on a 2D texture that fits in
 * one 64 KiB tile (one mip, one slice, 4-, 8- or 16-byte elements) uses the public RDNA 2
 * SW_64KB_S pattern (see Sw64kbS), which matches Microsoft's D3D12 standard swizzle at 4 bytes
 * per element. Every other explicit swizzle mode is computed by the vendored AMD addrlib
 * (xg_addr.cpp). Addrlib refusing a description still lays that texture out linearly and logs
 * it: titles do not check XGCreateTextureComputer for a mode they request, so refusing it
 * crashed one.
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dxgiformat.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "bx_log.h"
#include "xg_addr.h"

namespace {

// --- XG types (layouts from xg_xs.h) -------------------------------------------------------
enum : uint32_t {
    kDimBuffer = 1,
    kDimTexture1D = 2,
    kDimTexture2D = 3,
    kDimTexture3D = 4,
};
// XG_TEXTURE_LAYOUT: 0 default (the suggested swizzle; see suggested_layout), 1 row major,
// 2 64 KB with an undefined swizzle, or 0x100 | XG_SWIZZLE_MODE to request one swizzle mode.
constexpr uint32_t kLayoutSwizzleFlag = 0x100;
constexpr uint32_t kLayout64KbUndefined = 2;       // XG_TEXTURE_LAYOUT_64KB: 64 KB, undefined swizzle
constexpr uint32_t kLayoutSwizzleLinear = 0x100;   // XG_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR
constexpr uint32_t kSwizzleModeLinear = 0;
constexpr uint32_t kSwizzleMode64KbS = 9;          // XG_SWIZZLE_MODE_64KB_S
enum : uint32_t { kPlaneUnused = 0, kPlaneDefault = 1, kPlaneDepth = 7, kPlaneStencil = 8 };

// --- RDNA 2 SW_64KB_S (clean-room, ported from the earlier xg_xs.cpp) ---------------------
// Within one 64 KiB tile, the byte offset of element (x, y) is pdep(x, x_mask) | pdep(y, y_mask),
// x and y in elements (texels, or 4x4 blocks for BC). The masks come from the public AddrLib RB+
// pattern tables (GFX10_SW_64K_S_RBPLUS_PATINFO, MIT); at 4 bytes per element the x mask equals
// the public D3D12 standard-swizzle xBytesMask 0xAA8F without its two intra-texel bits, and the y
// mask equals D3D12's 0x5570. Each row is a bijection over its tile. How tiles are ordered across a
// larger surface is not established from public sources, so only surfaces that fit in one tile
// are addressed; larger ones fall back to the logged linear layout.
struct Sw64kbS {
    uint32_t bytes;
    uint32_t x_mask;
    uint32_t y_mask;
    uint32_t tile_x;   // elements per tile row
    uint32_t tile_y;   // element rows per tile
};
bool sw64kb_s_params(uint32_t bytes, Sw64kbS* out) {
    switch (bytes) {
        case 4: *out = {4, 0xAA8Cu, 0x5570u, 128, 128}; return true;
        case 8: *out = {8, 0xAAC8u, 0x5530u, 128, 64}; return true;
        case 16: *out = {16, 0xAAC0u, 0x5530u, 64, 64}; return true;
        default: return false;
    }
}
uint32_t pdep(uint32_t value, uint32_t mask) {
    uint32_t out = 0;
    for (uint32_t bit = 1; mask; bit <<= 1) {
        const uint32_t lowest = mask & (0u - mask);
        if (value & bit) out |= lowest;
        mask ^= lowest;
    }
    return out;
}
uint32_t pext(uint32_t value, uint32_t mask) {
    uint32_t out = 0;
    for (uint32_t bit = 1; mask; bit <<= 1) {
        const uint32_t lowest = mask & (0u - mask);
        if (value & lowest) out |= bit;
        mask ^= lowest;
    }
    return out;
}
constexpr uint64_t kTileBytes = 64 * 1024;

struct XgSampleDesc {
    UINT Count;
    UINT Quality;
};

struct XgResourceDesc {
    uint32_t Dimension;
    UINT64 Alignment;
    UINT64 Width;
    UINT Height;
    UINT16 DepthOrArraySize;
    UINT16 MipLevels;
    uint32_t Format;
    XgSampleDesc SampleDesc;
    uint32_t Layout;
    uint32_t MiscFlags;
};

struct XgMipLevelLayout {
    UINT64 SizeBytes;
    UINT64 OffsetBytes;
    UINT64 Slice2DSizeBytes;
    UINT32 PitchPixels;
    UINT32 PitchBytes;
    UINT32 AlignmentBytes;
    UINT32 PaddedWidthElements;
    UINT32 PaddedHeightElements;
    UINT32 PaddedDepthOrArraySize;
    UINT32 WidthElements;
    UINT32 HeightElements;
    UINT32 WidthPixels;
    UINT32 HeightPixels;
    UINT32 DepthOrArraySize;
    UINT32 SampleCount;
    uint32_t SwizzleMode;
    UINT64 BankRotationAddressBitMask;
    UINT64 BankRotationBytesPerSlice;
    UINT32 SliceDepthElements;
    UINT32 IsMipTail;
    UINT32 MipTailOffsetElementsX : 11;
    UINT32 MipTailOffsetElementsY : 11;
    UINT32 MipTailOffsetElementsZ : 10;
};

constexpr int kMaxMips = 15;
constexpr int kMaxPlanes = 4;

struct XgPlaneLayout {
    uint32_t Usage;
    UINT64 SizeBytes;
    UINT64 SliceSizeBytes;
    UINT64 BaseOffsetBytes;
    UINT64 BaseAlignmentBytes;
    UINT32 BytesPerElement;
    UINT32 StandardMipCount;
    UINT32 MipTailMipCount;
    XgMipLevelLayout MipLayout[kMaxMips];
};

struct XgResourceLayout {
    UINT64 SizeBytes;
    UINT64 BaseAlignmentBytes;
    UINT32 MipLevels;
    UINT32 Planes;
    XgPlaneLayout Plane[kMaxPlanes];
    uint32_t Dimension;
};

// Pinned against the layouts derived from the GDK header (natural x64 alignment).
static_assert(sizeof(XgResourceDesc) == 56, "XG_RESOURCE_DESC size");
static_assert(offsetof(XgResourceDesc, Alignment) == 8 && offsetof(XgResourceDesc, Width) == 16, "XG_RESOURCE_DESC");
static_assert(sizeof(XgMipLevelLayout) == 112, "XG_MIPLEVEL_LAYOUT size");
static_assert(offsetof(XgPlaneLayout, MipLayout) == 56 && sizeof(XgPlaneLayout) == 1736, "XG_PLANE_LAYOUT size");
static_assert(offsetof(XgResourceLayout, Plane) == 24 && sizeof(XgResourceLayout) == 6976, "XG_RESOURCE_LAYOUT size");

struct XgPackedMipDesc {
    UINT8 NumStandardMips;
    UINT8 NumPackedMips;
    UINT32 NumTilesForPackedMips;
    UINT32 StartTileIndexInOverallResource;
};
struct XgTileShape {
    UINT32 WidthInTexels;
    UINT32 HeightInTexels;
    UINT32 DepthInTexels;
};
struct XgSubresourceTiling {
    UINT32 WidthInTiles;
    UINT16 HeightInTiles;
    UINT16 DepthInTiles;
    UINT32 StartTileIndexInOverallResource;
};

// --- Formats -------------------------------------------------------------------------------
struct FormatInfo {
    uint32_t block;      // texels per element edge: 1, or 4 for block compression
    uint32_t bytes;      // bytes per element
    uint32_t stencil;    // 1 when the format carries a stencil plane
};

bool format_info(uint32_t f, FormatInfo* out) {
    auto set = [&](uint32_t block, uint32_t bytes, uint32_t stencil = 0) {
        *out = {block, bytes, stencil};
        return true;
    };
    if (f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT) return set(1, 16);
    if (f >= DXGI_FORMAT_R32G32B32_TYPELESS && f <= DXGI_FORMAT_R32G32B32_SINT) return set(1, 12);
    if (f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_R32G32_SINT) return set(1, 8);
    if (f >= DXGI_FORMAT_R32G8X24_TYPELESS && f <= DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) return set(1, 4, 1);
    if (f >= DXGI_FORMAT_R10G10B10A2_TYPELESS && f <= DXGI_FORMAT_R32_SINT) return set(1, 4);
    if (f >= DXGI_FORMAT_R24G8_TYPELESS && f <= DXGI_FORMAT_X24_TYPELESS_G8_UINT) return set(1, 4, 1);
    if (f >= DXGI_FORMAT_R8G8_TYPELESS && f <= DXGI_FORMAT_R16_SINT) return set(1, 2);
    if (f >= DXGI_FORMAT_R8_TYPELESS && f <= DXGI_FORMAT_A8_UNORM) return set(1, 1);
    if (f == DXGI_FORMAT_R9G9B9E5_SHAREDEXP || f == DXGI_FORMAT_R8G8_B8G8_UNORM || f == DXGI_FORMAT_G8R8_G8B8_UNORM) return set(1, 4);
    if ((f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC1_UNORM_SRGB) ||
        (f >= DXGI_FORMAT_BC4_TYPELESS && f <= DXGI_FORMAT_BC4_SNORM)) {
        return set(4, 8);
    }
    if ((f >= DXGI_FORMAT_BC2_TYPELESS && f <= DXGI_FORMAT_BC3_UNORM_SRGB) ||
        (f >= DXGI_FORMAT_BC5_TYPELESS && f <= DXGI_FORMAT_BC5_SNORM) ||
        (f >= DXGI_FORMAT_BC6H_TYPELESS && f <= DXGI_FORMAT_BC7_UNORM_SRGB)) {
        return set(4, 16);
    }
    if (f >= DXGI_FORMAT_B5G6R5_UNORM && f <= DXGI_FORMAT_B5G5R5A1_UNORM) return set(1, 2);
    if (f >= DXGI_FORMAT_B8G8R8A8_UNORM && f <= DXGI_FORMAT_B8G8R8X8_UNORM_SRGB) return set(1, 4);
    if (f == DXGI_FORMAT_B4G4R4A4_UNORM) return set(1, 2);
    // Console formats past the PC DXGI set. Element sizes are the format's bit width: 32, 16 or 8.
    // 118 is a depth-stencil texture, so it has a stencil plane, as D24_UNORM_S8_UINT does.
    // 119 and 120 are that texture's depth and stencil views; each element is the 16-bit plane.
    if (f == 116 || f == 117 || f == 189) return set(1, 4);   // R10G10B10_7E3_A2_FLOAT, _6E4_A2_FLOAT, _SNORM_A2_UNORM
    if (f == 118) return set(1, 2, 1);                        // D16_UNORM_S8_UINT
    if (f == 119 || f == 120) return set(1, 2);               // R16_UNORM_X8_TYPELESS, X16_TYPELESS_G8_UINT
    if (f == 190) return set(1, 1);                           // R4G4_UNORM
    return false;
}

// Layout value XGSuggestSwizzleMode writes. UNKNOWN on a texture means this layout.
uint32_t suggested_layout(const XgResourceDesc& desc) {
    if (desc.Dimension < kDimTexture1D || desc.Dimension > kDimTexture3D) return kLayoutSwizzleLinear;
    FormatInfo fi{1, 1, 0};
    const uint32_t mode = format_info(desc.Format, &fi) && fi.stencil ? 8u : 5u;   // 64KB_Z, or 4KB_S
    return kLayoutSwizzleFlag | mode;
}

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }
uint32_t mip_extent(uint64_t base, uint32_t mip) {
    const uint64_t v = base >> mip;
    return v ? static_cast<uint32_t>(v) : 1u;
}

constexpr uint64_t kRowAlign = 256;
constexpr uint64_t kMipAlign = 512;
constexpr uint64_t kResourceAlign = 64 * 1024;

void log_rejected(const XgResourceDesc* d, const char* why) {
    char detail[200];
    std::snprintf(detail, sizeof(detail), "%s: dim=%u width=%llu height=%u depth_or_array=%u mips=%u format=%u samples=%u layout=0x%x",
                  why, d->Dimension, static_cast<unsigned long long>(d->Width), d->Height, d->DepthOrArraySize,
                  d->MipLevels, d->Format, d->SampleDesc.Count, d->Layout);
    bx_log_emit(BX_LOG_WARN, "xg_xs", "texture_computer_rejected", detail);
}

// A requested swizzle mode this layer does not implement: laid out (and reported) linearly; the
// first request for each mode is logged, with the description.
void log_linear_instead(const XgResourceDesc* d) {
    static std::atomic<uint32_t> seen[32];
    const uint32_t mode = d->Layout & 0x1F;
    if (seen[mode].exchange(1)) return;
    log_rejected(d, "requested swizzle mode is not implemented; laid out and reported as LINEAR");
}

// --- The computer ---------------------------------------------------------------------------
class XGTextureAddressComputer {
public:
    virtual ULONG AddRef() = 0;
    virtual ULONG Release() = 0;
    virtual HRESULT GetResourceLayout(XgResourceLayout* layout) = 0;
    virtual UINT64 GetResourceSizeBytes() = 0;
    virtual UINT64 GetResourceBaseAlignmentBytes() = 0;
    virtual UINT64 GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) = 0;
    virtual UINT64 GetTexelElementOffsetBytes(UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 z_or_slice,
                                              UINT32 sample, UINT32* bit_position) = 0;
    virtual HRESULT GetTexelCoordinate(UINT64 offset, UINT32* plane, UINT32* mip, UINT64* x, UINT32* y,
                                       UINT32* z_or_slice, UINT32* sample) = 0;
    virtual HRESULT CopyIntoSubresource(void* base, UINT32 plane, UINT32 subresource, const void* linear,
                                        UINT32 row_pitch, UINT32 slice_pitch) = 0;
    virtual HRESULT CopyFromSubresource(void* linear, UINT32 plane, UINT32 subresource, UINT32 sample,
                                        const void* base, UINT32 row_pitch, UINT32 slice_pitch) = 0;
    virtual HRESULT GetResourceTiling(UINT32* total_tiles, XgPackedMipDesc* packed, XgTileShape* shape,
                                      UINT32* subresource_count, UINT32 first_subresource,
                                      XgSubresourceTiling* tilings) = 0;
    virtual HRESULT GetTextureViewDescriptor(UINT32 plane, void* descriptor) = 0;
    virtual bool IsTiledResource() = 0;
    virtual HRESULT GetSwizzlePatternInfo(UINT32 plane, void* info) = 0;
};

class LayoutComputer final : public XGTextureAddressComputer {
public:
    static HRESULT create(const XgResourceDesc& desc, XGTextureAddressComputer** out);

    ULONG AddRef() override { return ++refs_; }
    ULONG Release() override {
        const ULONG left = --refs_;
        if (!left) delete this;
        return left;
    }
    HRESULT GetResourceLayout(XgResourceLayout* layout) override {
        if (!layout) return E_POINTER;
        *layout = layout_;
        return S_OK;
    }
    UINT64 GetResourceSizeBytes() override { return layout_.SizeBytes; }
    UINT64 GetResourceBaseAlignmentBytes() override { return layout_.BaseAlignmentBytes; }
    UINT64 GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) override {
        if (plane >= layout_.Planes || mip >= layout_.MipLevels) return 0;
        return layout_.Plane[plane].MipLayout[mip].OffsetBytes;
    }
    UINT64 GetTexelElementOffsetBytes(UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 z, UINT32 sample,
                                      UINT32* bit_position) override {
        if (bit_position) *bit_position = 0;
        if (plane >= layout_.Planes || mip >= layout_.MipLevels) return 0;
        const XgPlaneLayout& p = layout_.Plane[plane];
        const XgMipLevelLayout& m = p.MipLayout[mip];
        const uint64_t ex = x / block_, ey = y / block_;
        if (addr_) return xg_addr_texel(addr_lay_, plane, mip, x, y, z, sample, bit_position);
        if (swizzled_) {
            if (ex >= sw_.tile_x || ey >= sw_.tile_y) return 0;
            return m.OffsetBytes + element_offset(static_cast<uint32_t>(ex), static_cast<uint32_t>(ey));
        }
        return m.OffsetBytes + z * m.Slice2DSizeBytes + ey * m.PitchBytes +
               (ex * m.SampleCount + sample) * p.BytesPerElement;
    }
    HRESULT GetTexelCoordinate(UINT64 offset, UINT32* plane, UINT32* mip, UINT64* x, UINT32* y, UINT32* z,
                               UINT32* sample) override {
        if (addr_) return xg_addr_coord(addr_lay_, offset, plane, mip, x, y, z, sample) ? S_OK : E_FAIL;
        for (UINT32 pi = 0; pi < layout_.Planes; ++pi) {
            const XgPlaneLayout& p = layout_.Plane[pi];
            for (UINT32 mi = 0; mi < layout_.MipLevels; ++mi) {
                const XgMipLevelLayout& m = p.MipLayout[mi];
                if (offset < m.OffsetBytes || offset >= m.OffsetBytes + m.SizeBytes) continue;
                const uint64_t rel = offset - m.OffsetBytes;
                if (swizzled_) {
                    const uint32_t in_tile = static_cast<uint32_t>(rel);
                    if (plane) *plane = pi;
                    if (mip) *mip = mi;
                    if (z) *z = 0;
                    if (y) *y = pext(in_tile, sw_.y_mask) * block_;
                    if (x) *x = static_cast<UINT64>(pext(in_tile, sw_.x_mask)) * block_;
                    if (sample) *sample = 0;
                    return S_OK;
                }
                const uint64_t in_slice = rel % m.Slice2DSizeBytes;
                const uint64_t element = (in_slice % m.PitchBytes) / p.BytesPerElement;
                if (plane) *plane = pi;
                if (mip) *mip = mi;
                if (z) *z = static_cast<UINT32>(rel / m.Slice2DSizeBytes);
                if (y) *y = static_cast<UINT32>(in_slice / m.PitchBytes * block_);
                if (x) *x = element / m.SampleCount * block_;
                if (sample) *sample = static_cast<UINT32>(element % m.SampleCount);
                return S_OK;
            }
        }
        return E_INVALIDARG;
    }
    HRESULT CopyIntoSubresource(void* base, UINT32 plane, UINT32 subresource, const void* linear, UINT32 row_pitch,
                                UINT32 slice_pitch) override {
        return copy(static_cast<uint8_t*>(base), plane, subresource, static_cast<const uint8_t*>(linear), row_pitch,
                    slice_pitch, true);
    }
    HRESULT CopyFromSubresource(void* linear, UINT32 plane, UINT32 subresource, UINT32, const void* base,
                                UINT32 row_pitch, UINT32 slice_pitch) override {
        return copy(static_cast<uint8_t*>(const_cast<void*>(base)), plane, subresource, static_cast<uint8_t*>(linear),
                    row_pitch, slice_pitch, false);
    }
    HRESULT GetResourceTiling(UINT32* total_tiles, XgPackedMipDesc* packed, XgTileShape* shape, UINT32* count,
                              UINT32 first, XgSubresourceTiling* tilings) override {
        // D3D12 standard 64 KB tiles (the public D3D12 tiled-resource rules): the tile shape follows
        // the element size (256x256 one-byte elements down to 64x64 sixteen-byte ones, in blocks for
        // block-compressed formats). Leading mips at least one tile wide and high are standard; the
        // smaller rest are packed into a mip tail per array slice, as on the console, whose titles
        // expect few standard mips. Tiles are numbered over the subresources in order (mip-major
        // within a slice), each slice's packed tail after its standard mips.
        // 3D resources use the D3D12 standard 3D tile shapes (64x32x32 one-byte elements down to
        // 16x16x16 sixteen-byte ones), 1D textures a 64 KiB row of elements, buffers 64 KiB.
        const uint32_t bpe = layout_.Plane[0].BytesPerElement;
        const bool volume = layout_.Dimension == kDimTexture3D;
        uint32_t tile_w = 128, tile_h = 128, tile_d = 1;
        if (layout_.Dimension == kDimBuffer) {
            tile_w = 65536;
            tile_h = 1;
        } else if (layout_.Dimension == kDimTexture1D) {
            tile_w = 65536 / (bpe ? bpe : 1) * block_;
            tile_h = 1;
        } else if (volume) {
            switch (bpe) {
                case 1: tile_w = 64; tile_h = 32; tile_d = 32; break;
                case 2: tile_w = 32; tile_h = 32; tile_d = 32; break;
                case 4: tile_w = 32; tile_h = 32; tile_d = 16; break;
                case 8: tile_w = 32; tile_h = 16; tile_d = 16; break;
                case 16: tile_w = 16; tile_h = 16; tile_d = 16; break;
                default: tile_w = 32; tile_h = 32; tile_d = 16; break;
            }
            tile_w *= block_;
            tile_h *= block_;
        } else {
            switch (bpe) {
                case 1: tile_w = 256; tile_h = 256; break;
                case 2: tile_w = 256; tile_h = 128; break;
                case 4: tile_w = 128; tile_h = 128; break;
                case 8: tile_w = 128; tile_h = 64; break;
                case 16: tile_w = 64; tile_h = 64; break;
                default: break;
            }
            tile_w *= block_;
            tile_h *= block_;
        }
        auto depth_of = [&](UINT32 m) { return volume ? layout_.Plane[0].MipLayout[m].DepthOrArraySize : 1u; };
        const UINT32 mips = layout_.MipLevels;
        UINT32 standard = 0;
        while (standard < mips && layout_.Plane[0].MipLayout[standard].WidthPixels >= tile_w &&
               layout_.Plane[0].MipLayout[standard].HeightPixels >= tile_h && depth_of(standard) >= tile_d) {
            ++standard;
        }
        uint64_t tail_bytes = 0;
        for (UINT32 m = standard; m < mips; ++m) {
            tail_bytes += volume ? layout_.Plane[0].MipLayout[m].SizeBytes : layout_.Plane[0].MipLayout[m].Slice2DSizeBytes;
        }
        const UINT32 tail_tiles = standard < mips ? static_cast<UINT32>((tail_bytes + kResourceAlign - 1) / kResourceAlign) : 0;
        auto tiles_of = [&](UINT32 m) {
            const XgMipLevelLayout& l = layout_.Plane[0].MipLayout[m];
            return ((l.WidthPixels + tile_w - 1) / tile_w) * ((l.HeightPixels + tile_h - 1) / tile_h) *
                   ((depth_of(m) + tile_d - 1) / tile_d);
        };
        UINT32 per_slice = tail_tiles;
        for (UINT32 m = 0; m < standard; ++m) per_slice += tiles_of(m);
        if (total_tiles) *total_tiles = per_slice * slices_;
        UINT32 standard_tiles = 0;
        for (UINT32 m = 0; m < standard; ++m) standard_tiles += tiles_of(m);
        if (packed) {
            *packed = {static_cast<UINT8>(standard), static_cast<UINT8>(mips - standard), tail_tiles,
                       standard < mips ? standard_tiles : 0};
        }
        if (shape) *shape = {tile_w, tile_h, tile_d};
        if (count) {
            const UINT32 total = mips * slices_;
            UINT32 written = 0;
            for (UINT32 i = first; i < total && written < *count && tilings; ++i, ++written) {
                const UINT32 m = i % mips, slice = i / mips;
                if (m >= standard) {
                    tilings[written] = {0, 0, 0, 0xFFFFFFFFu};   // packed: no tiling of its own
                    continue;
                }
                UINT32 start = slice * per_slice;
                for (UINT32 k = 0; k < m; ++k) start += tiles_of(k);
                const XgMipLevelLayout& l = layout_.Plane[0].MipLayout[m];
                tilings[written] = {(l.WidthPixels + tile_w - 1) / tile_w,
                                    static_cast<UINT16>((l.HeightPixels + tile_h - 1) / tile_h),
                                    static_cast<UINT16>((depth_of(m) + tile_d - 1) / tile_d), start};
            }
            *count = written;
        }
        return S_OK;
    }
    HRESULT GetTextureViewDescriptor(UINT32, void*) override {
        BX_STUB_LOG("xg_xs.dll", "XGTextureAddressComputer::GetTextureViewDescriptor");
        return E_NOTIMPL;
    }
    bool IsTiledResource() override { return false; }
    HRESULT GetSwizzlePatternInfo(UINT32, void*) override {
        BX_STUB_LOG("xg_xs.dll", "XGTextureAddressComputer::GetSwizzlePatternInfo");
        return E_NOTIMPL;
    }

private:
    HRESULT copy(uint8_t* tiled, UINT32 plane, UINT32 subresource, uint8_t* linear_rw, UINT32 row_pitch,
                 UINT32 slice_pitch, bool into) {
        return copy(tiled, plane, subresource, static_cast<const uint8_t*>(linear_rw), row_pitch, slice_pitch, into,
                    linear_rw);
    }
    HRESULT copy(uint8_t* tiled, UINT32 plane, UINT32 subresource, const uint8_t* linear, UINT32 row_pitch,
                 UINT32 slice_pitch, bool into, uint8_t* linear_out = nullptr) {
        if (!tiled || !linear || plane >= layout_.Planes) return E_INVALIDARG;
        const UINT32 mip = subresource % layout_.MipLevels;
        const UINT32 slice = subresource / layout_.MipLevels;
        const XgPlaneLayout& p = layout_.Plane[plane];
        const XgMipLevelLayout& m = p.MipLayout[mip];
        const bool volume = layout_.Dimension == kDimTexture3D;
        if (slice >= slices_) return E_INVALIDARG;   // slices_ is 1 for a volume: its subresources are its mips
        const UINT32 depth = volume ? m.DepthOrArraySize : 1;
        if (addr_) {
            const uint32_t block = addr_lay_.block ? addr_lay_.block : 1;
            const uint32_t depth = volume ? m.DepthOrArraySize : 1;
            for (UINT32 zz = 0; zz < depth; ++zz) {
                const UINT32 z = volume ? zz : slice;
                for (UINT32 row = 0; row < m.HeightElements; ++row) {
                    for (UINT32 col = 0; col < m.WidthElements; ++col) {
                        uint8_t* t = tiled + xg_addr_texel(addr_lay_, plane, mip, static_cast<uint64_t>(col) * block,
                                                          row * block, z, 0, nullptr);
                        const uint64_t lin = static_cast<uint64_t>(zz) * slice_pitch +
                                             static_cast<uint64_t>(row) * row_pitch +
                                             static_cast<uint64_t>(col) * p.BytesPerElement;
                        if (into) std::memcpy(t, linear + lin, p.BytesPerElement);
                        else std::memcpy(linear_out + lin, t, p.BytesPerElement);
                    }
                }
            }
            return S_OK;
        }
        if (swizzled_) {   // one 2D tile, one mip, one slice: element by element
            if (subresource != 0) return E_INVALIDARG;
            for (UINT32 row = 0; row < m.HeightElements; ++row) {
                for (UINT32 col = 0; col < m.WidthElements; ++col) {
                    uint8_t* t = tiled + m.OffsetBytes + element_offset(col, row);
                    const uint64_t lin = static_cast<uint64_t>(row) * row_pitch + static_cast<uint64_t>(col) * sw_.bytes;
                    if (into) std::memcpy(t, linear + lin, sw_.bytes);
                    else std::memcpy(linear_out + lin, t, sw_.bytes);
                }
            }
            return S_OK;
        }
        const uint64_t row_bytes = static_cast<uint64_t>(m.WidthElements) * m.SampleCount * p.BytesPerElement;
        for (UINT32 z = 0; z < depth; ++z) {
            uint8_t* dst_slice = tiled + m.OffsetBytes + (volume ? z : slice) * m.Slice2DSizeBytes;
            for (UINT32 row = 0; row < m.HeightElements; ++row) {
                uint8_t* t = dst_slice + static_cast<uint64_t>(row) * m.PitchBytes;
                const uint64_t lin = static_cast<uint64_t>(z) * slice_pitch + static_cast<uint64_t>(row) * row_pitch;
                if (into) std::memcpy(t, linear + lin, row_bytes);
                else std::memcpy(linear_out + lin, t, row_bytes);
            }
        }
        return S_OK;
    }

    uint32_t element_offset(uint32_t ex, uint32_t ey) const { return pdep(ex, sw_.x_mask) | pdep(ey, sw_.y_mask); }

    XgResourceLayout layout_{};
    XgAddrLayout addr_lay_{};
    uint32_t block_ = 1;
    uint32_t slices_ = 1;
    bool swizzled_ = false;   // SW_64KB_S, one tile (see Sw64kbS)
    bool addr_ = false;       // every other requested swizzle mode, from addrlib
    Sw64kbS sw_{};
    std::atomic<ULONG> refs_{1};
};

HRESULT LayoutComputer::create(const XgResourceDesc& d, XGTextureAddressComputer** out) {
    FormatInfo fi{1, 1, 0};
    const bool buffer = d.Dimension == kDimBuffer;
    if (!buffer && !format_info(d.Format, &fi)) {
        log_rejected(&d, "format not in the BetterXen XG table");
        return E_INVALIDARG;
    }
    if (d.Dimension < kDimBuffer || d.Dimension > kDimTexture3D || d.Width == 0) {
        log_rejected(&d, "invalid description");
        return E_INVALIDARG;
    }
    // The public D3D12 resource limits (D3D12_REQ_TEXTURE1D/2D_U_DIMENSION 16384,
    // D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION 2048, D3D12_REQ_TEXTURE1D/2D_ARRAY_AXIS_DIMENSION
    // 2048). Within them every pitch fits 32 bits and no size computation overflows. A buffer
    // only needs its 64 KiB-aligned size to fit 64 bits.
    {
        const bool volume = d.Dimension == kDimTexture3D;
        const uint64_t max_xy = volume ? 2048 : 16384;
        const uint32_t height = d.Dimension == kDimTexture1D ? 1 : d.Height;
        const bool too_big = buffer ? d.Width > UINT64_MAX - kResourceAlign
                                    : d.Width > max_xy || height > max_xy || d.DepthOrArraySize > 2048;
        if (too_big) {
            log_rejected(&d, "dimension past the D3D12 resource limits");
            return E_INVALIDARG;
        }
    }
    auto* c = new (std::nothrow) LayoutComputer();
    if (!c) return E_OUTOFMEMORY;
    XgResourceLayout& L = c->layout_;
    L.Dimension = d.Dimension;
    L.BaseAlignmentBytes = d.Alignment > kResourceAlign ? d.Alignment : kResourceAlign;
    if (buffer) {
        L.MipLevels = 1;
        L.Planes = 1;
        XgPlaneLayout& p = L.Plane[0];
        p.Usage = kPlaneDefault;
        p.BytesPerElement = 1;
        p.StandardMipCount = 1;
        p.SizeBytes = p.SliceSizeBytes = d.Width;
        p.BaseAlignmentBytes = L.BaseAlignmentBytes;
        XgMipLevelLayout& m = p.MipLayout[0];
        m.SizeBytes = m.Slice2DSizeBytes = d.Width;
        m.PitchBytes = static_cast<UINT32>(d.Width > UINT32_MAX ? UINT32_MAX : d.Width);
        m.WidthElements = m.WidthPixels = m.PitchPixels = m.PaddedWidthElements = m.PitchBytes;
        m.HeightElements = m.HeightPixels = m.PaddedHeightElements = 1;
        m.DepthOrArraySize = m.PaddedDepthOrArraySize = m.SampleCount = m.SliceDepthElements = 1;
        m.AlignmentBytes = static_cast<UINT32>(kRowAlign);
        L.SizeBytes = align_up(d.Width, kResourceAlign);
        *out = c;
        return S_OK;
    }
    const uint32_t height = d.Dimension == kDimTexture1D ? 1 : (d.Height ? d.Height : 1);
    const uint32_t depth_or_array = d.DepthOrArraySize ? d.DepthOrArraySize : 1;
    uint32_t full = 1;
    for (uint64_t w = d.Width, h = height, z = d.Dimension == kDimTexture3D ? depth_or_array : 1; w > 1 || h > 1 || z > 1;
         w >>= 1, h >>= 1, z >>= 1) {
        ++full;
    }
    uint32_t mips = d.MipLevels ? d.MipLevels : full;
    if (mips > full) mips = full;
    if (mips > kMaxMips) {
        log_rejected(&d, "more than 15 mip levels");
        delete c;
        return E_INVALIDARG;
    }
    const uint32_t samples = d.SampleDesc.Count ? d.SampleDesc.Count : 1;
    c->block_ = fi.block;
    c->slices_ = d.Dimension == kDimTexture3D ? 1 : depth_or_array;
    // UNKNOWN (0) is the suggested swizzle, not linear. Row-major and undefined-swizzle stay
    // linear. A request for SW_64KB_S on one 2D tile gets that layout. Any other requested
    // swizzle mode is computed by addrlib; if addrlib refuses it, the texture is laid out
    // linearly and reported as LINEAR (titles do not expect XGCreateTextureComputer to fail
    // for a mode they ask for). Each such mode is logged once.
    XgResourceDesc chosen = d;
    if (chosen.Layout == 0) chosen.Layout = suggested_layout(chosen);
    const uint32_t width_el = static_cast<uint32_t>((d.Width + fi.block - 1) / fi.block);
    const uint32_t height_el = (height + fi.block - 1) / fi.block;
    Sw64kbS sw{};
    const bool requested = (chosen.Layout & kLayoutSwizzleFlag) && chosen.Layout != kLayoutSwizzleLinear;
    // XG refuses SW_4KB_R_X (0x17) for colour textures (E_INVALIDARG; compared against the GDK's
    // PC xg_xs.dll on 2D colour formats), so a title takes its own fallback.
    if (chosen.Layout == (kLayoutSwizzleFlag | 0x17u) && !fi.stencil) {
        c->Release();
        return E_INVALIDARG;
    }
    const bool single_tile_s = chosen.Layout == (kLayoutSwizzleFlag | kSwizzleMode64KbS) && d.Dimension == kDimTexture2D &&
                               mips == 1 && depth_or_array == 1 && samples == 1 && !fi.stencil &&
                               sw64kb_s_params(fi.bytes, &sw) && width_el <= sw.tile_x && height_el <= sw.tile_y;
    if (requested && !single_tile_s) {
        XgAddrRequest req{};
        req.dimension = d.Dimension;
        req.block = fi.block;
        req.bytes = fi.bytes;
        req.stencil = fi.stencil;
        req.width = d.Width;
        req.height = height;
        req.depth_or_array = depth_or_array;
        req.mips = mips;
        req.samples = samples;
        req.swizzle = chosen.Layout & 0xffu;
        req.alignment = d.Alignment;
        if (xg_addr_compute(req, &c->addr_lay_)) {
            const XgAddrLayout& a = c->addr_lay_;
            c->addr_ = true;
            L.MipLevels = a.mips;
            L.Planes = a.planes;
            L.BaseAlignmentBytes = a.alignment;
            L.SizeBytes = a.size;
            for (uint32_t pi = 0; pi < a.planes; ++pi) {
                const XgAddrPlane& ap = a.plane[pi];
                XgPlaneLayout& p = L.Plane[pi];
                p.Usage = fi.stencil ? (pi == 0 ? kPlaneDepth : kPlaneStencil) : kPlaneDefault;
                p.BytesPerElement = ap.bytes;
                p.StandardMipCount = a.mips;
                p.BaseOffsetBytes = ap.base_offset;
                p.BaseAlignmentBytes = ap.alignment;
                p.SizeBytes = ap.size;
                p.SliceSizeBytes = ap.slice_size;
                for (uint32_t mi = 0; mi < a.mips; ++mi) {
                    const XgAddrMip& am = ap.mip[mi];
                    XgMipLevelLayout& m = p.MipLayout[mi];
                    m.WidthPixels = mip_extent(d.Width, mi);
                    m.HeightPixels = mip_extent(height, mi);
                    m.DepthOrArraySize = d.Dimension == kDimTexture3D ? mip_extent(depth_or_array, mi) : depth_or_array;
                    m.WidthElements = (m.WidthPixels + fi.block - 1) / fi.block;
                    m.HeightElements = (m.HeightPixels + fi.block - 1) / fi.block;
                    m.SampleCount = samples;
                    m.PitchBytes = am.pitch_elements * ap.bytes;
                    m.PitchPixels = am.pitch_pixels;
                    m.PaddedWidthElements = am.pitch_elements;
                    m.PaddedHeightElements = am.height_elements;
                    m.PaddedDepthOrArraySize = am.depth;
                    m.SliceDepthElements = 1;
                    m.AlignmentBytes = static_cast<UINT32>(ap.alignment > 0xffffffffu ? 0xffffffffu : ap.alignment);
                    m.SwizzleMode = a.swizzle;
                    m.Slice2DSizeBytes = am.slice2d;
                    m.SizeBytes = am.size;
                    m.OffsetBytes = ap.base_offset + am.offset;
                }
            }
            *out = c;
            return S_OK;
        }
        log_linear_instead(&chosen);
    }
    if (single_tile_s) {
        c->swizzled_ = true;
        c->sw_ = sw;
        L.MipLevels = 1;
        L.Planes = 1;
        L.BaseAlignmentBytes = d.Alignment > kTileBytes ? d.Alignment : kTileBytes;
        XgPlaneLayout& p = L.Plane[0];
        p.Usage = kPlaneDefault;
        p.BytesPerElement = fi.bytes;
        p.StandardMipCount = 1;
        p.BaseAlignmentBytes = L.BaseAlignmentBytes;
        p.SizeBytes = p.SliceSizeBytes = kTileBytes;
        XgMipLevelLayout& m = p.MipLayout[0];
        m.WidthPixels = static_cast<UINT32>(d.Width);
        m.HeightPixels = height;
        m.WidthElements = width_el;
        m.HeightElements = height_el;
        m.DepthOrArraySize = m.PaddedDepthOrArraySize = m.SampleCount = m.SliceDepthElements = 1;
        m.PitchBytes = sw.tile_x * sw.bytes;
        m.PitchPixels = sw.tile_x * fi.block;
        m.PaddedWidthElements = sw.tile_x;
        m.PaddedHeightElements = sw.tile_y;
        m.AlignmentBytes = static_cast<UINT32>(kTileBytes);
        m.SwizzleMode = kSwizzleMode64KbS;
        m.SizeBytes = m.Slice2DSizeBytes = kTileBytes;
        L.SizeBytes = kTileBytes;
        *out = c;
        return S_OK;
    }
    L.MipLevels = mips;
    L.Planes = fi.stencil ? 2 : 1;
    uint64_t cursor = 0;
    for (uint32_t pi = 0; pi < L.Planes; ++pi) {
        XgPlaneLayout& p = L.Plane[pi];
        p.Usage = fi.stencil ? (pi == 0 ? kPlaneDepth : kPlaneStencil) : kPlaneDefault;
        p.BytesPerElement = fi.stencil && pi == 1 ? 1 : fi.bytes;
        p.StandardMipCount = mips;
        p.MipTailMipCount = 0;
        p.BaseAlignmentBytes = L.BaseAlignmentBytes;
        cursor = align_up(cursor, kResourceAlign);
        p.BaseOffsetBytes = cursor;
        for (uint32_t mi = 0; mi < mips; ++mi) {
            XgMipLevelLayout& m = p.MipLayout[mi];
            m.WidthPixels = mip_extent(d.Width, mi);
            m.HeightPixels = mip_extent(height, mi);
            m.DepthOrArraySize = d.Dimension == kDimTexture3D ? mip_extent(depth_or_array, mi) : depth_or_array;
            m.WidthElements = (m.WidthPixels + fi.block - 1) / fi.block;
            m.HeightElements = (m.HeightPixels + fi.block - 1) / fi.block;
            m.SampleCount = samples;
            m.PitchBytes = static_cast<UINT32>(align_up(static_cast<uint64_t>(m.WidthElements) * samples * p.BytesPerElement, kRowAlign));
            m.PitchPixels = m.PitchBytes / (p.BytesPerElement * samples) * fi.block;
            m.PaddedWidthElements = m.PitchBytes / (p.BytesPerElement * samples);
            m.PaddedHeightElements = m.HeightElements;
            m.PaddedDepthOrArraySize = m.DepthOrArraySize;
            m.SliceDepthElements = 1;
            m.AlignmentBytes = static_cast<UINT32>(kMipAlign);
            m.SwizzleMode = kSwizzleModeLinear;
            m.Slice2DSizeBytes = static_cast<uint64_t>(m.PitchBytes) * m.HeightElements;
            m.SizeBytes = m.Slice2DSizeBytes * m.DepthOrArraySize;
            cursor = align_up(cursor, kMipAlign);
            m.OffsetBytes = cursor;
            cursor += m.SizeBytes;
        }
        p.SizeBytes = cursor - p.BaseOffsetBytes;
        p.SliceSizeBytes = p.MipLayout[0].Slice2DSizeBytes;
    }
    // The linear size itself: 64 KiB rounding is not part of a linear layout. A request for the
    // 64 KB layout with an undefined swizzle keeps a whole number of 64 KiB tiles, since that is
    // what the title asked to allocate.
    L.SizeBytes = d.Layout == kLayout64KbUndefined ? align_up(cursor, kResourceAlign) : cursor;
    *out = c;
    return S_OK;
}

} // namespace

extern "C" {

__declspec(dllexport) HRESULT WINAPI XGCreateTextureComputer(const XgResourceDesc* desc, XGTextureAddressComputer** out) {
    if (!desc || !out) return E_INVALIDARG;
    *out = nullptr;
    const HRESULT hr = LayoutComputer::create(*desc, out);
    if (SUCCEEDED(hr)) {
        static std::atomic<uint64_t> created{0};
        const uint64_t n = ++created;
        if ((n & (n - 1)) == 0) {
            char detail[200];
            std::snprintf(detail, sizeof(detail),
                          "texture computer: dim=%u %llux%u x%u mips=%u format=%u layout=0x%x size=%llu; total created=%llu",
                          desc->Dimension, static_cast<unsigned long long>(desc->Width), desc->Height,
                          desc->DepthOrArraySize, desc->MipLevels, desc->Format, desc->Layout,
                          static_cast<unsigned long long>((*out)->GetResourceSizeBytes()), static_cast<unsigned long long>(n));
            bx_log_emit(BX_LOG_INFO, "xg_xs", "texture_computer", detail);
        }
    }
    return hr;
}

__declspec(dllexport) HRESULT WINAPI XGSuggestSwizzleMode(const XgResourceDesc* desc, uint32_t, uint32_t* layout) {
    if (!desc || !layout) return E_INVALIDARG;
    // Colour textures: SW_4KB_S (0x105). A format with a stencil plane: SW_64KB_Z (0x108).
    // Buffers and any other dimension: LINEAR. UNKNOWN on a texture selects this same layout.
    *layout = suggested_layout(*desc);
    return S_OK;
}

struct XgTexture2DDesc {
    UINT Width;
    UINT Height;
    UINT MipLevels;
    UINT ArraySize;
    uint32_t Format;
    XgSampleDesc SampleDesc;
    uint32_t Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    uint32_t SwizzleMode;
    UINT Pitch;
};

/* Not exported: abi/defs/xg_xs.def lists only the two functions titles import. An [ABI] change
   would publish these. XGEnableExclusiveLocking records the caller's request; addrlib calls are
   serialized regardless. XGComputeTexture2DLayout is the 2D-desc form of the computer. */
extern "C" void XGEnableExclusiveLocking(BOOL locks_enabled) {
    xg_addr_set_exclusive_locking(locks_enabled != FALSE);
}

extern "C" HRESULT XGComputeTexture2DLayout(const XgTexture2DDesc* desc, XgResourceLayout* layout) {
    if (!desc || !layout || desc->Width == 0) return E_INVALIDARG;
    XgResourceDesc d{};
    d.Dimension = kDimTexture2D;
    d.Width = desc->Width;
    d.Height = desc->Height ? desc->Height : 1;
    d.DepthOrArraySize = desc->ArraySize ? static_cast<UINT16>(desc->ArraySize) : 1;
    d.MipLevels = static_cast<UINT16>(desc->MipLevels);
    d.Format = desc->Format;
    d.SampleDesc = desc->SampleDesc;
    d.MiscFlags = desc->MiscFlags;
    d.Layout = desc->SwizzleMode ? (kLayoutSwizzleFlag | desc->SwizzleMode) : kLayoutSwizzleLinear;
    XGTextureAddressComputer* computer = nullptr;
    const HRESULT hr = LayoutComputer::create(d, &computer);
    if (FAILED(hr) || !computer) return hr;
    const HRESULT got = computer->GetResourceLayout(layout);
    computer->Release();
    return got;
}

} // extern "C"
