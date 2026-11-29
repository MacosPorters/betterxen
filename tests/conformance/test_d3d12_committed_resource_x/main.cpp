/*
 * CreateCommittedResourceX (Xbox device table slot 76): CreateCommittedResource with a
 * D3D12XBOX_RESOURCE_DESC, which is the PC D3D12_RESOURCE_DESC followed by a 32-bit DccOptions
 * (authorized GDK header). The resource must be created with the PC part of the description,
 * whatever DccOptions says, and its memory requested through XMemAlloc like any committed
 * resource (AllocatorId D3D 128, ObjectType Resource 4), so a title hooking XMemAlloc sees it.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);
extern "C" __declspec(dllimport) PVOID WINAPI XMemAllocDefault(SIZE_T, ULONGLONG);
extern "C" __declspec(dllimport) VOID WINAPI XMemFreeDefault(PVOID, ULONGLONG);

namespace {

// D3D12XBOX_RESOURCE_DESC, written out from the GDK header's field list.
struct XboxResourceDesc {
    D3D12_RESOURCE_DESC pc;
    UINT32 DccOptions;
};
static_assert(offsetof(XboxResourceDesc, DccOptions) == 56, "DccOptions follows the 56-byte PC description");

constexpr ULONGLONG kD3DResource = (128ull << 16) | 4;
int g_d3d_requests = 0;
PVOID WINAPI alloc_hook(SIZE_T size, ULONGLONG attributes) {
    if ((attributes & ((0xFFull << 16) | 0x1F)) == kD3DResource) ++g_d3d_requests;
    return XMemAllocDefault(size, attributes);
}
VOID WINAPI free_hook(PVOID address, ULONGLONG attributes) { XMemFreeDefault(address, attributes); }

constexpr int kRelease = 2, kResGetDesc = 10, kDevCreateCommittedResourceX = 76;
template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using GetDescFn = void(STDMETHODCALLTYPE*)(void*, D3D12_RESOURCE_DESC*);
using CreateCommittedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                       const XboxResourceDesc*, D3D12_RESOURCE_STATES,
                                                       const D3D12_CLEAR_VALUE*, REFIID, void**);
int g_failed = 0;
#define CHECK(cond, ...)                                                                \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            ++g_failed;                                                                 \
            std::fprintf(stderr, "FAIL: test_d3d12_committed_resource_x:%d: ", __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);                                          \
            std::fprintf(stderr, "\n");                                                 \
        }                                                                               \
    } while (0)

void create_and_check(void* dev, const XboxResourceDesc& x, const char* what) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const int before = g_d3d_requests;
    void* resource = nullptr;
    const HRESULT hr = slot<CreateCommittedXFn>(dev, kDevCreateCommittedResourceX)(
        dev, &heap, D3D12_HEAP_FLAG_NONE, &x, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &resource);
    CHECK(hr == S_OK && resource, "%s: hr=0x%08lx", what, static_cast<unsigned long>(hr));
    if (!resource) return;
    D3D12_RESOURCE_DESC got{};
    slot<GetDescFn>(resource, kResGetDesc)(resource, &got);
    CHECK(got.Dimension == x.pc.Dimension && got.Width == x.pc.Width && got.Height == x.pc.Height &&
              got.MipLevels == x.pc.MipLevels && got.Format == x.pc.Format,
          "%s: created with dim=%d %llux%u mips=%u format=%d", what, static_cast<int>(got.Dimension),
          static_cast<unsigned long long>(got.Width), got.Height, got.MipLevels, static_cast<int>(got.Format));
    CHECK(g_d3d_requests == before + 1, "%s: %d XMemAlloc requests for its memory", what, g_d3d_requests - before);
    std::printf("%s: hr=0x%08lx %llux%u format=%d, XMemAlloc requests=%d\n", what, static_cast<unsigned long>(hr),
                static_cast<unsigned long long>(got.Width), got.Height, static_cast<int>(got.Format),
                g_d3d_requests - before);
    slot<ReleaseFn>(resource, kRelease)(resource);
}

}  // namespace

struct AllocationHooks {
    PVOID(WINAPI* alloc)(SIZE_T, ULONGLONG);
    VOID(WINAPI* free)(PVOID, ULONGLONG);
};
extern "C" __declspec(dllexport) AllocationHooks __XMemAllocationHooks__ = {alloc_hook, free_hook};

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_committed_resource_x: host lacks the Xbox-layout device interface\n");
        return 77;
    }
    if (FAILED(hr) || !dev) {
        std::fprintf(stderr, "FAIL: device creation hr=0x%08lx\n", static_cast<unsigned long>(hr));
        return 1;
    }

    XboxResourceDesc target{};
    target.pc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target.pc.Width = 1920;
    target.pc.Height = 1080;
    target.pc.DepthOrArraySize = 1;
    target.pc.MipLevels = 1;
    target.pc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    target.pc.SampleDesc.Count = 1;
    target.pc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target.DccOptions = 0x1;   // any compression request: the host has none
    create_and_check(dev, target, "render target with DccOptions");

    XboxResourceDesc buffer{};
    buffer.pc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.pc.Width = 256 * 1024;
    buffer.pc.Height = 1;
    buffer.pc.DepthOrArraySize = 1;
    buffer.pc.MipLevels = 1;
    buffer.pc.SampleDesc.Count = 1;
    buffer.pc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    create_and_check(dev, buffer, "buffer");

    void* none = reinterpret_cast<void*>(1);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    hr = slot<CreateCommittedXFn>(dev, kDevCreateCommittedResourceX)(dev, &heap, D3D12_HEAP_FLAG_NONE, nullptr,
                                                                      D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                      __uuidof(ID3D12Resource), &none);
    CHECK(hr == E_INVALIDARG, "null description: hr=0x%08lx", static_cast<unsigned long>(hr));

    slot<ReleaseFn>(dev, kRelease)(dev);
    if (g_failed) return 1;
    std::puts("PASS: test_d3d12_committed_resource_x");
    return 0;
}
