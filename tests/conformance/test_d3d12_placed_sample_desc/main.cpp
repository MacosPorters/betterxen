/*
 * Conformance test: CreatePlacedResourceX sanitizes unsupported SampleDesc counts and out-of-range
 * SampleDesc.Quality values on 2D textures against the host device's reported multisample support.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreatePlacedResourceX = 44;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                      \
    do {                                                                                      \
        ++g_checks;                                                                           \
        if (!(cond)) {                                                                        \
            ++g_failed;                                                                       \
            std::fprintf(stderr, "FAIL: test_d3d12_placed_sample_desc:%d: ", __LINE__);       \
            std::fprintf(stderr, __VA_ARGS__);                                                \
            std::fprintf(stderr, "\n");                                                       \
        }                                                                                     \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, uint64_t, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_placed_sample_desc: host lacks Xbox-layout device\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "D3D12XboxCreateDevice hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    void* mem = VirtualAlloc(nullptr, 16u * 1024u * 1024u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(mem != nullptr, "VirtualAlloc");
    if (!mem) return 1;

    auto placed = slot<CreatePlacedXFn>(dev, kDevCreatePlacedResourceX);

    // 1. R9G9B9E5_SHAREDEXP with SampleDesc=(1, 1): non-zero quality on a 1-sample texture.
    D3D12_RESOURCE_DESC d1{};
    d1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d1.Width = 256;
    d1.Height = 256;
    d1.DepthOrArraySize = 1;
    d1.MipLevels = 1;
    d1.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    d1.SampleDesc = {1, 1};
    d1.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    void* r1 = nullptr;
    hr = placed(dev, reinterpret_cast<uint64_t>(mem), &d1, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &r1);
    CHECK(SUCCEEDED(hr) && r1 != nullptr, "R9G9B9E5_SHAREDEXP SampleDesc=(1,1) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (r1) slot<ReleaseFn>(r1, kRelease)(r1);

    // 2. R9G9B9E5_SHAREDEXP with SampleDesc=(4, 0): MSAA on a format whose host NumQualityLevels == 0.
    D3D12_RESOURCE_DESC d2 = d1;
    d2.SampleDesc = {4, 0};
    void* r2 = nullptr;
    hr = placed(dev, reinterpret_cast<uint64_t>(mem), &d2, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &r2);
    CHECK(SUCCEEDED(hr) && r2 != nullptr, "R9G9B9E5_SHAREDEXP SampleDesc=(4,0) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (r2) slot<ReleaseFn>(r2, kRelease)(r2);

    // 3. R8G8B8A8_UNORM with SampleDesc=(4, 99): valid 4x MSAA count, out-of-range Xbox quality level.
    D3D12_RESOURCE_DESC d3 = d1;
    d3.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d3.SampleDesc = {4, 99};
    d3.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* r3 = nullptr;
    hr = placed(dev, reinterpret_cast<uint64_t>(mem), &d3, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &r3);
    CHECK(SUCCEEDED(hr) && r3 != nullptr, "R8G8B8A8_UNORM SampleDesc=(4,99) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (r3) slot<ReleaseFn>(r3, kRelease)(r3);

    // 4. R9G9B9E5_SHAREDEXP with ALLOW_RENDER_TARGET: valid on Xbox, backed by R11G11B10_FLOAT on PC D3D12.
    D3D12_RESOURCE_DESC d4 = d1;
    d4.SampleDesc = {1, 0};
    d4.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* r4 = nullptr;
    hr = placed(dev, reinterpret_cast<uint64_t>(mem), &d4, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &r4);
    CHECK(SUCCEEDED(hr) && r4 != nullptr, "R9G9B9E5_SHAREDEXP ALLOW_RENDER_TARGET hr=0x%08lx", static_cast<unsigned long>(hr));
    if (r4) slot<ReleaseFn>(r4, kRelease)(r4);

    // 5. R16_TYPELESS with ALLOW_DEPTH_STENCIL | ALLOW_UNORDERED_ACCESS: Xbox allows both, PC D3D12 forbids UAV on depth.
    D3D12_RESOURCE_DESC d5 = d1;
    d5.Format = DXGI_FORMAT_R16_TYPELESS;
    d5.SampleDesc = {1, 0};
    d5.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* r5 = nullptr;
    hr = placed(dev, reinterpret_cast<uint64_t>(mem), &d5, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &r5);
    CHECK(SUCCEEDED(hr) && r5 != nullptr, "R16_TYPELESS ALLOW_DEPTH_STENCIL|ALLOW_UAV hr=0x%08lx", static_cast<unsigned long>(hr));
    if (r5) slot<ReleaseFn>(r5, kRelease)(r5);

    VirtualFree(mem, 0, MEM_RELEASE);
    slot<ReleaseFn>(dev, kRelease)(dev);

    if (g_failed) {
        std::printf("FAIL: test_d3d12_placed_sample_desc (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_placed_sample_desc (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
