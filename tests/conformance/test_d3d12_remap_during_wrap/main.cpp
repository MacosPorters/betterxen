/*
 * Conformance test: a slow host call while title memory is wrapped in a host buffer must not hold
 * up the title's remaps, and a remap of the same memory meanwhile must not be missed (#879).
 *
 * Contract:
 *   - XMemMapPhysicalPages (authorized GDK documentation) maps pages at an address; nothing in the
 *     console's memory model makes it wait for the creation of an unrelated GPU resource. A layer
 *     that holds the lock remaps take (xmem's remap guard) across the host's D3D12 calls makes every
 *     remap wait for those calls, and a host call that blocks then freezes the title (#879: a
 *     residency commit stuck in the kernel, the title deadlocked on the guard).
 *   - A buffer placed at title memory is that memory (#817, unified_memory.h). When the title maps
 *     another page there while the host is wrapping the old one, the old page must not be kept as
 *     the buffer's memory: the buffer is made the other way (a copy), and the layer says why.
 *
 * The host calls are made slow on purpose with BX_TEST_UNIFIED_WRAP_DELAY_MS (d3d12_xs, test only),
 * set here before the device is made, as is BX_UNIFIED_MEMORY=1. Skips, by name, where the host
 * cannot wrap memory in a buffer.
 *
 * Checked:
 *   1. while one thread's CreatePlacedResourceX is in its slow host calls, XMemMapPhysicalPages of
 *      other title memory on this thread returns in less than half the delay;
 *   2. that placed buffer is still made, and shared (the layer logs the buffer as the title's
 *      memory);
 *   3. XMemMapPhysicalPages of the very page being wrapped, made during the slow host calls, also
 *      returns in less than half the delay, and the buffer placed there is still made;
 *   4. the layer logs that the mapping changed while the memory was wrapped, so the stale page was
 *      not kept.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 44 CreatePlacedResourceX.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" {
__declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid, void** ppv);
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemMapPhysicalPages(PVOID, ULONG_PTR, PULONG_PTR);
}

// ID3D12Device13 (public DirectX headers; the toolchain's header stops at ID3D12Device10), for the
// host's own answer. At file scope on purpose: see the note in unified_memory.cpp.
static const GUID kIidDevice13 = {0x14eecffc, 0x4df8, 0x40f7, {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
struct TestHostDevice13 : ID3D12Device10 {
    virtual void STDMETHODCALLTYPE CreateSampler2(const void*, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;
    virtual void* STDMETHODCALLTYPE GetResourceAllocationInfo3(void*, UINT, UINT, const void*, const UINT32*, const DXGI_FORMAT* const*,
                                                               void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress1(const void* address, SIZE_T size, REFIID riid, void** heap) = 0;
};

namespace {

constexpr int kRelease = 2, kDevCreatePlacedResourceX = 44;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;
constexpr DWORD kDelayMs = 2000;      // how much longer the host calls of each wrap take
constexpr DWORD kSettleMs = 500;      // how long the remapping thread waits for the wrap to reach them
constexpr DWORD kFastMs = kDelayMs / 2;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                   \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "FAIL: test_d3d12_remap_during_wrap:%d: ", __LINE__);     \
            std::fprintf(stderr, __VA_ARGS__);                                             \
            std::fprintf(stderr, "\n");                                                    \
        }                                                                                  \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);

D3D12_RESOURCE_DESC buffer_desc(UINT64 width) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = width;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

// The host's own answer: a heap over a block of memory, a buffer on it, and that buffer mapped is
// that memory. No shim is involved.
bool host_wraps_memory() {
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")))
                        : nullptr;
    ID3D12Device* device = nullptr;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        return false;
    }
    bool same = false;
    TestHostDevice13* device13 = nullptr;
    if (SUCCEEDED(device->QueryInterface(kIidDevice13, reinterpret_cast<void**>(&device13))) && device13) {
        void* memory = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ID3D12Heap* heap = nullptr;
        if (memory && SUCCEEDED(device13->OpenExistingHeapFromAddress1(memory, kPage, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap))) &&
            heap) {
            ID3D12Resource* buffer = nullptr;
            const D3D12_RESOURCE_DESC desc = buffer_desc(kPage);
            if (SUCCEEDED(device->CreatePlacedResource(heap, 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                       reinterpret_cast<void**>(&buffer))) &&
                buffer) {
                void* mapped = nullptr;
                same = SUCCEEDED(buffer->Map(0, nullptr, &mapped)) && mapped == memory;
                buffer->Release();
            }
            heap->Release();
        }
        if (memory) VirtualFree(memory, 0, MEM_RELEASE);
        device13->Release();
    }
    device->Release();
    return same;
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

size_t count(const std::string& text, const char* what) {
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

// CreatePlacedResourceX of one page at `at`, on a thread of its own.
struct Placer {
    void* dev;
    uint8_t* at;
    HANDLE started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    void* resource = nullptr;
    HRESULT hr = E_FAIL;
    HANDLE thread = nullptr;

    static DWORD WINAPI run(void* raw) {
        auto* p = static_cast<Placer*>(raw);
        const D3D12_RESOURCE_DESC desc = buffer_desc(kPage);
        SetEvent(p->started);
        p->hr = slot<CreatePlacedXFn>(p->dev, kDevCreatePlacedResourceX)(p->dev, reinterpret_cast<uintptr_t>(p->at), &desc,
                                                                         D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                                         &p->resource);
        return 0;
    }
    bool start() {
        thread = CreateThread(nullptr, 0, run, this, 0, nullptr);
        return thread && WaitForSingleObject(started, 5000) == WAIT_OBJECT_0;
    }
    bool finish() { return thread && WaitForSingleObject(thread, 30000) == WAIT_OBJECT_0; }
};

// Milliseconds XMemMapPhysicalPages of `n` pages at `at` takes, or a negative value when it fails.
long long timed_map(uint8_t* at, ULONG_PTR n, ULONG_PTR* pages) {
    LARGE_INTEGER f, a, b;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&a);
    const bool ok = XMemMapPhysicalPages(at, n, pages) == at;
    QueryPerformanceCounter(&b);
    return ok ? (b.QuadPart - a.QuadPart) * 1000 / f.QuadPart : -1;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "1");
    char delay[16];
    std::snprintf(delay, sizeof(delay), "%lu", static_cast<unsigned long>(kDelayMs));
    SetEnvironmentVariableA("BX_TEST_UNIFIED_WRAP_DELAY_MS", delay);
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_remap_during_wrap: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_remap_during_wrap: this host cannot wrap memory in a buffer "
                    "(ID3D12Device13::OpenExistingHeapFromAddress1 with a buffer on the heap)\n");
        if (dev) slot<ReleaseFn>(dev, kRelease)(dev);
        return 77;
    }
    CHECK(hr == S_OK && dev, "D3D12XboxCreateDevice hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    // Pages: 0 under the first buffer, 1 under the unrelated memory and 2 its replacement, 3 under
    // the second buffer and 4 its replacement.
    ULONG_PTR count5 = 5;
    ULONG_PTR pages[5] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count5, pages) && count5 == 5;
    auto* a = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    auto* b = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    auto* c = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped = allocated && a && b && c && XMemMapPhysicalPages(a, 1, &pages[0]) == a &&
                        XMemMapPhysicalPages(b, 1, &pages[1]) == b && XMemMapPhysicalPages(c, 1, &pages[3]) == c;
    CHECK(mapped, "five physical pages allocated and three mapped (allocated=%d)", allocated ? 1 : 0);
    if (!mapped) return 1;
    std::memset(a, 0x11, kPage);
    std::memset(b, 0x22, kPage);
    std::memset(c, 0x33, kPage);

    // 1-2: a remap elsewhere during a slow wrap.
    const size_t shared_before = count(read_log(), "the host buffer is the title's memory");
    Placer first{dev, a};
    CHECK(first.start(), "placing thread started");
    Sleep(kSettleMs);
    const long long elsewhere = timed_map(b, 1, &pages[2]);
    CHECK(elsewhere >= 0 && elsewhere < kFastMs,
          "XMemMapPhysicalPages of other memory during a %lu ms wrap took %lld ms (want under %lu)", static_cast<unsigned long>(kDelayMs),
          elsewhere, static_cast<unsigned long>(kFastMs));
    CHECK(first.finish(), "the first CreatePlacedResourceX returned");
    CHECK(first.hr == S_OK && first.resource, "the first CreatePlacedResourceX hr=0x%08lx", static_cast<unsigned long>(first.hr));
    const std::string after_first = read_log();
    CHECK(count(after_first, "the host buffer is the title's memory") > shared_before, "the first buffer is shared with the title (placed_x_unified)");

    // 3-4: a remap of the very page being wrapped.
    const size_t changed_before = count(read_log(), "mapping changed while it was wrapped");
    Placer second{dev, c};
    CHECK(second.start(), "second placing thread started");
    Sleep(kSettleMs);
    const long long same = timed_map(c, 1, &pages[4]);
    CHECK(same >= 0 && same < kFastMs, "XMemMapPhysicalPages of the page being wrapped took %lld ms (want under %lu)", same,
          static_cast<unsigned long>(kFastMs));
    CHECK(second.finish(), "the second CreatePlacedResourceX returned");
    CHECK(second.hr == S_OK && second.resource, "the second CreatePlacedResourceX hr=0x%08lx", static_cast<unsigned long>(second.hr));
    const size_t changed_after = count(read_log(), "mapping changed while it was wrapped");
    CHECK(changed_after > changed_before, "the layer reports the mapping changed while it was wrapped (%zu before, %zu after)", changed_before,
          changed_after);

    if (first.resource) slot<ReleaseFn>(first.resource, kRelease)(first.resource);
    if (second.resource) slot<ReleaseFn>(second.resource, kRelease)(second.resource);
    slot<ReleaseFn>(dev, kRelease)(dev);
    if (g_failed) {
        std::printf("FAIL: test_d3d12_remap_during_wrap (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_remap_during_wrap (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
