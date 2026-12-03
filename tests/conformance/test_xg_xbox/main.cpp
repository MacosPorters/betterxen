// Conformance test for the XG contract titles call (XGCreateTextureComputer / XGSuggestSwizzleMode
// with XG_RESOURCE_DESC and the 14-method XGTextureAddressComputer). Structure layouts, enum values
// and the method order are derived facts recorded in shims/xg_xs/xg_xbox.cpp; no header text.
//
// Expected values are computed here, not by xg_xs.dll:
//  - Linear layouts follow BetterXen's documented rule (rows aligned to 256 bytes, mips to 512,
//    each plane to 64 KiB). The resource size is the linear size itself, not rounded up to 64 KiB.
//  - SW_64KB_S at 4 bytes per element is checked against Microsoft's public D3D12 standard-swizzle
//    definition, offset = pdep(x * 4, 0xAA8F) | pdep(y, 0x5570), an independent source from the
//    AddrLib tables the shim uses. The 8-byte row has only the AddrLib source, so it is checked for
//    the properties every tile pattern must have (a bijection of aligned slots inside 64 KiB).
#include <windows.h>
#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>


static int g_checks = 0;
static int g_failures = 0;

static void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        std::printf("FAIL: test_xg_xbox: %s\n", what);
        ++g_failures;
    }
}

struct XgResourceDesc {
    uint32_t Dimension;
    UINT64 Alignment;
    UINT64 Width;
    UINT Height;
    UINT16 DepthOrArraySize;
    UINT16 MipLevels;
    uint32_t Format;
    UINT SampleCount;
    UINT SampleQuality;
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
    UINT32 MipTailOffsets;
};
struct XgPlaneLayout {
    uint32_t Usage;
    UINT64 SizeBytes;
    UINT64 SliceSizeBytes;
    UINT64 BaseOffsetBytes;
    UINT64 BaseAlignmentBytes;
    UINT32 BytesPerElement;
    UINT32 StandardMipCount;
    UINT32 MipTailMipCount;
    XgMipLevelLayout MipLayout[15];
};
struct XgResourceLayout {
    UINT64 SizeBytes;
    UINT64 BaseAlignmentBytes;
    UINT32 MipLevels;
    UINT32 Planes;
    XgPlaneLayout Plane[4];
    uint32_t Dimension;
};
static_assert(sizeof(XgResourceDesc) == 56 && offsetof(XgResourceDesc, Alignment) == 8, "XG_RESOURCE_DESC");
static_assert(sizeof(XgMipLevelLayout) == 112, "XG_MIPLEVEL_LAYOUT");
static_assert(sizeof(XgPlaneLayout) == 1736, "XG_PLANE_LAYOUT");
static_assert(sizeof(XgResourceLayout) == 6976, "XG_RESOURCE_LAYOUT");


struct XgPackedMipDesc {
    UINT8 NumStandardMips;
    UINT8 NumPackedMips;
    UINT32 NumTilesForPackedMips;
    UINT32 StartTileIndexInOverallResource;
};
struct XgTileShape {
    UINT32 Width, Height, Depth;
};
struct XgSubresourceTiling {
    UINT32 WidthInTiles;
    UINT16 HeightInTiles;
    UINT16 DepthInTiles;
    UINT32 StartTileIndexInOverallResource;
};
static_assert(sizeof(XgPackedMipDesc) == 12 && sizeof(XgSubresourceTiling) == 12, "tiling structures");

