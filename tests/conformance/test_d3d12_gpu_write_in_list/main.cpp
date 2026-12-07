/*
 * Conformance test: GPU value writes into unified title memory take effect in the command list,
 * before the work recorded after them (gpu_writes.cpp, ADR 0011).
 *
 * Contract (authorized GDK header d3d12_xs.h and its documentation of
 * Write32/64BitValueBottomOfPipeX and ...TopOfPipeX): the GPU stores the value when it reaches the
 * call in the list. Work recorded after the call, ordered after it by a barrier, reads the value.
 * On the PC side, ID3D12GraphicsCommandList2::WriteBufferImmediate in the DEFAULT mode is written
 * in order with the list's other work (public D3D12 documentation).
 *
 * When values were stored by the CPU after the list had finished, a copy later in the same list
 * read what was there before. This test needs unified title memory (the host buffer is the title's
 * memory); it skips when the host cannot wrap memory, or when BX_UNIFIED_MEMORY=0 or
 * BX_GPU_WRITES_IN_LIST=0 asks for the CPU path.
 *
 * Checked, with values made here:
 *   1. one list: Write32BitValueBottomOfPipeX(A, 7), Write64BitValueBottomOfPipeX(B, wide value),
 *      Write32BitValueTopOfPipeX(C, 11), Write64BitValueTopOfPipeX(D, wide value), a global UAV
 *      barrier, then a copy of A..D out of a buffer placed over them: the copy reads the values;
 *   2. the same for memory that has no placed buffer when the writes are recorded (the write goes
 *      through a cover, the copy through a buffer placed after the writes);
 *   3. title memory holds the values once the list has run, and the bytes around them keep theirs;
 *   4. a two-queue handshake in unified memory (as test_d3d12_gpu_value_order case 5, which uses
 *      plain memory and so the CPU path): queue 0's list writes F (recorded in the list), waits
 *      for G, then writes H; queue 1's list waits for F, then writes G. It completes within 3 s,
 *      and no wait runs into the 10 s release: a wait after a write recorded in the list stays
 *      after the list, and a write after a wait is not recorded in the list (it waits for it).
 *   5. both paths in one list: a write to plain process memory (no unified buffer, so stored by the
 *      CPU after the list), then a write to unified memory, then copies that keep the GPU busy for
 *      a while. On the console the second value is never visible before the first; the CPU watches
 *      the second and, the moment it appears, reads the first. A write after a CPU-stored write
 *      must therefore be stored after it, not recorded in the list.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 27 CreateCommittedResource, 36 CreateFence, 44 CreatePlacedResourceX, 48 CreateCommandQueueX,
 * 73 CreateCommandListX; resource 8 Map, 9 Unmap; command list 9 Close, 10 Reset,
 * 15 CopyBufferRegion, 26 ResourceBarrier, 71 Write32BitValueBottomOfPipeX,
 * 72 Write64BitValueBottomOfPipeX, 74 Wait64BitValueX, 90 Write32BitValueTopOfPipeX,
 * 91 Write64BitValueTopOfPipeX;
 * queue 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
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
constexpr int kResMap = 8, kResUnmap = 9;
constexpr int kListClose = 9, kListReset = 10, kListCopyBufferRegion = 15, kListResourceBarrier = 26;
constexpr int kListWrite32Bop = 71, kListWrite64Bop = 72, kListWait64 = 74, kListWrite32Top = 90, kListWrite64Top = 91;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;
constexpr uint8_t kFill = 0xA5;
constexpr UINT64 kReadback = 4096;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                       \
    do {                                                                                       \
        ++g_checks;                                                                            \
        if (!(cond)) {                                                                         \
            ++g_failed;                                                                        \
            std::fprintf(stderr, "FAIL: test_d3d12_gpu_write_in_list:%d: ", __LINE__);         \
            std::fprintf(stderr, __VA_ARGS__);                                                 \
            std::fprintf(stderr, "\n");                                                        \
        }                                                                                      \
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
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using BarrierFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using Write32BopFn = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, UINT, UINT);
using Write64BopFn = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, UINT64, UINT, UINT);
using Write32TopFn = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, UINT, UINT);
using Write64TopFn = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, UINT64, UINT);
using Wait64Fn = void(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, D3D12_COMPARISON_FUNC, UINT64, UINT);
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

bool env_is(const char* name, char value) {
    char v[4] = {};
    return GetEnvironmentVariableA(name, v, sizeof(v)) == 1 && v[0] == value;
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
    // The four writes of one case, at `at` (A +0, B +8, C +16, D +24).
    void writes(uint8_t* at, unsigned seed) {
        const auto va = [&](unsigned off) { return static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<uintptr_t>(at + off)); };
        slot<Write32BopFn>(list, kListWrite32Bop)(list, va(0), 7 + seed, 0, 0);
        slot<Write64BopFn>(list, kListWrite64Bop)(list, va(8), wide(seed, 1), 0, 0);
        slot<Write32TopFn>(list, kListWrite32Top)(list, va(16), 11 + seed, 0);
        slot<Write64TopFn>(list, kListWrite64Top)(list, va(24), wide(seed, 2), 0);
    }
    static UINT64 wide(unsigned seed, unsigned n) { return (static_cast<UINT64>(0x10203 + seed) << 32) | (0x40000000u + seed * 16 + n); }
    void global_uav_barrier() {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = nullptr;
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);
    }
    void copy_out(void* src, UINT64 src_offset, UINT64 dst_offset, UINT64 bytes) {
        slot<CopyRegionFn>(list, kListCopyBufferRegion)(list, readback, dst_offset, src, src_offset, bytes);
    }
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
    const uint8_t* mapped_readback() {
        void* mapped = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kReadback)};
        if (slot<MapFn>(readback, kResMap)(readback, 0, &all, &mapped) != S_OK) return nullptr;
        const D3D12_RANGE none{0, 0};
        slot<UnmapFn>(readback, kResUnmap)(readback, 0, &none);
        return static_cast<const uint8_t*>(mapped);
    }
};

template <typename T>
T at(const uint8_t* p, unsigned off) {
    T v;
    std::memcpy(&v, p + off, sizeof(v));
    return v;
}

// Checks the four values of `seed` at `p` (what the copy read, or title memory).
void check_values(const char* what, const uint8_t* p, unsigned seed) {
    const uint32_t a = at<uint32_t>(p, 0), c = at<uint32_t>(p, 16);
    const uint64_t b = at<uint64_t>(p, 8), d = at<uint64_t>(p, 24);
    CHECK(a == 7 + seed, "%s: Write32BitValueBottomOfPipeX value 0x%08x, expected 0x%08x", what, a, 7 + seed);
    CHECK(b == Gpu::wide(seed, 1), "%s: Write64BitValueBottomOfPipeX value 0x%016llx, expected 0x%016llx", what,
          static_cast<unsigned long long>(b), static_cast<unsigned long long>(Gpu::wide(seed, 1)));
    CHECK(c == 11 + seed, "%s: Write32BitValueTopOfPipeX value 0x%08x, expected 0x%08x", what, c, 11 + seed);
    CHECK(d == Gpu::wide(seed, 2), "%s: Write64BitValueTopOfPipeX value 0x%016llx, expected 0x%016llx", what,
          static_cast<unsigned long long>(d), static_cast<unsigned long long>(Gpu::wide(seed, 2)));
}

UINT64 not_fill(const uint8_t* p, UINT64 n) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += p[i] != kFill;
    return count;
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

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (env_is("BX_UNIFIED_MEMORY", '0') || env_is("BX_GPU_WRITES_IN_LIST", '0')) {
        std::printf("SKIP: test_d3d12_gpu_write_in_list: BX_UNIFIED_MEMORY=0 or BX_GPU_WRITES_IN_LIST=0 asks for CPU-stored writes\n");
        return 77;
    }
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    Gpu g;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &g.dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_gpu_write_in_list: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_gpu_write_in_list: this host cannot wrap memory in a buffer; title memory is copied\n");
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
    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    const D3D12_RESOURCE_DESC staging = buffer_desc(kReadback);
    slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource)(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &staging,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
                                                                &g.readback);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !g.readback) {
        std::fprintf(stderr, "FAIL: test_d3d12_gpu_write_in_list: setup\n");
        return 1;
    }

    // Title memory as a title makes it: physical pages mapped into a mappable reservation.
    ULONG_PTR count = 2;
    ULONG_PTR pages[2] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count, pages) && count == 2;
    auto* base = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, 2 * kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped = allocated && base && XMemMapPhysicalPages(base, 2, pages) == base;
    CHECK(mapped, "two physical pages mapped into a reservation");
    if (!mapped) return 1;
    std::memset(base, kFill, 2 * kPage);
    std::memset(const_cast<uint8_t*>(g.mapped_readback()), 0, kReadback);

    // 1. Memory a placed buffer covers when the writes are recorded.
    uint8_t* const p_at = base + 0x2000;
    void* p = g.placed(p_at, 4096);
    uint8_t* const one = p_at + 0x100;
    // 2. Memory with no buffer yet: the buffer the copy reads is placed after the writes.
    uint8_t* const two = base + kPage + 0x3300;
    if (p) {
        g.writes(one, 0);
        g.writes(two, 1);
        void* q = g.placed(two - 0x300, 4096);
        g.global_uav_barrier();
        g.copy_out(p, 0x100, 0, 32);
        if (q) g.copy_out(q, 0x300, 256, 32);
        CHECK(g.run(), "the list with the writes and the copies completes");
        if (const uint8_t* got = g.mapped_readback()) {
            check_values("case 1, read by a copy later in the list", got, 0);
            if (q) check_values("case 2, read by a copy later in the list", got + 256, 1);
        } else {
            CHECK(false, "the readback buffer maps");
        }
        // 3. Title memory, once the list has run (the CPU path stores the values too, by then).
        Sleep(200);
        check_values("case 1, title memory after the list", one, 0);
        check_values("case 2, title memory after the list", two, 1);
        CHECK(not_fill(one - 64, 64) == 0 && not_fill(one + 32, 64) == 0, "case 3: the bytes around case 1's values are untouched");
        CHECK(not_fill(two - 64, 64) == 0 && not_fill(two + 32, 64) == 0, "case 3: the bytes around case 2's values are untouched");
        if (q) slot<ReleaseFn>(q, kRelease)(q);
    }

    // 4. A two-queue handshake in unified memory.
    void* queue1 = nullptr;
    slot<CreateQueueXFn>(g.dev, kDevCreateCommandQueueX)(g.dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue1);
    void* hs_allocators[2] = {};
    void* hs_lists[2] = {};
    for (int i = 0; i < 2; ++i) {
        slot<CreateAllocatorFn>(g.dev, kDevCreateCommandAllocator)(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                                   &hs_allocators[i]);
        if (hs_allocators[i]) {
            slot<CreateListXFn>(g.dev, kDevCreateCommandListX)(g.dev, &ldesc, hs_allocators[i], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                                               &hs_lists[i]);
        }
    }
    CHECK(queue1 && hs_lists[0] && hs_lists[1], "case 4: second queue and lists");
    if (queue1 && hs_lists[0] && hs_lists[1]) {
        auto* cells = reinterpret_cast<volatile uint64_t*>(base + 0x8000);
        for (int i = 0; i < 3; ++i) cells[i] = 0;
        const auto va = [&](int i) { return static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<uintptr_t>(cells + i)); };
        slot<Write64BopFn>(hs_lists[0], kListWrite64Bop)(hs_lists[0], va(0), 1, 0, 0);
        slot<Wait64Fn>(hs_lists[0], kListWait64)(hs_lists[0], va(1), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, 0);
        slot<Write64BopFn>(hs_lists[0], kListWrite64Bop)(hs_lists[0], va(2), 1, 0, 0);
        CHECK(slot<CloseFn>(hs_lists[0], kListClose)(hs_lists[0]) == S_OK, "case 4: list on queue 0 Close");
        slot<Wait64Fn>(hs_lists[1], kListWait64)(hs_lists[1], va(0), D3D12_COMPARISON_FUNC_GREATER_EQUAL, 1, 0);
        slot<Write64BopFn>(hs_lists[1], kListWrite64Bop)(hs_lists[1], va(1), 1, 0, 0);
        CHECK(slot<CloseFn>(hs_lists[1], kListClose)(hs_lists[1]) == S_OK, "case 4: list on queue 1 Close");
        const ULONGLONG t0 = GetTickCount64();
        slot<ExecuteFn>(g.queue, kQueueExecuteCommandLists)(g.queue, 1, &hs_lists[0]);
        slot<ExecuteFn>(queue1, kQueueExecuteCommandLists)(queue1, 1, &hs_lists[1]);
        while (cells[2] != 1 && GetTickCount64() - t0 < 3000) Sleep(1);
        const ULONGLONG took = GetTickCount64() - t0;
        CHECK(cells[0] == 1 && cells[1] == 1 && cells[2] == 1, "case 4: the handshake did not complete within 3 s (F=%llu G=%llu H=%llu)",
              static_cast<unsigned long long>(cells[0]), static_cast<unsigned long long>(cells[1]),
              static_cast<unsigned long long>(cells[2]));
        std::printf("case 4 handshake: %llu ms\n", static_cast<unsigned long long>(took));
        // Both queues idle before their lists are released.
        for (void* q : {g.queue, queue1}) {
            slot<QueueSignalFn>(q, kQueueSignal)(q, g.fence, ++g.value);
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (slot<FenceEventFn>(g.fence, kFenceSetEventOnCompletion)(g.fence, g.value, done) == S_OK) WaitForSingleObject(done, 15000);
            CloseHandle(done);
        }
    }
    for (int i = 1; i >= 0; --i) {
        if (hs_lists[i]) slot<ReleaseFn>(hs_lists[i], kRelease)(hs_lists[i]);
        if (hs_allocators[i]) slot<ReleaseFn>(hs_allocators[i], kRelease)(hs_allocators[i]);
    }
    if (queue1) slot<ReleaseFn>(queue1, kRelease)(queue1);

    // 5. A CPU-stored write, then a write to unified memory, then long GPU work.
    {
        auto* plain = static_cast<volatile uint64_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        auto* unified = reinterpret_cast<volatile uint64_t*>(base + 0x9000);
        D3D12_HEAP_PROPERTIES default_heap{};
        default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        constexpr UINT64 kBusy = 64ull << 20;
        const D3D12_RESOURCE_DESC busy_desc = buffer_desc(kBusy);
        void* busy[2] = {};
        for (void*& b : busy) {
            slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource)(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &busy_desc,
                                                                        D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &b);
        }
        CHECK(plain && busy[0] && busy[1], "case 5: setup");
        if (plain && busy[0] && busy[1]) {
            *plain = 0;
            *unified = 0;
            const auto va = [](volatile uint64_t* at) { return static_cast<D3D12_GPU_VIRTUAL_ADDRESS>(reinterpret_cast<uintptr_t>(at)); };
            slot<Write64BopFn>(g.list, kListWrite64Bop)(g.list, va(plain), 1, 0, 0);
            slot<Write64BopFn>(g.list, kListWrite64Bop)(g.list, va(unified), 1, 0, 0);
            for (int i = 0; i < 16; ++i) {
                slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, busy[i & 1], 0, busy[(i + 1) & 1], 0, kBusy);
                g.global_uav_barrier();
            }
            CHECK(slot<CloseFn>(g.list, kListClose)(g.list) == S_OK, "case 5: Close");
            void* lists[] = {g.list};
            slot<ExecuteFn>(g.queue, kQueueExecuteCommandLists)(g.queue, 1, lists);
            const ULONGLONG t0 = GetTickCount64();
            while (*unified != 1 && GetTickCount64() - t0 < 5000) {
            }
            const uint64_t first = *plain;   // read the moment the second value is seen
            CHECK(*unified == 1, "case 5: the second write never landed");
            CHECK(first == 1, "case 5: the write recorded second was visible while the first was not (first=%llu)",
                  static_cast<unsigned long long>(first));
            slot<QueueSignalFn>(g.queue, kQueueSignal)(g.queue, g.fence, ++g.value);
            HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (slot<FenceEventFn>(g.fence, kFenceSetEventOnCompletion)(g.fence, g.value, done) == S_OK) WaitForSingleObject(done, 15000);
            CloseHandle(done);
            slot<ResetFn>(g.list, kListReset)(g.list, g.allocator, nullptr);
        }
        for (void* b : busy) {
            if (b) slot<ReleaseFn>(b, kRelease)(b);
        }
    }

    const std::string log = read_log();
    if (!log.empty()) {
        CHECK(log.find("are recorded in the command list") != std::string::npos, "the shim says it records the writes in the list");
        CHECK(log.find("not satisfied after 10 s") == std::string::npos, "case 4: no wait ran into the 10 s release");
    } else {
        std::printf("note: no BX_LOG_FILE; the log check did not run\n");
    }

    for (void* object : {p, g.readback, g.fence, g.list, g.allocator, g.queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    slot<ReleaseFn>(g.dev, kRelease)(g.dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_gpu_write_in_list (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_gpu_write_in_list (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
