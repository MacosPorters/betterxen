/*
 * Conformance test: unified title memory for placed buffers (#817, shims/d3d12_xs/unified_memory.h).
 *
 * Contract (the console's memory model, authorized GDK documentation of CreatePlacedResourceX and
 * XMemMapPhysicalPages): a buffer a title places at a GPU address is the memory mapped at that
 * address. What the CPU writes there, at any time and with no Map, is what the GPU reads; what the
 * GPU writes there is what the CPU reads; a buffer covers exactly its own bytes, wherever in a
 * page it starts; and when the title maps another page at the address, the address shows that page.
 *
 * Under translation by copy none of the first three holds without the title calling Map or Unmap.
 * With BX_UNIFIED_MEMORY=1 (set here, before the device is made) on a host that can wrap memory in
 * a buffer, all of it must hold. Whether the host can is found here independently of the shim, by
 * asking the host itself for a heap over a block of memory and a buffer on it.
 *
 * Checked, with expected bytes made here:
 *   1. the buffer reports the title's address and the title's width;
 *   2. bytes written to title memory after the buffer was created, with no Map, are what a GPU
 *      copy out of the buffer reads;
 *   3. a GPU copy into the buffer at an offset shows in title memory at that offset, and nowhere
 *      else (the bytes around the range and around the buffer keep their values);
 *   4. a GPU copy between two buffers in one 64 KiB page lands where the offsets say;
 *   5. CopyResource between two buffers copies the buffer's bytes and no more, also for a buffer
 *      that crosses a page boundary;
 *   6. after XMemMapPhysicalPages maps another page under a buffer's address, a buffer placed
 *      there reads the new page.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 27 CreateCommittedResource, 36 CreateFence, 44 CreatePlacedResourceX, 48 CreateCommandQueueX,
 * 73 CreateCommandListX; resource 8 Map, 9 Unmap, 10 GetDesc, 11 GetGPUVirtualAddress; command list
 * 9 Close, 10 Reset, 15 CopyBufferRegion, 17 CopyResource; queue 10 ExecuteCommandLists, 16 Signal;
 * fence 9 SetEventOnCompletion.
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

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreatePlacedResourceX = 44, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9, kResGetDesc = 10, kResGetGpuVirtualAddress = 11;
constexpr int kListClose = 9, kListReset = 10, kListCopyBufferRegion = 15, kListCopyResource = 17;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;
constexpr uint8_t kFill = 0xA5;
constexpr UINT64 kStaging = 64 * 1024;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                   \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "FAIL: test_d3d12_unified_buffer:%d: ", __LINE__);        \
            std::fprintf(stderr, __VA_ARGS__);                                             \
            std::fprintf(stderr, "\n");                                                    \
        }                                                                                  \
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
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using GetDescFn = D3D12_RESOURCE_DESC*(STDMETHODCALLTYPE*)(void*, D3D12_RESOURCE_DESC*);
using GetVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(void*, void*, void*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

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

uint8_t pattern(UINT64 i, unsigned seed) { return static_cast<uint8_t>(i * 29 + seed * 53 + (i >> 7) * 3 + 1); }
void fill(uint8_t* at, UINT64 n, unsigned seed) {
    for (UINT64 i = 0; i < n; ++i) at[i] = pattern(i, seed);
}
UINT64 wrong(const uint8_t* at, UINT64 n, unsigned seed, UINT64 from = 0) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += at[i] != pattern(from + i, seed);
    return count;
}
UINT64 not_fill(const uint8_t* at, UINT64 n) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += at[i] != kFill;
    return count;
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

struct Gpu {
    void* dev = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    void* upload = nullptr;
    void* readback = nullptr;
    UINT64 value = 0;

    void* placed(uint8_t* at, UINT64 width) {
        void* resource = nullptr;
        const D3D12_RESOURCE_DESC desc = buffer_desc(width);
        const HRESULT hr = slot<CreatePlacedXFn>(dev, kDevCreatePlacedResourceX)(dev, reinterpret_cast<uintptr_t>(at), &desc,
                                                                                D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                                __uuidof(ID3D12Resource), &resource);
        CHECK(hr == S_OK && resource, "CreatePlacedResourceX of %llu bytes at %p hr=0x%08lx", static_cast<unsigned long long>(width),
              static_cast<void*>(at), static_cast<unsigned long>(hr));
        return resource;
    }
    void copy(void* dst, UINT64 dst_offset, void* src, UINT64 src_offset, UINT64 bytes) {
        slot<CopyRegionFn>(list, kListCopyBufferRegion)(list, dst, dst_offset, src, src_offset, bytes);
    }
    // Runs what the list holds and waits for it; the list is ready for more afterwards.
    bool run() {
        if (slot<CloseFn>(list, kListClose)(list) != S_OK) return false;
        void* lists[] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
        if (slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, ++value) != S_OK) return false;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool waited = slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, value, done) == S_OK &&
                            WaitForSingleObject(done, 10000) == WAIT_OBJECT_0;
        CloseHandle(done);
        return waited && slot<ResetFn>(list, kListReset)(list, allocator, nullptr) == S_OK;
    }
    // The upload buffer holding pattern `seed`, by the copy path's own rules (Map, write, Unmap).
    void stage(UINT64 bytes, unsigned seed) {
        void* mapped = nullptr;
        if (slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &mapped) == S_OK && mapped) {
            fill(static_cast<uint8_t*>(mapped), bytes, seed);
            const D3D12_RANGE written{0, static_cast<SIZE_T>(bytes)};
            slot<UnmapFn>(upload, kResUnmap)(upload, 0, &written);
        }
    }
    // What the GPU reads of `resource` at [offset, offset + bytes): copied out and mapped.
    const uint8_t* read(void* resource, UINT64 offset, UINT64 bytes) {
        copy(readback, 0, resource, offset, bytes);
        if (!run()) return nullptr;
        void* mapped = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(bytes)};
        if (slot<MapFn>(readback, kResMap)(readback, 0, &all, &mapped) != S_OK) return nullptr;
        const D3D12_RANGE none{0, 0};
        slot<UnmapFn>(readback, kResUnmap)(readback, 0, &none);
        return static_cast<const uint8_t*>(mapped);   // title memory of the readback buffer: stays valid
    }
};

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
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "1");
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    Gpu g;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &g.dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_unified_buffer: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_unified_buffer: this host cannot wrap memory in a buffer "
                    "(ID3D12Device13::OpenExistingHeapFromAddress1 with a size); buffers in title memory stay copies\n");
        return 77;
    }

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    slot<CreateQueueXFn>(g.dev, kDevCreateCommandQueueX)(g.dev, &qdesc, __uuidof(ID3D12CommandQueue), &g.queue);
    slot<CreateAllocatorFn>(g.dev, kDevCreateCommandAllocator)(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                               &g.allocator);
    if (g.allocator) {
        slot<CreateListXFn>(g.dev, kDevCreateCommandListX)(g.dev, &ldesc, g.allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &g.list);
    }
    slot<CreateFenceFn>(g.dev, kDevCreateFence)(g.dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &g.fence);
    D3D12_HEAP_PROPERTIES upload_heap{}, readback_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    const D3D12_RESOURCE_DESC staging = buffer_desc(kStaging);
    auto committed = slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource);
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource),
              &g.upload);
    committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
              &g.readback);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !g.upload || !g.readback) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_buffer: setup\n");
        return 1;
    }

    // Title memory as a title makes it: physical pages mapped into a mappable reservation.
    ULONG_PTR count = 5;
    ULONG_PTR pages[5] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count, pages) && count == 5;
    auto* base = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, 4 * kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped = allocated && base && XMemMapPhysicalPages(base, 4, pages) == base;
    CHECK(mapped, "four physical pages mapped into a reservation");
    if (!mapped) return 1;
    std::memset(base, kFill, 4 * kPage);

    // 1. A small buffer that starts 0x1230 bytes into a page.
    uint8_t* const a_at = base + 0x1230;
    constexpr UINT64 kAWidth = 1040;
    void* a = g.placed(a_at, kAWidth);
    if (!a) return 1;
    CHECK(slot<GetVaFn>(a, kResGetGpuVirtualAddress)(a) == reinterpret_cast<uintptr_t>(a_at), "the buffer reports the title's address");
    D3D12_RESOURCE_DESC desc{};
    slot<GetDescFn>(a, kResGetDesc)(a, &desc);
    CHECK(desc.Width == kAWidth && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER, "the buffer reports the title's width (%llu)",
          static_cast<unsigned long long>(desc.Width));

    // 2. Written after creation, with no Map: the GPU reads it.
    fill(a_at, kAWidth, 1);
    const uint8_t* got = g.read(a, 0, kAWidth);
    CHECK(got && wrong(got, kAWidth, 1) == 0, "the GPU reads what the title wrote after creating the buffer, with no Map (%llu of %llu bytes differ)",
          got ? static_cast<unsigned long long>(wrong(got, kAWidth, 1)) : 0ull, static_cast<unsigned long long>(kAWidth));

    // 3. A GPU write at an offset: in title memory at that offset, and nowhere else.
    g.stage(512, 2);
    g.copy(a, 16, g.upload, 0, 512);
    CHECK(g.run(), "the copy into the buffer completes");
    CHECK(wrong(a_at + 16, 512, 2) == 0, "title memory shows the GPU's write at the buffer's offset 16 (%llu of 512 bytes differ)",
          static_cast<unsigned long long>(wrong(a_at + 16, 512, 2)));
    CHECK(wrong(a_at, 16, 1) == 0 && wrong(a_at + 528, kAWidth - 528, 1, 528) == 0, "the rest of the buffer keeps what the title wrote");
    CHECK(not_fill(base, 0x1230) == 0 && not_fill(a_at + kAWidth, kPage - 0x1230 - kAWidth) == 0,
          "the page around the buffer is untouched (%llu bytes before it and %llu after it changed)",
          static_cast<unsigned long long>(not_fill(base, 0x1230)),
          static_cast<unsigned long long>(not_fill(a_at + kAWidth, kPage - 0x1230 - kAWidth)));

    // 4. Between two buffers in the same page.
    uint8_t* const b_at = base + 0x9000;
    void* b = g.placed(b_at, 4096);
    if (b) {
        g.copy(b, 100, a, 16, 256);
        CHECK(g.run(), "the copy between two buffers in one page completes");
        CHECK(wrong(b_at + 100, 256, 2) == 0, "it lands at offset 100 of the second buffer (%llu of 256 bytes differ)",
              static_cast<unsigned long long>(wrong(b_at + 100, 256, 2)));
        CHECK(not_fill(b_at, 100) == 0 && not_fill(b_at + 356, 4096 - 356) == 0, "and nowhere else in it");
    }

    // 5. CopyResource: the buffer's bytes and no more, across a page boundary.
    uint8_t* const c_at = base + kPage - 512;       // crosses from the first page into the second
    uint8_t* const c2_at = base + kPage + 0x4000;
    constexpr UINT64 kCWidth = 2048;
    void* c = g.placed(c_at, kCWidth);
    void* c2 = g.placed(c2_at, kCWidth);
    if (c && c2) {
        fill(c_at, kCWidth, 3);
        slot<CopyResourceFn>(g.list, kListCopyResource)(g.list, c2, c);
        CHECK(g.run(), "CopyResource between two placed buffers completes");
        CHECK(wrong(c2_at, kCWidth, 3) == 0, "CopyResource copies the buffer that crosses a page boundary (%llu of %llu bytes differ)",
              static_cast<unsigned long long>(wrong(c2_at, kCWidth, 3)), static_cast<unsigned long long>(kCWidth));
        CHECK(not_fill(c2_at - 256, 256) == 0 && not_fill(c2_at + kCWidth, 256) == 0, "and nothing before or after the destination buffer");
    }

    // 6. Another page mapped under a buffer's address.
    uint8_t* const d_at = base + 2 * kPage;
    void* d = g.placed(d_at, kPage);
    if (d) {
        fill(d_at, 4096, 4);
        got = g.read(d, 0, 4096);
        CHECK(got && wrong(got, 4096, 4) == 0, "a buffer on a whole page reads the page");
        CHECK(XMemMapPhysicalPages(d_at, 1, &pages[4]) == d_at, "another physical page mapped at the buffer's address");
        fill(d_at, 4096, 5);   // into the new page
        got = g.read(d, 128, 512);
        CHECK(got && std::memcmp(got, d_at + 128, 512) == 0,
              "CopyBufferRegion through the original handle reads the remapped page");

        g.stage(512, 6);
        g.copy(d, 256, g.upload, 0, 512);
        CHECK(g.run(), "CopyBufferRegion into the original handle completes after remap");
        CHECK(wrong(d_at + 256, 512, 6) == 0, "the write lands at the requested offset in the remapped page");

        fill(d_at, kPage, 5);
        slot<CopyResourceFn>(g.list, kListCopyResource)(g.list, g.readback, d);
        const bool copied = g.run();
        CHECK(copied, "CopyResource from the original handle completes after remap");
        void* whole = nullptr;
        const D3D12_RANGE read_range{0, kPage};
        const D3D12_RANGE no_write{0, 0};
        const bool mapped = copied && slot<MapFn>(g.readback, kResMap)(g.readback, 0, &read_range, &whole) == S_OK;
        CHECK(mapped && whole && wrong(static_cast<const uint8_t*>(whole), kPage, 5) == 0,
              "CopyResource through the original handle reads the whole remapped page");
        if (mapped) slot<UnmapFn>(g.readback, kResUnmap)(g.readback, 0, &no_write);
        void* d2 = g.placed(d_at, kPage);
        if (d2) {
            got = g.read(d2, 0, 4096);
            CHECK(got && wrong(got, 4096, 5) == 0, "a buffer placed there after the remap reads the new page (%llu of 4096 bytes differ)",
                  got ? static_cast<unsigned long long>(wrong(got, 4096, 5)) : 0ull);
            slot<ReleaseFn>(d2, kRelease)(d2);
        }
    }

    const std::string log = read_log();
    if (!log.empty()) {
        CHECK(log.find("the host can wrap title memory in a buffer") != std::string::npos, "the shim found the host able to wrap memory");
        CHECK(log.find("the host buffer is the title's memory") != std::string::npos, "the placed buffers were made as the title's memory");
        CHECK(log.find("is copied, not shared") == std::string::npos, "none of them fell back to a copy");
        // Check 6 mapped another page under a live buffer: xmem tells the shim, which says so.
        CHECK(log.find("the title mapped other pages at") != std::string::npos,
              "the shim learned of the remap under the live buffer (bx_xmem_set_mapping_listener)");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {d, c2, c, b, a, g.readback, g.upload, g.fence, g.list, g.allocator, g.queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    slot<ReleaseFn>(g.dev, kRelease)(g.dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_buffer (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_unified_buffer (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
