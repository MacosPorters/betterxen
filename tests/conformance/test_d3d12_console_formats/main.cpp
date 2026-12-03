/*
 * Conformance test: console-only DXGI formats and console-only view combinations must not reach
 * the host Direct3D 12 implementation.
 *
 * Contract (Xbox Series GDK d3d12_xs.h): DXGI_FORMAT has values the PC enumeration lacks:
 *   116 R10G10B10_7E3_A2_FLOAT, 117 R10G10B10_6E4_A2_FLOAT, 118 D16_UNORM_S8_UINT,
 *   119 R16_UNORM_X8_TYPELESS, 120 X16_TYPELESS_G8_UINT, 189 R10G10B10_SNORM_A2_UNORM,
 *   190 R4G4_UNORM.
 * A title built for the console passes them to resource, allocation-info and view calls, and
 * creates unordered-access views on depth-stencil textures (the console allows
 * ALLOW_DEPTH_STENCIL together with ALLOW_UNORDERED_ACCESS; PC Direct3D 12 does not).
 *
 * On a host that does not know them (D3DMetal), either makes Metal abort the process, so the
 * failure mode of this test without the fix is that the process dies at the first such call and
 * the runner sees a non-zero exit with no PASS line.
 *
 * Every call goes through the Xbox-layout function table of an Xbox-layout device (ADR 0009).
 * Slots: 2 Release; device 14 CreateDescriptorHeap, 18 CreateShaderResourceView,
 * 19 CreateUnorderedAccessView, 21 CreateDepthStencilView, 25 GetResourceAllocationInfo,
 * 27 CreateCommittedResource, 95 GetResourceAllocationInfo1, 108 GetResourceAllocationInfo2;
 * resource 10 GetDesc; descriptor heap 9 GetCPUDescriptorHandleForHeapStart.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateDescriptorHeap = 14, kDevCreateShaderResourceView = 18, kDevCreateUnorderedAccessView = 19;
constexpr int kDevCreateDepthStencilView = 21, kDevGetResourceAllocationInfo = 25, kDevCreateCommittedResource = 27;
constexpr int kDevGetResourceAllocationInfo1 = 95, kDevGetResourceAllocationInfo2 = 108;
constexpr int kResGetDesc = 10, kHeapGetCpuStart = 9;

// Console-only formats, by number: the PC <dxgiformat.h> has no names for them.
constexpr DXGI_FORMAT kD16_UNORM_S8_UINT = static_cast<DXGI_FORMAT>(118);
constexpr DXGI_FORMAT kR16_UNORM_X8_TYPELESS = static_cast<DXGI_FORMAT>(119);
constexpr DXGI_FORMAT kX16_TYPELESS_G8_UINT = static_cast<DXGI_FORMAT>(120);

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            ++g_failed;                                                                   \
            std::fprintf(stderr, "FAIL: test_d3d12_console_formats:%d: ", __LINE__);      \
            std::fprintf(stderr, __VA_ARGS__);                                            \
            std::fprintf(stderr, "\n");                                                   \
        }                                                                                 \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using AllocationInfoFn = D3D12_RESOURCE_ALLOCATION_INFO(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_RESOURCE_DESC*);
using AllocationInfo1Fn = D3D12_RESOURCE_ALLOCATION_INFO(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_RESOURCE_DESC*,
                                                                             D3D12_RESOURCE_ALLOCATION_INFO1*);
using AllocationInfo2Fn = D3D12_RESOURCE_ALLOCATION_INFO(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_RESOURCE_DESC1*,
                                                                             D3D12_RESOURCE_ALLOCATION_INFO1*);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using GetDescFn = void(STDMETHODCALLTYPE*)(void*, D3D12_RESOURCE_DESC*);
using CreateSrvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateUavFn = void(STDMETHODCALLTYPE*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateDsvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);

D3D12_RESOURCE_DESC texture(DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 256;
    desc.Height = 256;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    return desc;
}

std::string read_log() {
    char path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return {};
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0) text.append(buffer, got);
        std::fclose(f);
    }
    return text;
}

// bx_log_emit writes one object per line, with the event immediately before the detail:
// "event":"unimpl_api","detail":"<dll>!<symbol>". A stub_caller line repeats the symbol and must not count.
size_t count_of(const std::string& text, const char* stub) {
    const std::string needle = std::string("\"event\":\"unimpl_api\",\"detail\":\"d3d12_xs.dll!") + stub + "\"";
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size())) ++n;
    return n;
}

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_formats: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;
    const size_t stubs_before = count_of(read_log(), "CreateUnorderedAccessView(depth-stencil resource)");

    // 1. Allocation info for a console-only format. The host's answer for the PC format the shim
    //    documents as its substitute (R32G8X24_TYPELESS for a D16_UNORM_S8_UINT texture) is the
    //    expected value, asked for directly so the expectation does not pass through the
    //    translation under test.
    const D3D12_RESOURCE_FLAGS depth = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    const D3D12_RESOURCE_DESC console_depth = texture(kD16_UNORM_S8_UINT, depth);
    const D3D12_RESOURCE_DESC pc_depth = texture(DXGI_FORMAT_R32G8X24_TYPELESS, depth);
    const D3D12_RESOURCE_ALLOCATION_INFO want = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &pc_depth);
    CHECK(want.SizeInBytes != 0 && want.SizeInBytes != UINT64_MAX, "control: host sizes a PC depth texture (size=%llu)",
          static_cast<unsigned long long>(want.SizeInBytes));
    D3D12_RESOURCE_ALLOCATION_INFO got = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &console_depth);
    CHECK(got.SizeInBytes == want.SizeInBytes && got.Alignment == want.Alignment,
          "GetResourceAllocationInfo(format 118): size=%llu alignment=%llu, want %llu/%llu",
          static_cast<unsigned long long>(got.SizeInBytes), static_cast<unsigned long long>(got.Alignment),
          static_cast<unsigned long long>(want.SizeInBytes), static_cast<unsigned long long>(want.Alignment));

    D3D12_RESOURCE_ALLOCATION_INFO1 each{};
    got = slot<AllocationInfo1Fn>(dev, kDevGetResourceAllocationInfo1)(dev, 0, 1, &console_depth, &each);
    CHECK(got.SizeInBytes == want.SizeInBytes, "GetResourceAllocationInfo1(format 118): size=%llu, want %llu",
          static_cast<unsigned long long>(got.SizeInBytes), static_cast<unsigned long long>(want.SizeInBytes));

    D3D12_RESOURCE_DESC1 console_depth1{};
    std::memcpy(&console_depth1, &console_depth, sizeof(console_depth));   // DESC1 is DESC plus a trailing region
    got = slot<AllocationInfo2Fn>(dev, kDevGetResourceAllocationInfo2)(dev, 0, 1, &console_depth1, &each);
    CHECK(got.SizeInBytes == want.SizeInBytes, "GetResourceAllocationInfo2(format 118): size=%llu, want %llu",
          static_cast<unsigned long long>(got.SizeInBytes), static_cast<unsigned long long>(want.SizeInBytes));

    // An array with a console-only format in the second place only: every entry is translated,
    // not just the first.
    const D3D12_RESOURCE_DESC pair[2] = {texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE), console_depth};
    const D3D12_RESOURCE_DESC pc_pair[2] = {pair[0], pc_depth};
    const D3D12_RESOURCE_ALLOCATION_INFO want_pair = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 2, pc_pair);
    got = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 2, pair);
    CHECK(got.SizeInBytes == want_pair.SizeInBytes && got.SizeInBytes != 0,
          "GetResourceAllocationInfo(two descriptions, the second console-only): size=%llu, want %llu",
          static_cast<unsigned long long>(got.SizeInBytes), static_cast<unsigned long long>(want_pair.SizeInBytes));

    // The colour formats: each is sized as the documented substitute.
    const struct {
        int console;
        DXGI_FORMAT substitute;
    } colour[] = {{116, DXGI_FORMAT_R16G16B16A16_FLOAT},
                  {117, DXGI_FORMAT_R16G16B16A16_FLOAT},
                  {189, DXGI_FORMAT_R16G16B16A16_SNORM},
                  {190, DXGI_FORMAT_R8G8_UNORM}};
    for (const auto& c : colour) {
        const D3D12_RESOURCE_DESC a = texture(static_cast<DXGI_FORMAT>(c.console), D3D12_RESOURCE_FLAG_NONE);
        const D3D12_RESOURCE_DESC b = texture(c.substitute, D3D12_RESOURCE_FLAG_NONE);
        const D3D12_RESOURCE_ALLOCATION_INFO expected = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &b);
        got = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &a);
        CHECK(got.SizeInBytes == expected.SizeInBytes && got.SizeInBytes != 0, "GetResourceAllocationInfo(format %d): size=%llu, want %llu",
              c.console, static_cast<unsigned long long>(got.SizeInBytes), static_cast<unsigned long long>(expected.SizeInBytes));
    }

    // 2. A committed depth texture of the console format, with a clear value of the console format.
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = kD16_UNORM_S8_UINT;
    clear.DepthStencil.Depth = 1.0f;
    void* depth_texture = nullptr;
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &heap, D3D12_HEAP_FLAG_NONE, &console_depth,
                                                                   D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear,
                                                                   __uuidof(ID3D12Resource), &depth_texture);
    CHECK(hr == S_OK && depth_texture, "CreateCommittedResource(format 118) hr=0x%08lx", static_cast<unsigned long>(hr));

    // Views on it: depth-stencil in the console format, and its two planes read through the
    // console's plane formats.
    D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc{};
    dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_heap_desc.NumDescriptors = 2;
    void* dsv_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &dsv_heap_desc, __uuidof(ID3D12DescriptorHeap), &dsv_heap);
    CHECK(hr == S_OK && dsv_heap, "CreateDescriptorHeap(DSV) hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_DESCRIPTOR_HEAP_DESC view_heap_desc{};
    view_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_heap_desc.NumDescriptors = 8;
    void* view_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &view_heap_desc, __uuidof(ID3D12DescriptorHeap), &view_heap);
    CHECK(hr == S_OK && view_heap, "CreateDescriptorHeap(CBV_SRV_UAV) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!depth_texture || !dsv_heap || !view_heap) {
        std::fprintf(stderr, "FAIL: test_d3d12_console_formats: setup\n");
        return 1;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = slot<HeapStartFn>(dsv_heap, kHeapGetCpuStart)(dsv_heap);
    const D3D12_CPU_DESCRIPTOR_HANDLE views = slot<HeapStartFn>(view_heap, kHeapGetCpuStart)(view_heap);
    constexpr SIZE_T kXboxViewSize = 32;   // console CBV/SRV/UAV descriptor size (ADR 0009)

    D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc{};
    dsv_desc.Format = kD16_UNORM_S8_UINT;
    dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    slot<CreateDsvFn>(dev, kDevCreateDepthStencilView)(dev, depth_texture, &dsv_desc, dsv);
    CHECK(true, "CreateDepthStencilView(format 118) returned");

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = kR16_UNORM_X8_TYPELESS;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Texture2D.MipLevels = 1;
    slot<CreateSrvFn>(dev, kDevCreateShaderResourceView)(dev, depth_texture, &srv_desc, views);
    CHECK(true, "CreateShaderResourceView(format 119, depth plane) returned");
    srv_desc.Format = kX16_TYPELESS_G8_UINT;
    srv_desc.Texture2D.PlaneSlice = 1;
    slot<CreateSrvFn>(dev, kDevCreateShaderResourceView)(dev, depth_texture, &srv_desc, {views.ptr + kXboxViewSize});
    CHECK(true, "CreateShaderResourceView(format 120, stencil plane) returned");

    // The documented limit: GetDesc reports the host format of the texture.
    D3D12_RESOURCE_DESC reported{};
    slot<GetDescFn>(depth_texture, kResGetDesc)(depth_texture, &reported);
    CHECK(reported.Format == DXGI_FORMAT_R32G8X24_TYPELESS && reported.Width == 256,
          "GetDesc of the format-118 texture reports host format %d (want %d)", static_cast<int>(reported.Format),
          static_cast<int>(DXGI_FORMAT_R32G8X24_TYPELESS));

    // 3. An unordered-access view on a depth-stencil texture: the descriptor gets a null view and
    //    the call is logged as unimplemented. A view on an ordinary texture is not affected.
    void* depth_uav_texture = nullptr;
    const D3D12_RESOURCE_DESC depth_uav =
        texture(DXGI_FORMAT_R32G8X24_TYPELESS, depth | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &heap, D3D12_HEAP_FLAG_NONE, &depth_uav,
                                                                   D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                                                   __uuidof(ID3D12Resource), &depth_uav_texture);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
    uav_desc.Format = DXGI_FORMAT_R32_FLOAT;
    uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    bool depth_uav_exercised = false;
    if (hr == S_OK && depth_uav_texture) {
        slot<CreateUavFn>(dev, kDevCreateUnorderedAccessView)(dev, depth_uav_texture, nullptr, &uav_desc,
                                                              {views.ptr + 2 * kXboxViewSize});
        CHECK(true, "CreateUnorderedAccessView(R32_FLOAT on a depth-stencil texture) returned");
        depth_uav_exercised = true;
    } else {
        // A host that refuses the resource itself cannot reach the view; say so instead of passing silently.
        std::printf("note: host refused a depth-stencil texture with unordered access (hr=0x%08lx); the view check did not run\n",
                    static_cast<unsigned long>(hr));
    }

    void* colour_texture = nullptr;
    const D3D12_RESOURCE_DESC colour_uav = texture(DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &heap, D3D12_HEAP_FLAG_NONE, &colour_uav,
                                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                                   __uuidof(ID3D12Resource), &colour_texture);
    CHECK(hr == S_OK && colour_texture, "CreateCommittedResource(R32_FLOAT, unordered access) hr=0x%08lx",
          static_cast<unsigned long>(hr));
    if (colour_texture) {
        slot<CreateUavFn>(dev, kDevCreateUnorderedAccessView)(dev, colour_texture, nullptr, &uav_desc,
                                                              {views.ptr + 3 * kXboxViewSize});
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const size_t stubs = count_of(log, "CreateUnorderedAccessView(depth-stencil resource)") - stubs_before;
        CHECK(stubs == (depth_uav_exercised ? 1u : 0u),
              "the depth-stencil view is logged as unimplemented once and the ordinary view is not (logged %zu time(s))", stubs);
        CHECK(log.find("console-only format 118") != std::string::npos, "the first translation of format 118 is logged");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    if (colour_texture) slot<ReleaseFn>(colour_texture, kRelease)(colour_texture);
    if (depth_uav_texture) slot<ReleaseFn>(depth_uav_texture, kRelease)(depth_uav_texture);
    slot<ReleaseFn>(view_heap, kRelease)(view_heap);
    slot<ReleaseFn>(dsv_heap, kRelease)(dsv_heap);
    slot<ReleaseFn>(depth_texture, kRelease)(depth_texture);
    slot<ReleaseFn>(dev, kRelease)(dev);

    std::printf("%s: test_d3d12_console_formats (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed,
                g_checks);
    return g_failed ? 1 : 0;
}