// The interface the DLL implements. It is declared, like the structures it uses, outside the anonymous namespace: with internal
// linkage and no derived class in this file, GCC may treat calls through it as unreachable.
class Computer {
public:
    virtual ULONG AddRef() = 0;
    virtual ULONG Release() = 0;
    virtual HRESULT GetResourceLayout(XgResourceLayout*) = 0;
    virtual UINT64 GetResourceSizeBytes() = 0;
    virtual UINT64 GetResourceBaseAlignmentBytes() = 0;
    virtual UINT64 GetMipLevelOffsetBytes(UINT32 plane, UINT32 mip) = 0;
    virtual UINT64 GetTexelElementOffsetBytes(UINT32 plane, UINT32 mip, UINT64 x, UINT32 y, UINT32 z, UINT32 sample,
                                              UINT32* bit) = 0;
    virtual HRESULT GetTexelCoordinate(UINT64 offset, UINT32* plane, UINT32* mip, UINT64* x, UINT32* y, UINT32* z,
                                       UINT32* sample) = 0;
    virtual HRESULT CopyIntoSubresource(void* base, UINT32 plane, UINT32 sub, const void* linear, UINT32 row_pitch,
                                        UINT32 slice_pitch) = 0;
    virtual HRESULT CopyFromSubresource(void* linear, UINT32 plane, UINT32 sub, UINT32 sample, const void* base,
                                        UINT32 row_pitch, UINT32 slice_pitch) = 0;
    virtual HRESULT GetResourceTiling(UINT32*, XgPackedMipDesc*, XgTileShape*, UINT32*, UINT32, XgSubresourceTiling*) = 0;
    virtual HRESULT GetTextureViewDescriptor(UINT32, void*) = 0;
    virtual bool IsTiledResource() = 0;
    virtual HRESULT GetSwizzlePatternInfo(UINT32, void*) = 0;
};

namespace {

using CreateFn = HRESULT(WINAPI*)(const XgResourceDesc*, Computer**);
using SuggestFn = HRESULT(WINAPI*)(const XgResourceDesc*, uint32_t, uint32_t*);
CreateFn g_create = nullptr;

constexpr uint32_t kTexture2D = 3, kBuffer = 1;
constexpr uint32_t kLayoutLinear = 0x100, kLayout64KbS = 0x109, kLayout64KbD = 0x10a;

XgResourceDesc tex2d(uint32_t format, uint64_t w, uint32_t h, uint16_t mips, uint32_t layout) {
    XgResourceDesc d{};
    d.Dimension = kTexture2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = mips;
    d.Format = format;
    d.SampleCount = 1;
    d.Layout = layout;
    return d;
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

void test_linear_mips() {
    const auto d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 256, 128, 3, kLayoutLinear);
    Computer* c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "linear RGBA8 created");
    if (!c) return;
    XgResourceLayout L{};
    check(c->GetResourceLayout(&L) == S_OK, "linear layout");
    const auto& m = L.Plane[0].MipLayout;
    // mip0 1024-byte rows x 128; mip1 512 x 64 at 131072; mip2 256 x 32 at 163840; end 172032.
    check(L.MipLevels == 3 && L.Planes == 1, "linear mip and plane counts");
    check(m[0].PitchBytes == 1024 && m[0].OffsetBytes == 0 && m[0].SizeBytes == 131072, "mip0");
    check(m[1].PitchBytes == 512 && m[1].OffsetBytes == 131072 && m[1].SizeBytes == 32768, "mip1");
    check(m[2].PitchBytes == 256 && m[2].OffsetBytes == 163840 && m[2].SizeBytes == 8192, "mip2");
    check(m[0].SwizzleMode == 0 && m[2].SwizzleMode == 0, "linear swizzle mode");
    // 131072 + 32768 + 8192. The tail is not rounded up to 64 KiB.
    check(c->GetResourceSizeBytes() == 172032 && L.SizeBytes == 172032, "linear size is the sum of the mips");
    check(c->GetMipLevelOffsetBytes(0, 2) == 163840, "mip offset");
    check(c->GetTexelElementOffsetBytes(0, 1, 5, 3, 0, 0, nullptr) == 131072 + 3 * 512 + 5 * 4, "linear texel offset");
    UINT32 plane = 9, mip = 9, y = 0, z = 9, sample = 9;
    UINT64 x = 0;
    check(c->GetTexelCoordinate(131072 + 3 * 512 + 5 * 4, &plane, &mip, &x, &y, &z, &sample) == S_OK && plane == 0 &&
              mip == 1 && x == 5 && y == 3 && z == 0 && sample == 0,
          "linear coordinate inverse");
    std::vector<uint32_t> src(256 * 128), back(256 * 128);
    for (uint32_t i = 0; i < src.size(); ++i) src[i] = i * 2654435761u;
    std::vector<uint8_t> mem(c->GetResourceSizeBytes());
    check(c->CopyIntoSubresource(mem.data(), 0, 0, src.data(), 1024, 1024 * 128) == S_OK, "linear copy into");
    check(std::memcmp(mem.data() + 7 * 1024, &src[7 * 256], 1024) == 0, "linear copy places row 7");
    check(c->CopyFromSubresource(back.data(), 0, 0, 0, mem.data(), 1024, 1024 * 128) == S_OK && src == back,
          "linear copy round trip");
    c->Release();
}

