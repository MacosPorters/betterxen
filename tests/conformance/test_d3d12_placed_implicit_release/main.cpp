/*
 * Conformance test: host resources made for views of placed memory are released once the title
 * places something else in that memory (#782).
 *
 * CreatePlacedRawShaderResourceViewX makes a view of title memory at an address from a resource
 * description, with no resource object. d3d12_xs backs each such view with a host resource of its
 * own (an implicit shadow). A title streams textures through recycled memory, so over a run it
 * views thousands of (address, shape) pairs; before #782 every one kept a host resource for the
 * life of the process (the target build reached an 11 GB footprint in about 140 s).
 *
 * The program views four 64 KiB slots of its own memory 256 times, each view with a shape not used
 * before, so each view replaces the one before it in that slot. After each view the queue executes
 * an empty command list (the shim releases replaced shadows a number of submissions later), then
 * 80 more submissions follow. Expected, from the program alone:
 *   - 256 host resources are made (no (address, shape) repeats);
 *   - at the end at most 4 are live (one per slot), and at least 128 have been released (the shim
 *     logs `implicit_shadows ... released=N` when the count passes a power of two);
 *   - a view with the same address and shape as the live one reuses it: no new host resource.
 * Without the release, no `implicit_shadows` line is logged and all 256 stay live.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 48 CreateCommandQueueX, 70 CreatePlacedRawShaderResourceViewX,
 * 73 CreateCommandListX; descriptor heap 9 GetCPUDescriptorHandleForHeapStart; command list 9 Close;
 * queue 10 ExecuteCommandLists.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateCommandQueueX = 48;
constexpr int kDevCreatePlacedRawShaderResourceViewX = 70, kDevCreateCommandListX = 73;
constexpr int kHeapGetCpuStart = 9, kListClose = 9, kQueueExecuteCommandLists = 10;

constexpr int kSlots = 4;
constexpr int kViews = 256;
constexpr int kFlush = 80;   // submissions after the last view

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                        \
    do {                                                                                        \
        ++g_checks;                                                                             \
        if (!(cond)) {                                                                          \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "FAIL: test_d3d12_placed_implicit_release:%d: ", __LINE__);    \
            std::fprintf(stderr, __VA_ARGS__);                                                  \
            std::fprintf(stderr, "\n");                                                         \
        }                                                                                       \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

struct QueueDescX {
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags, EngineOrPipeIndex, QueueIndex;
};
struct ListDescX {
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags, NodeMask, ResourceBarrierBatchSize;
};

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using CreateAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const ListDescX*, void*, void*, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreatePlacedRawSrvXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);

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

size_t count_of(const std::string& text, const char* needle) {
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1)) ++n;
    return n;
}

/* The highest `released=` value among `implicit_shadows` lines, and the `live=` of that line. */
bool last_release_line(const std::string& text, unsigned long long* released, unsigned long long* live) {
    bool found = false;
    *released = 0;
    *live = 0;
    for (size_t pos = text.find("\"implicit_shadows\""); pos != std::string::npos; pos = text.find("\"implicit_shadows\"", pos + 1)) {
        const size_t l = text.find("live=", pos), r = text.find("released=", pos);
        if (l == std::string::npos || r == std::string::npos) continue;
        const unsigned long long rel = std::strtoull(text.c_str() + r + 9, nullptr, 10);
        if (!found || rel >= *released) {
            *released = rel;
            *live = std::strtoull(text.c_str() + l + 5, nullptr, 10);
            found = true;
        }
    }
    return found;
}

/* View `i`: slot i % 4, a 2D R8G8B8A8 texture in the linear console layout whose width is new for
   every view of the slot (16, 20, ... 268 texels by 4 rows: at most 5 KiB of a 64 KiB slot), as a
   title streaming different textures through the same memory makes them. */
D3D12_RESOURCE_DESC view_desc(int i) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = 16 + 4 * static_cast<UINT64>(i / kSlots);
    d.Height = 4;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);
    return d;
}

} // namespace

int main() {
    SetEnvironmentVariableA("BX_PLACED_LOG_EVERY", "1");   // every host resource made is logged, not a sample
    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_placed_implicit_release: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                             &allocator);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap_desc.NumDescriptors = kSlots;
    void* heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &heap_desc, __uuidof(ID3D12DescriptorHeap), &heap);
    void* memory = VirtualAlloc(nullptr, kSlots * 64 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!queue || !allocator || !list || !heap || !memory) {
        std::fprintf(stderr, "FAIL: test_d3d12_placed_implicit_release: setup (hr=0x%08lx)\n", static_cast<unsigned long>(hr));
        return 1;
    }
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");
    const D3D12_CPU_DESCRIPTOR_HANDLE start = slot<HeapStartFn>(heap, kHeapGetCpuStart)(heap);
    auto create = slot<CreatePlacedRawSrvXFn>(dev, kDevCreatePlacedRawShaderResourceViewX);
    auto execute = slot<ExecuteFn>(queue, kQueueExecuteCommandLists);
    void* lists[] = {list};

    struct alignas(8) {
        D3D12_SHADER_RESOURCE_VIEW_DESC pc;
        uint64_t location;
    } xbox_srv{};
    xbox_srv.pc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    xbox_srv.pc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    xbox_srv.pc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    xbox_srv.pc.Texture2D.MipLevels = 1;
    for (int i = 0; i < kViews; ++i) {
        const D3D12_RESOURCE_DESC d = view_desc(i);
        xbox_srv.location = reinterpret_cast<uint64_t>(memory) + static_cast<uint64_t>(i % kSlots) * 64 * 1024;
        create(dev, &d, &xbox_srv, {start.ptr + static_cast<SIZE_T>(i % kSlots) * 32});
        execute(queue, 1, lists);
    }
    for (int i = 0; i < kFlush; ++i) execute(queue, 1, lists);
    // The live view of slot 0 again, same address and shape: reused, not made anew.
    const std::string mid = read_log();
    {
        const D3D12_RESOURCE_DESC d = view_desc(kViews - kSlots);
        xbox_srv.location = reinterpret_cast<uint64_t>(memory);
        create(dev, &d, &xbox_srv, {start.ptr});
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        const std::string after_mid = log.substr(mid.size() <= log.size() ? mid.size() : 0);
        const size_t made = count_of(mine, "implicit shadow for a placed view");
        CHECK(made == kViews, "every view of a new shape made a host resource (%zu of %d)", made, kViews);
        unsigned long long released = 0, live = 0;
        const bool logged = last_release_line(mine, &released, &live);
        CHECK(logged, "replaced host resources are released (an implicit_shadows line is logged)");
        CHECK(released >= 128, "at least 128 replaced host resources are released (%llu)", released);
        CHECK(live <= kSlots, "at most one host resource per slot is live (%llu)", live);
        CHECK(count_of(after_mid, "implicit shadow for a placed view") == 0,
              "a view with the live shadow's address and shape reuses it (%zu new)", count_of(after_mid, "implicit shadow for a placed view"));
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {heap, list, allocator, queue, dev}) slot<ReleaseFn>(object, kRelease)(object);
    VirtualFree(memory, 0, MEM_RELEASE);
    std::printf("%s: test_d3d12_placed_implicit_release (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
