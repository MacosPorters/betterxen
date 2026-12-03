/*
 * Conformance test: GetCreationFlags of an Xbox-layout fence (fences.cpp).
 *
 * Contract (public D3D12 documentation of ID3D12Fence1::GetCreationFlags, and the authorized GDK
 * header d3d12_xs.h, whose ID3D12Fence1 table has GetCreationFlags at slot 11 after the 8 slots of
 * IUnknown, ID3D12Object and ID3D12DeviceChild and Fence's GetCompletedValue,
 * SetEventOnCompletion and Signal): the call returns the D3D12_FENCE_FLAGS the fence was created
 * with.
 *
 * Checked:
 *   1. a fence made with D3D12_FENCE_FLAG_NONE reports NONE;
 *   2. a fence made with D3D12_FENCE_FLAG_SHARED reports SHARED (skipped, said so, when the host
 *      refuses a shared fence);
 *   3. the log has no unimplemented-slot line for XboxFence[11]::GetCreationFlags.
 *
 * Slots: 2 Release; device 36 CreateFence; fence 11 GetCreationFlags.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2, kDevCreateFence = 36, kFenceGetCreationFlags = 11;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failed;                                                                      \
            std::fprintf(stderr, "FAIL: test_d3d12_fence_creation_flags:%d: ", __LINE__);    \
            std::fprintf(stderr, __VA_ARGS__);                                               \
            std::fprintf(stderr, "\n");                                                      \
        }                                                                                    \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using GetFlagsFn = D3D12_FENCE_FLAGS(STDMETHODCALLTYPE*)(void*);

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

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_fence_creation_flags: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;
    const auto create = slot<CreateFenceFn>(dev, kDevCreateFence);

    void* plain = nullptr;
    hr = create(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence1), &plain);
    CHECK(hr == S_OK && plain, "CreateFence(NONE) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (plain) {
        const D3D12_FENCE_FLAGS flags = slot<GetFlagsFn>(plain, kFenceGetCreationFlags)(plain);
        CHECK(flags == D3D12_FENCE_FLAG_NONE, "a fence made with NONE reports 0x%x", static_cast<unsigned>(flags));
        slot<ReleaseFn>(plain, kRelease)(plain);
    }

    void* shared = nullptr;
    hr = create(dev, 0, D3D12_FENCE_FLAG_SHARED, __uuidof(ID3D12Fence1), &shared);
    if (hr == S_OK && shared) {
        const D3D12_FENCE_FLAGS flags = slot<GetFlagsFn>(shared, kFenceGetCreationFlags)(shared);
        CHECK(flags == D3D12_FENCE_FLAG_SHARED, "a fence made with SHARED reports 0x%x, expected 0x%x", static_cast<unsigned>(flags),
              static_cast<unsigned>(D3D12_FENCE_FLAG_SHARED));
        slot<ReleaseFn>(shared, kRelease)(shared);
    } else {
        std::printf("note: the host refused a shared fence (hr=0x%08lx); check 2 did not run\n", static_cast<unsigned long>(hr));
    }

    const std::string log = read_log();
    if (!log.empty()) {
        CHECK(log.find("XboxFence[11]::GetCreationFlags") == std::string::npos, "GetCreationFlags is not an unimplemented slot");
    } else {
        std::printf("note: no BX_LOG_FILE; check 3 did not run\n");
    }

    slot<ReleaseFn>(dev, kRelease)(dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_fence_creation_flags (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_fence_creation_flags (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