void test_depth_stencil_bc_buffer() {
    auto d = tex2d(DXGI_FORMAT_D24_UNORM_S8_UINT, 64, 64, 1, 0);
    Computer* c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "D24S8 created");
    if (c) {
        XgResourceLayout L{};
        c->GetResourceLayout(&L);
        // Depth: 256-byte rows x 64 = 16384. The stencil plane starts on the next 64 KiB and is
        // another 16384. The resource is that end (81920), not rounded up to 131072.
        check(L.Planes == 2 && L.Plane[0].BytesPerElement == 4 && L.Plane[1].BytesPerElement == 1, "depth/stencil planes");
        check(L.Plane[0].Usage == 7 && L.Plane[1].Usage == 8, "plane usages depth=7 stencil=8");
        check(L.Plane[1].BaseOffsetBytes == 65536 && L.Plane[1].MipLayout[0].OffsetBytes == 65536, "stencil plane offset");
        check(L.Plane[0].SizeBytes == 16384 && L.Plane[1].SizeBytes == 16384 && L.SizeBytes == 81920,
              "depth/stencil size is the linear planes, not rounded to 64 KiB");
        c->Release();
    }
    d = tex2d(DXGI_FORMAT_BC1_UNORM, 64, 64, 1, kLayoutLinear);
    c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "BC1 created");
    if (c) {
        // 16x16 blocks of 8 bytes: 128-byte rows padded to 256. Texel (8, 4) is block (2, 1).
        check(c->GetTexelElementOffsetBytes(0, 0, 8, 4, 0, 0, nullptr) == 256 + 16, "BC1 texel offset");
        c->Release();
    }
    XgResourceDesc b{};
    b.Dimension = kBuffer;
    b.Width = 1000;
    b.SampleCount = 1;
    c = nullptr;
    check(g_create(&b, &c) == S_OK && c && c->GetResourceSizeBytes() == 65536, "buffer rounded to 64 KiB");
    if (c) c->Release();
}

void test_64kb_s_32bpp() {
    const auto d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128, 1, kLayout64KbS);
    Computer* c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "64KB_S RGBA8 one tile created");
    if (!c) return;
    XgResourceLayout L{};
    c->GetResourceLayout(&L);
    check(L.Plane[0].MipLayout[0].SwizzleMode == 9, "64KB_S reported as swizzle mode 9");
    check(c->GetResourceSizeBytes() == 65536 && c->GetResourceBaseAlignmentBytes() >= 65536, "64KB_S one tile");
    bool all = true, inverse = true;
    for (uint32_t y = 0; y < 128; ++y) {
        for (uint32_t x = 0; x < 128; ++x) {
            const uint64_t want = pdep(x * 4, 0xAA8F) | pdep(y, 0x5570);
            if (c->GetTexelElementOffsetBytes(0, 0, x, y, 0, 0, nullptr) != want) all = false;
            UINT64 gx = 0;
            UINT32 gy = 0;
            if (c->GetTexelCoordinate(want, nullptr, nullptr, &gx, &gy, nullptr, nullptr) != S_OK || gx != x || gy != y) {
                inverse = false;
            }
        }
    }
    check(all, "64KB_S 32bpp offsets equal the D3D12 standard swizzle");
    check(inverse, "64KB_S coordinate inverse");
    std::vector<uint32_t> src(128 * 128), back(128 * 128);
    for (uint32_t y = 0; y < 128; ++y)
        for (uint32_t x = 0; x < 128; ++x) src[y * 128 + x] = y << 16 | x;
    std::vector<uint8_t> tile(65536);
    check(c->CopyIntoSubresource(tile.data(), 0, 0, src.data(), 512, 512 * 128) == S_OK, "64KB_S copy into");
    uint32_t at = 0;
    std::memcpy(&at, tile.data() + (pdep(37 * 4, 0xAA8F) | pdep(91, 0x5570)), 4);
    check(at == (91u << 16 | 37u), "64KB_S copy places texel (37, 91)");
    check(c->CopyFromSubresource(back.data(), 0, 0, 0, tile.data(), 512, 512 * 128) == S_OK && src == back,
          "64KB_S copy round trip");
    c->Release();
}

