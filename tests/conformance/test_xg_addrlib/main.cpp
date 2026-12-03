// Swizzle modes computed by the vendored AMD addrlib (#756). Expectations are properties of a
// tiled layout and a copy round trip of data this test writes. Nothing here is a captured
// output of another library.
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
        std::printf("FAIL: test_xg_addrlib: %s\n", what);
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
static_assert(sizeof(XgResourceLayout) == 6976, "XG_RESOURCE_LAYOUT");
static_assert(offsetof(XgPlaneLayout, BytesPerElement) == 40, "plane element size");
static_assert(offsetof(XgMipLevelLayout, SwizzleMode) == 72, "mip swizzle");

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
};

using CreateFn = HRESULT(WINAPI*)(const XgResourceDesc*, Computer**);

XgResourceDesc tex(uint32_t format, uint64_t w, uint32_t h, uint16_t mips, uint32_t mode) {
    XgResourceDesc d{};
    d.Dimension = 3;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = mips;
    d.Format = format;
    d.SampleCount = 1;
    d.Layout = 0x100u | mode;
    return d;
}

bool round_trip(Computer* c, uint32_t sub, uint32_t w_el, uint32_t h_el, uint32_t bytes, uint32_t row_pitch) {
    std::vector<uint8_t> src(static_cast<size_t>(h_el) * row_pitch), back(src.size()), mem(c->GetResourceSizeBytes());
    for (uint32_t i = 0; i < src.size(); ++i) src[i] = static_cast<uint8_t>(i * 17u + sub);
    if (c->CopyIntoSubresource(mem.data(), 0, sub, src.data(), row_pitch, row_pitch * h_el) != S_OK) return false;
    if (c->CopyFromSubresource(back.data(), 0, sub, 0, mem.data(), row_pitch, row_pitch * h_el) != S_OK) return false;
    for (uint32_t y = 0; y < h_el; ++y) {
        if (std::memcmp(back.data() + static_cast<size_t>(y) * row_pitch, src.data() + static_cast<size_t>(y) * row_pitch,
                        static_cast<size_t>(w_el) * bytes) != 0) {
            return false;
        }
    }
    return true;
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    HMODULE xg = LoadLibraryA("xg_xs.dll");
    auto create = xg ? reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(xg, "XGCreateTextureComputer")))
                     : nullptr;
    if (!create) {
        std::printf("FAIL: test_xg_addrlib: xg_xs.dll not loaded\n");
        return 1;
    }

    auto sx = tex(DXGI_FORMAT_R8G8B8A8_UNORM, 256, 128, 1, 25);
    Computer* c = nullptr;
    check(create(&sx, &c) == S_OK && c, "64KB_S_X created");
    if (c) {
        const uint64_t size = c->GetResourceSizeBytes();
        check(size % 65536 == 0 && size >= 65536 && c->GetResourceBaseAlignmentBytes() >= 65536, "64KB_S_X size and alignment");
        UINT32 plane = 9, mip = 9, y = 9, z = 9, sample = 9;
        UINT64 x = 9;
        const uint64_t off = c->GetTexelElementOffsetBytes(0, 0, 3, 5, 0, 0, nullptr);
        check(off < size && off % 4 == 0, "64KB_S_X texel offset is inside the resource and 4-byte aligned");
        check(c->GetTexelCoordinate(off, &plane, &mip, &x, &y, &z, &sample) == S_OK && plane == 0 && mip == 0 && x == 3 &&
                  y == 5 && z == 0,
              "64KB_S_X coordinate inverse");
        check(round_trip(c, 0, 256, 128, 4, 1024), "64KB_S_X copy round trip");
        c->Release();
    }

    auto mips = tex(DXGI_FORMAT_R8G8B8A8_UNORM, 128, 64, 3, 25);
    c = nullptr;
    check(create(&mips, &c) == S_OK && c, "64KB_S_X mip chain created");
    if (c) {
        const uint64_t a = c->GetMipLevelOffsetBytes(0, 0);
        const uint64_t b = c->GetMipLevelOffsetBytes(0, 1);
        const uint64_t e = c->GetMipLevelOffsetBytes(0, 2);
        check(a != b && b != e && e < c->GetResourceSizeBytes(), "mip offsets differ and stay inside the resource");
        check(round_trip(c, 1, 64, 32, 4, 256), "mip 1 copy round trip");
        c->Release();
    }

    auto arr = tex(DXGI_FORMAT_R8_UNORM, 64, 64, 1, 9);
    arr.DepthOrArraySize = 2;
    c = nullptr;
    check(create(&arr, &c) == S_OK && c, "64KB_S array created");
    if (c) {
        std::vector<uint8_t> slice0(64 * 64, 0x11), slice1(64 * 64, 0x22), back0(64 * 64), back1(64 * 64);
        std::vector<uint8_t> mem(c->GetResourceSizeBytes());
        check(c->CopyIntoSubresource(mem.data(), 0, 0, slice0.data(), 64, 64 * 64) == S_OK &&
                  c->CopyIntoSubresource(mem.data(), 0, 1, slice1.data(), 64, 64 * 64) == S_OK,
              "array copies accepted");
        check(c->CopyFromSubresource(back0.data(), 0, 0, 0, mem.data(), 64, 64 * 64) == S_OK && back0 == slice0,
              "array slice 0 round trip");
        check(c->CopyFromSubresource(back1.data(), 0, 1, 0, mem.data(), 64, 64 * 64) == S_OK && back1 == slice1,
              "array slice 1 round trip");
        c->Release();
    }

    auto bc = tex(DXGI_FORMAT_BC1_UNORM, 64, 64, 1, 25);
    c = nullptr;
    check(create(&bc, &c) == S_OK && c, "BC1 64KB_S_X created");
    if (c) {
        const uint64_t base = c->GetTexelElementOffsetBytes(0, 0, 4, 8, 0, 0, nullptr);
        bool shared = true;
        for (uint32_t t = 0; t < 16; ++t) {
            if (c->GetTexelElementOffsetBytes(0, 0, 4 + t % 4, 8 + t / 4, 0, 0, nullptr) != base) shared = false;
        }
        check(shared && base % 8 == 0, "BC1 texels of one block share an 8-byte-aligned offset");
        c->Release();
    }

    // Block-compressed sizes count 4x4 blocks, not pixels (#765 review). Expected values from the
    // block math: 128x128 BC1 is 32x32 blocks of 8 bytes = 8,192 bytes, one 4 KB-tile's worth twice;
    // in 4KB_S that is exactly 8,192. 64x64 BC1 is 16x16 blocks = 2,048 bytes, inside one 4 KB tile.
    // 128x128 BC7 is 32x32 blocks of 16 bytes = 16,384 bytes.
    struct BcCase { uint32_t format; uint64_t w; uint32_t h; uint32_t mode; uint64_t size; const char* what; };
    const BcCase bc_cases[] = {
        {DXGI_FORMAT_BC1_UNORM, 128, 128, 5, 8192, "128x128 BC1 4KB_S = 8,192 bytes"},
        {DXGI_FORMAT_BC1_UNORM, 64, 64, 5, 4096, "64x64 BC1 4KB_S = one 4 KB tile"},
        {DXGI_FORMAT_BC7_UNORM, 128, 128, 5, 16384, "128x128 BC7 4KB_S = 16,384 bytes"},
        {DXGI_FORMAT_BC1_UNORM, 256, 256, 9, 65536, "256x256 BC1 64KB_S = one 64 KB tile"},
    };
    for (const BcCase& k : bc_cases) {
        auto d = tex(k.format, k.w, k.h, 1, k.mode);
        c = nullptr;
        const HRESULT hr = create(&d, &c);
        char what[128];
        std::snprintf(what, sizeof(what), "%s (got %llu)", k.what, c ? static_cast<unsigned long long>(c->GetResourceSizeBytes()) : 0ull);
        check(hr == S_OK && c && c->GetResourceSizeBytes() == k.size, what);
        if (c) c->Release();
    }

    // Linear layout is the linear size. Rows stay aligned to 256 bytes; the resource is not
    // rounded up to 64 KiB. 8x8 RGBA8 is 256-byte rows times 8 = 2,048, where a 64 KiB pad
    // would be 65,536. 300x100 RGBA8 is 1,280-byte rows (1,200 rounded up to 256) times 100
    // = 128,000, where a 64 KiB pad would be 131,072.
    struct LinearCase { uint64_t w; uint32_t h; uint64_t size; const char* what; };
    const LinearCase linear_cases[] = {
        {8, 8, 2048, "8x8 RGBA8 linear = 2,048 bytes"},
        {300, 100, 128000, "300x100 RGBA8 linear = 128,000 bytes"},
    };
    for (const LinearCase& k : linear_cases) {
        XgResourceDesc d{};
        d.Dimension = 3;
        d.Width = k.w;
        d.Height = k.h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleCount = 1;
        d.Layout = 0x100;
        c = nullptr;
        XgResourceLayout L{};
        const HRESULT hr = create(&d, &c);
        char what[160];
        std::snprintf(what, sizeof(what), "%s (got %llu)", k.what,
                      c ? static_cast<unsigned long long>(c->GetResourceSizeBytes()) : 0ull);
        const bool layout_ok = c && c->GetResourceLayout(&L) == S_OK && L.SizeBytes == k.size &&
                               L.Plane[0].MipLayout[0].SwizzleMode == 0 && L.Planes == 1;
        check(hr == S_OK && c && c->GetResourceSizeBytes() == k.size && layout_ok, what);
        if (c) c->Release();
    }

    // Layout 2 (64 KB, undefined swizzle) keeps whole 64 KiB tiles: 8x8 RGBA8 is 2,048 bytes of
    // linear data but the request is for a 64 KB layout, so the size is 65,536.
    {
        XgResourceDesc d{};
        d.Dimension = 3;
        d.Width = 8;
        d.Height = 8;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleCount = 1;
        d.Layout = 2;
        c = nullptr;
        const HRESULT hr = create(&d, &c);
        check(hr == S_OK && c && c->GetResourceSizeBytes() == 65536, "8x8 RGBA8 layout 2 = 65,536 bytes");
        if (c) c->Release();
    }

    // UNKNOWN (0) on a 2D colour texture is SW_4KB_S. 8x8 RGBA8 fits in one 4 KiB tile
    // (32x32 texels of 4 bytes), so the size is 4,096 and the reported mode is 5.
    // The linear size of the same texture is 2,048, so this is not the linear layout.
    {
        XgResourceDesc d{};
        d.Dimension = 3;
        d.Width = 8;
        d.Height = 8;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleCount = 1;
        d.Layout = 0;
        c = nullptr;
        XgResourceLayout L{};
        const HRESULT hr = create(&d, &c);
        char what[160];
        std::snprintf(what, sizeof(what), "8x8 RGBA8 UNKNOWN is SW_4KB_S, 4,096 bytes (got %llu mode %u)",
                      c ? static_cast<unsigned long long>(c->GetResourceSizeBytes()) : 0ull,
                      (c && c->GetResourceLayout(&L) == S_OK) ? L.Plane[0].MipLayout[0].SwizzleMode : 99u);
        check(hr == S_OK && c && c->GetResourceSizeBytes() == 4096 && c->GetResourceLayout(&L) == S_OK &&
                  L.SizeBytes == 4096 && L.Plane[0].MipLayout[0].SwizzleMode == 5,
              what);
        if (c) c->Release();
    }

    // Console formats. Element sizes are the format's bit width (32, 16 or 8). A 128-wide
    // row of 4-byte elements is 512 bytes, so 8 rows are 4,096. A row of 2-byte or 1-byte
    // elements aligns to 256, so 8 rows are 2,048. 118 is depth plus a stencil plane: the
    // depth plane is 2,048 bytes, the stencil plane starts on the next 64 KiB and is 2,048
    // bytes, and the resource is 67,584 with no further 64 KiB rounding.
    struct FmtCase {
        uint32_t format;
        uint32_t planes;
        uint32_t depth_bytes;
        uint32_t stencil_bytes;
        uint64_t size;
        const char* what;
    };
    const FmtCase fmt_cases[] = {
        {116, 1, 4, 0, 4096, "116 R10G10B10_7E3_A2_FLOAT is 4 bytes"},
        {117, 1, 4, 0, 4096, "117 R10G10B10_6E4_A2_FLOAT is 4 bytes"},
        {118, 2, 2, 1, 67584, "118 D16_UNORM_S8_UINT is a 2-byte depth plane and a 1-byte stencil plane"},
        {119, 1, 2, 0, 2048, "119 R16_UNORM_X8_TYPELESS is 2 bytes"},
        {120, 1, 2, 0, 2048, "120 X16_TYPELESS_G8_UINT is 2 bytes"},
        {189, 1, 4, 0, 4096, "189 R10G10B10_SNORM_A2_UNORM is 4 bytes"},
        {190, 1, 1, 0, 2048, "190 R4G4_UNORM is 1 byte"},
    };
    for (const FmtCase& k : fmt_cases) {
        XgResourceDesc d{};
        d.Dimension = 3;
        d.Width = 128;
        d.Height = 8;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = k.format;
        d.SampleCount = 1;
        d.Layout = 0x100;
        c = nullptr;
        XgResourceLayout L{};
        const HRESULT hr = create(&d, &c);
        const bool got_layout = c && c->GetResourceLayout(&L) == S_OK;
        const bool planes = got_layout && L.Planes == k.planes && L.Plane[0].BytesPerElement == k.depth_bytes &&
                            (k.planes == 1 || L.Plane[1].BytesPerElement == k.stencil_bytes);
        char what[180];
        std::snprintf(what, sizeof(what), "%s (hr=0x%08lx size %llu planes %u bpe %u)", k.what,
                      static_cast<unsigned long>(hr),
                      c ? static_cast<unsigned long long>(c->GetResourceSizeBytes()) : 0ull,
                      got_layout ? L.Planes : 0u, got_layout ? L.Plane[0].BytesPerElement : 0u);
        check(hr == S_OK && c && c->GetResourceSizeBytes() == k.size && planes, what);
        if (c) c->Release();
    }

    // XG refuses SW_4KB_R_X (0x17) for a 2D colour texture.
    auto rx = tex(DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 0x17);
    c = nullptr;
    check(create(&rx, &c) == E_INVALIDARG && !c, "4KB_R_X on a 2D colour texture is refused");

    if (g_failures) {
        std::printf("FAIL: test_xg_addrlib (%d of %d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: test_xg_addrlib (%d checks passed)\n", g_checks);
    return 0;
}