void test_64kb_s_bc1() {
    // 512x256 texels = 128x64 blocks of 8 bytes: exactly one tile.
    const auto d = tex2d(DXGI_FORMAT_BC1_UNORM, 512, 256, 1, kLayout64KbS);
    Computer* c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "64KB_S BC1 one tile created");
    if (!c) return;
    std::vector<bool> used(65536 / 8, false);
    bool ok = true;
    for (uint32_t by = 0; by < 64; ++by) {
        for (uint32_t bx = 0; bx < 128; ++bx) {
            const uint64_t off = c->GetTexelElementOffsetBytes(0, 0, bx * 4, by * 4, 0, 0, nullptr);
            if (off >= 65536 || off % 8 || used[off / 8]) ok = false;
            else used[off / 8] = true;
        }
    }
    check(ok, "64KB_S BC1 offsets are a bijection of aligned 8-byte slots in the tile");
    // A BC block is one element: all 16 texels of a block share its byte offset.
    bool shared = true;
    for (uint32_t b = 0; b < 4; ++b) {
        const uint32_t bx = 17 * b + 3, by = 11 * b + 5;
        const uint64_t base = c->GetTexelElementOffsetBytes(0, 0, bx * 4, by * 4, 0, 0, nullptr);
        for (uint32_t t = 0; t < 16; ++t) {
            if (c->GetTexelElementOffsetBytes(0, 0, bx * 4 + t % 4, by * 4 + t / 4, 0, 0, nullptr) != base) shared = false;
        }
    }
    check(shared, "64KB_S BC1 texels of one block share the block's offset");
    c->Release();
}

void test_64kb_s_128bpp() {
    // 64x64 elements of 16 bytes: exactly one tile.
    const auto d = tex2d(DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 64, 1, kLayout64KbS);
    Computer* c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "64KB_S 128bpp one tile created");
    if (!c) return;
    std::vector<bool> used(65536 / 16, false);
    bool ok = true;
    for (uint32_t y = 0; y < 64; ++y) {
        for (uint32_t x = 0; x < 64; ++x) {
            const uint64_t off = c->GetTexelElementOffsetBytes(0, 0, x, y, 0, 0, nullptr);
            if (off >= 65536 || off % 16 || used[off / 16]) ok = false;
            else used[off / 16] = true;
        }
    }
    check(ok, "64KB_S 128bpp offsets are a bijection of aligned 16-byte slots in the tile");
    c->Release();
}

// A requested swizzle mode is reported as that mode, and the resource is a multiple of 64 KiB.
// The numbers come from the mode the caller asked for and from the tile size, not from a library dump.
bool reports_swizzle(const XgResourceDesc& d, uint32_t mode) {
    Computer* c = nullptr;
    if (g_create(&d, &c) != S_OK || !c) return false;
    XgResourceLayout L{};
    const bool ok = c->GetResourceLayout(&L) == S_OK && L.Plane[0].MipLayout[0].SwizzleMode == mode &&
                    c->GetResourceSizeBytes() % 65536 == 0 && c->GetResourceBaseAlignmentBytes() >= 65536 &&
                    c->GetResourceSizeBytes() >= 65536;
    c->Release();
    return ok;
}

void test_refusals_and_suggest(SuggestFn suggest) {
    Computer* c = nullptr;
    auto d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 256, 256, 1, kLayout64KbS);
    check(reports_swizzle(d, 9), "64KB_S beyond one tile stays swizzle mode 9 and a 64 KiB multiple");
    d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 2, kLayout64KbS);
    check(reports_swizzle(d, 9), "64KB_S with two mips stays swizzle mode 9");
    d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, kLayout64KbD);
    check(reports_swizzle(d, 10), "64KB_D is reported as swizzle mode 10");
    d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 2);   // 64 KB, undefined swizzle: XG chooses
    check(g_create(&d, &c) == S_OK && c, "undefined-swizzle request accepted");
    if (c) {
        XgResourceLayout L{};
        c->GetResourceLayout(&L);
        check(L.Plane[0].MipLayout[0].SwizzleMode == 0, "undefined-swizzle request laid out linearly");
        c->Release();
        c = nullptr;
    }
    check(g_create(nullptr, &c) == E_INVALIDARG && g_create(&d, nullptr) == E_INVALIDARG, "null arguments");
    uint32_t layout = 0;
    // The GDK's XG suggests SW_4KB_S (0x105) for 2D colour textures (measured, #790).
    check(suggest && suggest(&d, 0, &layout) == S_OK && layout == 0x105u,
          "a 2D colour texture is suggested as 4KB_S, as the GDK's XG suggests");
}

}  // namespace

// GetResourceTiling against the public D3D12 standard tile shapes, with BetterXen's linear mip
// sizes for the packed tail. All expected numbers are worked out here by hand.
bool tiling_is(const XgSubresourceTiling& t, UINT32 w, UINT16 h, UINT16 d, UINT32 start) {
    return t.WidthInTiles == w && t.HeightInTiles == h && t.DepthInTiles == d && t.StartTileIndexInOverallResource == start;
}

void test_tiling_limits_and_methods() {
    // 2D RGBA8 1024x1024, 11 mips, 2 slices: 128x128 tiles. Mips 0-3 are standard
    // (8x8 + 4x4 + 2x2 + 1x1 = 85 tiles); mips 4-10 pack into one 64 KiB tile per slice
    // (pitches 256 bytes: 16384 + 8192 + 4096 + 2048 + 1024 + 512 + 256 = 32512 bytes).
    auto d = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 1024, 1024, 11, kLayoutLinear);
    d.DepthOrArraySize = 2;
    Computer* c = nullptr;
    check(g_create(&d, &c) == S_OK && c, "2D array for tiling created");
    if (c) {
        UINT32 total = 0, count = 22;
        XgPackedMipDesc packed{};
        XgTileShape shape{};
        XgSubresourceTiling t[22]{};
        check(c->GetResourceTiling(&total, &packed, &shape, &count, 0, t) == S_OK, "GetResourceTiling 2D");
        check(total == 172 && count == 22, "2D: 86 tiles per slice, 172 in all, 22 subresources");
        check(shape.Width == 128 && shape.Height == 128 && shape.Depth == 1, "2D RGBA8 tile shape 128x128x1");
        check(packed.NumStandardMips == 4 && packed.NumPackedMips == 7 && packed.NumTilesForPackedMips == 1 &&
                  packed.StartTileIndexInOverallResource == 85,
              "2D packed mips: 4 standard, 7 packed into 1 tile starting at 85");
        check(tiling_is(t[0], 8, 8, 1, 0) && tiling_is(t[1], 4, 4, 1, 64) && tiling_is(t[2], 2, 2, 1, 80) &&
                  tiling_is(t[3], 1, 1, 1, 84),
              "2D standard mip tilings of slice 0");
        check(tiling_is(t[4], 0, 0, 0, 0xFFFFFFFFu) && tiling_is(t[10], 0, 0, 0, 0xFFFFFFFFu),
              "2D packed mips have no tiling of their own");
        check(tiling_is(t[11], 8, 8, 1, 86) && tiling_is(t[14], 1, 1, 1, 170), "2D slice 1 starts after slice 0's 86 tiles");
        check(c->AddRef() == 2 && c->Release() == 1, "AddRef and Release count references");
        check(!c->IsTiledResource(), "a linear layout is not a tiled resource");
        unsigned char scratch[256]{};
        check(c->GetTextureViewDescriptor(0, scratch) == E_NOTIMPL && c->GetSwizzlePatternInfo(0, scratch) == E_NOTIMPL,
              "unimplemented methods report E_NOTIMPL (and are logged)");
        c->Release();
    }

    // 3D R8 256x256x64, 2 mips: 64x32x32 tiles. Mip 0: 4x8x2 = 64 tiles; mip 1 (128x128x32): 2x4x1 = 8.
    XgResourceDesc v = tex2d(DXGI_FORMAT_R8_UNORM, 256, 256, 2, kLayoutLinear);
    v.Dimension = 4;   // XG_RESOURCE_DIMENSION_TEXTURE3D
    v.DepthOrArraySize = 64;
    c = nullptr;
    check(g_create(&v, &c) == S_OK && c, "3D texture created");
    if (c) {
        UINT32 total = 0, count = 2;
        XgPackedMipDesc packed{};
        XgTileShape shape{};
        XgSubresourceTiling t[2]{};
        check(c->GetResourceTiling(&total, &packed, &shape, &count, 0, t) == S_OK, "GetResourceTiling 3D");
        check(shape.Width == 64 && shape.Height == 32 && shape.Depth == 32, "3D one-byte tile shape 64x32x32");
        check(total == 72 && packed.NumStandardMips == 2 && packed.NumPackedMips == 0, "3D: 72 tiles, no packed mips");
        check(tiling_is(t[0], 4, 8, 2, 0) && tiling_is(t[1], 2, 4, 1, 64), "3D mip tilings count depth tiles");
        std::vector<uint8_t> tiled(1 << 20), linear(1 << 20);
        check(c->CopyIntoSubresource(tiled.data(), 0, 2, linear.data(), 256, 65536) == E_INVALIDARG &&
                  c->CopyFromSubresource(linear.data(), 0, 2, 0, tiled.data(), 256, 65536) == E_INVALIDARG,
              "3D subresource past the mip count is refused, not aliased onto mip 0");
        c->Release();
    }

    // 1D RGBA8 16384 wide: one 64 KiB row of 16384 elements is one tile.
    XgResourceDesc line = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 16384, 1, 1, kLayoutLinear);
    line.Dimension = 2;   // XG_RESOURCE_DIMENSION_TEXTURE1D
    c = nullptr;
    check(g_create(&line, &c) == S_OK && c, "1D texture created");
    if (c) {
        UINT32 total = 0;
        XgTileShape shape{};
        check(c->GetResourceTiling(&total, nullptr, &shape, nullptr, 0, nullptr) == S_OK && total == 1 &&
                  shape.Width == 16384 && shape.Height == 1 && shape.Depth == 1,
              "1D RGBA8: one 16384x1x1 tile");
        c->Release();
    }

    // The public D3D12 limits: 16384 for 1D/2D, 2048 for 3D and array sizes.
    auto refused = [](XgResourceDesc desc) {
        Computer* r = nullptr;
        const bool no = g_create(&desc, &r) == E_INVALIDARG && !r;
        if (r) r->Release();
        return no;
    };
    check(refused(tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 16385, 16, 1, kLayoutLinear)), "2D width 16385 refused");
    check(refused(tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 1ull << 32, 16, 1, kLayoutLinear)), "2D width 2^32 refused, not truncated");
    XgResourceDesc deep = v;
    deep.DepthOrArraySize = 2049;
    check(refused(deep), "3D depth 2049 refused");
    XgResourceDesc arr = tex2d(DXGI_FORMAT_R8G8B8A8_UNORM, 16, 16, 1, kLayoutLinear);
    arr.DepthOrArraySize = 2049;
    check(refused(arr), "array size 2049 refused");
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    HMODULE xg = LoadLibraryA("xg_xs.dll");
    if (!xg) {
        std::printf("FAIL: test_xg_xbox: xg_xs.dll not loaded\n");
        return 1;
    }
    g_create = reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(xg, "XGCreateTextureComputer")));
    const auto suggest = reinterpret_cast<SuggestFn>(reinterpret_cast<void*>(GetProcAddress(xg, "XGSuggestSwizzleMode")));
    if (!g_create) {
        std::printf("FAIL: test_xg_xbox: XGCreateTextureComputer missing\n");
        return 1;
    }
    test_linear_mips();
    test_depth_stencil_bc_buffer();
    test_64kb_s_32bpp();
    test_64kb_s_bc1();
    test_64kb_s_128bpp();
    test_tiling_limits_and_methods();
    test_refusals_and_suggest(suggest);
    if (g_failures) {
        std::printf("FAIL: test_xg_xbox: %d of %d checks failed\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: test_xg_xbox (%d checks: linear mips, depth/stencil planes, BC1, buffer, tiling, limits, SW_64KB_S vs D3D12 "
                "standard swizzle, requested swizzle modes)\n",
                g_checks);
    return 0;
}
