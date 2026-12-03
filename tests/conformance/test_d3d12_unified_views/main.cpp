/*
 * Conformance test: unified title memory for views of buffers (#817, shims/d3d12_xs/unified_memory.h).
 *
 * Contract (the console's memory model; authorized GDK documentation of CreatePlacedResourceX,
 * CreatePlacedRawShaderResourceViewX and CreatePlacedRawUnorderedAccessViewX): a buffer view of
 * title memory shows the memory at its address when the GPU runs. What the title wrote there after
 * it made the view, with no Map, is what a shader reads through the view; what a shader writes
 * through a view is in the title's memory; this holds for any element size and wherever in a page
 * the view starts; and making other views of the same memory changes nothing about a view.
 *
 * A host that wraps memory in a buffer does so from a 16 KiB host page, and a view counts whole
 * elements from the start of its buffer. That gives the shim three cases, all present here:
 *   t0  16-byte elements 0x1230 bytes into a 64 KiB page: whole from the start of the page;
 *   t1  12-byte elements 0x1240 bytes into a page: whole only from two host pages before the page
 *       (0x1240 + 0x8000 = 12 * 3120), so its buffer starts in the page before, another mapping;
 *   t2  32-byte elements at an address that is 16 mod 32: whole from no host page. Its view is of
 *       a copy made when the view is made (the limit translation by copy has), so it is checked
 *       only for showing the right elements of what was in memory then;
 *   t3  12-byte elements of a placed buffer that starts 0x1240 bytes into a page, from element 5;
 *   u1  12-byte elements 0x1240 bytes into a page, written by the shader.
 * The shader (shaders/views.hlsl, compiled by the official DXC release) runs one thread per
 * element: it copies element i of t0..t3 into 16 words of the output buffer u0 (a placed buffer on
 * a page boundary, read back with a GPU copy) and writes element i of u1.
 *
 * Checked, with expected values made here:
 *   1. the title rewrites the memory of t0, t1 and t3 after the views were made: the shader reads
 *      the new elements, each at its place;
 *   2. t2 shows the elements that were in memory when its view was made;
 *   3. the elements written through u1 are in title memory at their places, and the bytes before
 *      and after them are unchanged;
 *   4. after views of other shapes were made over the memory of t0, t1, t3 and u1, and 80
 *      submissions passed, the first views still show the memory (rewritten once more);
 *   5. the title maps another physical page at the first page (XMemMapPhysicalPages): a view of
 *      it made afterwards shows the new page, and t1, whose buffer starts in that page but whose
 *      memory is the second page, still shows its memory;
 *   6. the shim logs the memory of these views as wrapped, for t1 from 0x8000 bytes before its
 *      page (the view lies 0x9240 bytes into its buffer), and only t2 as made on a copy.
 * Under translation by copy checks 1, 3 and 4 fail: a view's copy is made when the view is made.
 *
 * Skips, by name, on a host that cannot wrap memory in a buffer (found here from the host itself).
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 11 CreateComputePipelineState, 14 CreateDescriptorHeap, 15 GetDescriptorHandleIncrementSize,
 * 16 CreateRootSignature, 18 CreateShaderResourceView, 19 CreateUnorderedAccessView,
 * 27 CreateCommittedResource, 36 CreateFence, 44 CreatePlacedResourceX, 48 CreateCommandQueueX,
 * 70 CreatePlacedRawShaderResourceViewX, 71 CreatePlacedRawUnorderedAccessViewX,
 * 73 CreateCommandListX; resource 8 Map, 9 Unmap; descriptor heap
 * 9 GetCPUDescriptorHandleForHeapStart, 10 GetGPUDescriptorHandleForHeapStart; command list 9 Close,
 * 10 Reset, 14 Dispatch, 15 CopyBufferRegion, 25 SetPipelineState, 32 SetDescriptorHeaps,
 * 33 SetComputeRootSignature, 35 SetComputeRootDescriptorTable; queue 10 ExecuteCommandLists,
 * 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "shaders/views.h"   // g_views_cs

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
constexpr int kDevCreateCommandAllocator = 9, kDevCreateComputePipelineState = 11, kDevCreateDescriptorHeap = 14;
constexpr int kDevGetDescriptorHandleIncrementSize = 15, kDevCreateRootSignature = 16, kDevCreateShaderResourceView = 18;
constexpr int kDevCreateUnorderedAccessView = 19, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreatePlacedResourceX = 44, kDevCreateCommandQueueX = 48, kDevCreatePlacedRawSrvX = 70;
constexpr int kDevCreatePlacedRawUavX = 71, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9, kHeapGetCpuStart = 9, kHeapGetGpuStart = 10;
constexpr int kListClose = 9, kListReset = 10, kListDispatch = 14, kListCopyBufferRegion = 15, kListSetPipelineState = 25;
constexpr int kListSetDescriptorHeaps = 32, kListSetComputeRootSignature = 33, kListSetComputeRootDescriptorTable = 35;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;
constexpr uint8_t kFill = 0xA5;
constexpr UINT kElements = 8;            // elements each view shows, and threads dispatched
constexpr UINT kOutWords = 16;           // words of u0 per thread
constexpr UINT64 kOutBytes = kElements * kOutWords * 4;
constexpr UINT kBufferElements = 32;     // 12-byte elements in the placed buffer of t3
constexpr UINT kFirstOfBuffer = 5;       // t3 starts at this element of it
constexpr int kFlush = 80;               // submissions after which the shim has released what it replaced

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            ++g_failed;                                                                   \
            std::fprintf(stderr, "FAIL: test_d3d12_unified_views:%d: ", __LINE__);        \
            std::fprintf(stderr, __VA_ARGS__);                                            \
            std::fprintf(stderr, "\n");                                                   \
        }                                                                                 \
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
// The Xbox view descriptions: the PC description, then the address of the memory viewed.
struct SrvDescX {
    D3D12_SHADER_RESOURCE_VIEW_DESC pc;
    uint64_t location;
};
struct UavDescX {
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc;
    uint64_t location;
};
static_assert(sizeof(SrvDescX) == 48 && sizeof(UavDescX) == 48, "Xbox view description: PC description, then the location");

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using CreateAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const ListDescX*, void*, void*, REFIID, void**);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using IncrementFn = UINT(STDMETHODCALLTYPE*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CpuStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using GpuStartFn = D3D12_GPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateComputeFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateSrvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateUavFn = void(STDMETHODCALLTYPE*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateRawViewXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using DispatchFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

D3D12_RESOURCE_DESC buffer_desc(UINT64 width, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = width;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

// Word `w` of element `e` of the data set `seed`: no two (seed, e, w) of the test share a value.
uint32_t word(unsigned seed, UINT e, UINT w) { return (seed << 24) | (e << 8) | w | 0x00800000u; }
void write_elements(uint8_t* at, UINT elements, UINT words, unsigned seed) {
    for (UINT e = 0; e < elements; ++e) {
        for (UINT w = 0; w < words; ++w) {
            const uint32_t v = word(seed, e, w);
            std::memcpy(at + (static_cast<size_t>(e) * words + w) * 4, &v, 4);
        }
    }
}
size_t not_fill(const uint8_t* at, size_t n) {
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) count += at[i] != kFill;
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

struct Gpu {
    void* dev = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    void* readback = nullptr;
    void* root = nullptr;
    void* pso = nullptr;
    void* heap = nullptr;
    void* out = nullptr;
    UINT64 value = 0;

    // Runs what the list holds and waits for it; the list is ready for more afterwards.
    bool run() {
        if (slot<CloseFn>(list, kListClose)(list) != S_OK) return false;
        void* lists[] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
        if (slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, ++value) != S_OK) return false;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool waited = slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, value, done) == S_OK &&
                            WaitForSingleObject(done, 20000) == WAIT_OBJECT_0;
        CloseHandle(done);
        return waited && slot<ResetFn>(list, kListReset)(list, allocator, nullptr) == S_OK;
    }
    // One thread per element through the table of views, then u0 copied out: its words, or null.
    const uint32_t* dispatch() {
        slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
        slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, &heap);
        slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, slot<GpuStartFn>(heap, kHeapGetGpuStart)(heap));
        slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
        slot<DispatchFn>(list, kListDispatch)(list, kElements, 1, 1);
        if (!run()) return nullptr;
        slot<CopyRegionFn>(list, kListCopyBufferRegion)(list, readback, 0, out, 0, kOutBytes);
        if (!run()) return nullptr;
        void* mapped = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kOutBytes)};
        if (slot<MapFn>(readback, kResMap)(readback, 0, &all, &mapped) != S_OK) return nullptr;
        const D3D12_RANGE none{0, 0};
        slot<UnmapFn>(readback, kResUnmap)(readback, 0, &none);
        return static_cast<const uint32_t*>(mapped);   // title memory of the readback buffer: stays valid
    }
};

/* How many of the eight elements the output shows wrongly for a view of `words`-word elements whose
   words are at `column` of each thread's 16, given the data set and the first element it shows.
   `only` picks single words of the element (t2 copies words 0 and 7). */
unsigned wrong_elements(const uint32_t* out, UINT column, UINT words, unsigned seed, UINT first, const UINT* only = nullptr) {
    unsigned wrong = 0;
    for (UINT i = 0; i < kElements; ++i) {
        bool ok = true;
        for (UINT w = 0; w < words; ++w) {
            ok = ok && out[i * kOutWords + column + w] == word(seed, first + i, only ? only[w] : w);
        }
        wrong += ok ? 0 : 1;
    }
    return wrong;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "1");
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    Gpu g;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &g.dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_unified_views: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_unified_views: this host cannot wrap memory in a buffer "
                    "(ID3D12Device13::OpenExistingHeapFromAddress1 with a size); views of title memory stay copies\n");
        return 77;
    }
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(
                                 reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    if (!serialize) {
        std::printf("SKIP: test_d3d12_unified_views: no root-signature serializer in this bottle\n");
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
    const D3D12_RESOURCE_DESC staging = buffer_desc(kPage);
    slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource)(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &staging,
                                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &g.readback);

    // One table: t0..t3, then u0 and u1.
    const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 4}};
    D3D12_ROOT_PARAMETER params[1] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {2, ranges};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0.NumParameters = 1;
    root_desc.Desc_1_0.pParameters = params;
    ID3DBlob* root_blob = nullptr;
    hr = serialize(&root_desc, &root_blob, nullptr);
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(g.dev, kDevCreateRootSignature)(g.dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                                __uuidof(ID3D12RootSignature), &g.root);
    }
    CHECK(hr == S_OK && g.root, "CreateRootSignature(one table: four SRVs, two UAVs) hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = static_cast<ID3D12RootSignature*>(g.root);
    pso_desc.CS = {g_views_cs, sizeof(g_views_cs)};
    hr = g.root ? slot<CreateComputeFn>(g.dev, kDevCreateComputePipelineState)(g.dev, &pso_desc, __uuidof(ID3D12PipelineState), &g.pso)
                : E_FAIL;
    CHECK(hr == S_OK && g.pso, "CreateComputePipelineState(views.hlsl) hr=0x%08lx", static_cast<unsigned long>(hr));
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    slot<CreateHeapFn>(g.dev, kDevCreateDescriptorHeap)(g.dev, &heap_desc, __uuidof(ID3D12DescriptorHeap), &g.heap);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !g.readback || !g.root || !g.pso || !g.heap) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_views: setup\n");
        return 1;
    }
    const UINT step = slot<IncrementFn>(g.dev, kDevGetDescriptorHandleIncrementSize)(g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE table = slot<CpuStartFn>(g.heap, kHeapGetCpuStart)(g.heap);
    const auto entry = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{table.ptr + static_cast<SIZE_T>(i) * step}; };

    // Title memory as a title makes it: physical pages mapped into a mappable reservation, one
    // mapping per 64 KiB page.
    constexpr ULONG_PTR kPages = 6;
    ULONG_PTR count = kPages + 1;   // one more, mapped later in place of the first (check 5)
    ULONG_PTR pages[kPages + 1] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count, pages) && count == kPages + 1;
    auto* base =
        static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, kPages * kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped = allocated && base && XMemMapPhysicalPages(base, kPages, pages) == base;
    CHECK(mapped, "six physical pages mapped into a reservation");
    if (!mapped) return 1;
    std::memset(base, kFill, kPages * kPage);

    uint8_t* const fits_at = base + 0 * kPage + 0x1230;       // t0: 16-byte elements
    uint8_t* const earlier_at = base + 1 * kPage + 0x1240;    // t1: 12-byte elements
    uint8_t* const misfit_at = base + 2 * kPage + 0x1250;     // t2: 32-byte elements
    uint8_t* const buffer_at = base + 3 * kPage + 0x1240;     // the placed buffer of t3: 12-byte elements
    uint8_t* const written_at = base + 4 * kPage + 0x1240;    // u1: 12-byte elements
    uint8_t* const out_at = base + 5 * kPage;                 // u0, on a page boundary
    // What is in memory when the views are made.
    write_elements(fits_at, kElements, 4, 1);
    write_elements(earlier_at, kElements, 3, 2);
    write_elements(misfit_at, kElements, 8, 3);
    write_elements(buffer_at, kBufferElements, 3, 4);

    auto raw_srv = slot<CreateRawViewXFn>(g.dev, kDevCreatePlacedRawSrvX);
    auto raw_uav = slot<CreateRawViewXFn>(g.dev, kDevCreatePlacedRawUavX);
    const auto srv_of = [](uint8_t* at, UINT first, UINT elements, UINT stride) {
        SrvDescX d{};
        d.pc.Format = DXGI_FORMAT_UNKNOWN;
        d.pc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.pc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.pc.Buffer.FirstElement = first;
        d.pc.Buffer.NumElements = elements;
        d.pc.Buffer.StructureByteStride = stride;
        d.location = reinterpret_cast<uintptr_t>(at);
        return d;
    };
    const auto uav_of = [](uint8_t* at, UINT first, UINT elements, UINT stride) {
        UavDescX d{};
        d.pc.Format = DXGI_FORMAT_UNKNOWN;
        d.pc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.pc.Buffer.FirstElement = first;
        d.pc.Buffer.NumElements = elements;
        d.pc.Buffer.StructureByteStride = stride;
        d.location = reinterpret_cast<uintptr_t>(at);
        return d;
    };
    // t1 before anything else: the shim logs the first memory it wraps for a view, with where the
    // view lies in it (check 6).
    {
        const D3D12_RESOURCE_DESC memory = buffer_desc(kElements * 12);
        const SrvDescX view = srv_of(earlier_at, 0, kElements, 12);
        raw_srv(g.dev, &memory, &view, entry(1));
    }

    auto placed = slot<CreatePlacedXFn>(g.dev, kDevCreatePlacedResourceX);
    void* buffer = nullptr;
    const D3D12_RESOURCE_DESC of_buffer = buffer_desc(kBufferElements * 12);
    hr = placed(g.dev, reinterpret_cast<uintptr_t>(buffer_at), &of_buffer, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &buffer);
    CHECK(hr == S_OK && buffer, "CreatePlacedResourceX of the buffer t3 views hr=0x%08lx", static_cast<unsigned long>(hr));
    const D3D12_RESOURCE_DESC of_out = buffer_desc(kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    hr = placed(g.dev, reinterpret_cast<uintptr_t>(out_at), &of_out, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &g.out);
    CHECK(hr == S_OK && g.out, "CreatePlacedResourceX of the output buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!buffer || !g.out) return 1;

    {
        const D3D12_RESOURCE_DESC memory = buffer_desc(kElements * 16);
        const SrvDescX view = srv_of(fits_at, 0, kElements, 16);
        raw_srv(g.dev, &memory, &view, entry(0));
    }
    {
        const D3D12_RESOURCE_DESC memory = buffer_desc(kElements * 32);
        const SrvDescX view = srv_of(misfit_at, 0, kElements, 32);
        raw_srv(g.dev, &memory, &view, entry(2));
    }
    {
        const SrvDescX view = srv_of(nullptr, kFirstOfBuffer, kElements, 12);
        slot<CreateSrvFn>(g.dev, kDevCreateShaderResourceView)(g.dev, buffer, &view.pc, entry(3));
    }
    {
        const UavDescX view = uav_of(nullptr, 0, kElements * kOutWords, 4);
        slot<CreateUavFn>(g.dev, kDevCreateUnorderedAccessView)(g.dev, g.out, nullptr, &view.pc, entry(4));
    }
    {
        const D3D12_RESOURCE_DESC memory = buffer_desc(kElements * 12, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const UavDescX view = uav_of(written_at, 0, kElements, 12);
        raw_uav(g.dev, &memory, &view, entry(5));
    }

    // 1. Rewritten after the views were made, with no Map: the shader reads the new elements.
    write_elements(fits_at, kElements, 4, 11);
    write_elements(earlier_at, kElements, 3, 12);
    write_elements(buffer_at, kBufferElements, 3, 14);
    const uint32_t* out = g.dispatch();
    CHECK(out != nullptr, "the dispatch through the views completes");
    static const UINT kMisfitWords[2] = {0, 7};
    if (out) {
        unsigned marks = 0;
        for (UINT i = 0; i < kElements; ++i) marks += out[i * kOutWords + 12] == 0x600D0000u + i ? 1 : 0;
        CHECK(marks == kElements, "every thread wrote its mark into the output buffer (%u of %u)", marks, kElements);
        CHECK(wrong_elements(out, 0, 4, 11, 0) == 0,
              "t0 (16-byte elements, whole from the page start) shows what the title wrote after making the view (%u of %u elements differ; "
              "element 0 word 0 is 0x%08x, written 0x%08x, at view creation 0x%08x)",
              wrong_elements(out, 0, 4, 11, 0), kElements, out[0], word(11, 0, 0), word(1, 0, 0));
        CHECK(wrong_elements(out, 4, 3, 12, 0) == 0,
              "t1 (12-byte elements, whole only from an earlier host page) shows what the title wrote after making the view (%u of %u "
              "elements differ; element 0 word 0 is 0x%08x, written 0x%08x, at view creation 0x%08x)",
              wrong_elements(out, 4, 3, 12, 0), kElements, out[4], word(12, 0, 0), word(2, 0, 0));
        CHECK(wrong_elements(out, 9, 3, 14, kFirstOfBuffer) == 0,
              "t3 (12-byte elements of a placed buffer, from element 5) shows what the title wrote after making the view (%u of %u "
              "elements differ; element 0 word 0 is 0x%08x, written 0x%08x, at view creation 0x%08x)",
              wrong_elements(out, 9, 3, 14, kFirstOfBuffer), kElements, out[9], word(14, kFirstOfBuffer, 0), word(4, kFirstOfBuffer, 0));
        // 2. The view that fits no host page shows the elements that were there when it was made.
        CHECK(wrong_elements(out, 7, 2, 3, 0, kMisfitWords) == 0,
              "t2 (32-byte elements at an address that is 16 mod 32) shows the right elements (%u of %u differ; element 0 word 0 is "
              "0x%08x, expected 0x%08x)",
              wrong_elements(out, 7, 2, 3, 0, kMisfitWords), kElements, out[7], word(3, 0, 0));
    }
    // 3. Written through u1: in title memory, element by element, and nowhere else.
    {
        unsigned wrong = 0;
        for (UINT i = 0; i < kElements; ++i) {
            uint32_t got[3];
            std::memcpy(got, written_at + i * 12, sizeof(got));
            const bool ok = got[0] == 0xA0000000u + i && got[1] == ~word(12, i, 1) && got[2] == word(14, kFirstOfBuffer + i, 2) + 1u;
            wrong += ok ? 0 : 1;
        }
        uint32_t first = 0;
        std::memcpy(&first, written_at, 4);
        CHECK(wrong == 0, "title memory shows the elements the shader wrote through u1 (%u of %u differ; the first word is 0x%08x, written 0x%08x)",
              wrong, kElements, first, 0xA0000000u);
        CHECK(not_fill(written_at - 0x1240, 0x1240) == 0 && not_fill(written_at + kElements * 12, kPage - 0x1240 - kElements * 12) == 0,
              "the page around u1's elements is unchanged (%zu bytes before them and %zu after them changed)",
              not_fill(written_at - 0x1240, 0x1240), not_fill(written_at + kElements * 12, kPage - 0x1240 - kElements * 12));
        // The buffers of t1 and u1 start 0x8000 bytes before their pages, in the second half of the
        // pages before; the test keeps nothing there.
        CHECK(not_fill(base + 0x8000, 0x8000) == 0 && not_fill(base + 3 * kPage + 0x8000, 0x8000) == 0,
              "the host pages before the views' pages, which their buffers start in, are unchanged (%zu and %zu bytes changed)",
              not_fill(base + 0x8000, 0x8000), not_fill(base + 3 * kPage + 0x8000, 0x8000));
    }

    // 4. Other views over the same memory, of other shapes, then enough submissions for the shim to
    //    release whatever it replaced: the first views still show the memory.
    {
        const D3D12_RESOURCE_DESC memory = buffer_desc(64);
        const SrvDescX over_fits = srv_of(fits_at + 16, 0, 16, 4);
        raw_srv(g.dev, &memory, &over_fits, entry(8));
        const SrvDescX over_earlier = srv_of(earlier_at + 16, 0, 4, 16);
        raw_srv(g.dev, &memory, &over_earlier, entry(9));
        const SrvDescX over_buffer = srv_of(buffer_at + 32, 0, 16, 4);
        raw_srv(g.dev, &memory, &over_buffer, entry(10));
        const D3D12_RESOURCE_DESC writable = buffer_desc(64, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const UavDescX over_written = uav_of(written_at + 16, 0, 16, 4);
        raw_uav(g.dev, &writable, &over_written, entry(11));
    }
    bool flushed = true;
    for (int i = 0; i < kFlush && flushed; ++i) flushed = g.run();
    CHECK(flushed, "%d submissions after the other views complete", kFlush);
    write_elements(fits_at, kElements, 4, 21);
    write_elements(earlier_at, kElements, 3, 22);
    write_elements(buffer_at, kBufferElements, 3, 24);
    std::memset(written_at, kFill, kElements * 12);
    out = flushed ? g.dispatch() : nullptr;
    CHECK(out != nullptr, "the dispatch through the first views completes after other views of the memory were made");
    if (out) {
        CHECK(wrong_elements(out, 0, 4, 21, 0) == 0, "t0 still shows its memory (%u of %u elements differ; element 0 word 0 is 0x%08x, written 0x%08x)",
              wrong_elements(out, 0, 4, 21, 0), kElements, out[0], word(21, 0, 0));
        CHECK(wrong_elements(out, 4, 3, 22, 0) == 0, "t1 still shows its memory (%u of %u elements differ; element 0 word 0 is 0x%08x, written 0x%08x)",
              wrong_elements(out, 4, 3, 22, 0), kElements, out[4], word(22, 0, 0));
        CHECK(wrong_elements(out, 9, 3, 24, kFirstOfBuffer) == 0,
              "t3 still shows its buffer (%u of %u elements differ; element 0 word 0 is 0x%08x, written 0x%08x)",
              wrong_elements(out, 9, 3, 24, kFirstOfBuffer), kElements, out[9], word(24, kFirstOfBuffer, 0));
        unsigned wrong = 0;
        for (UINT i = 0; i < kElements; ++i) {
            uint32_t got[3];
            std::memcpy(got, written_at + i * 12, sizeof(got));
            wrong += got[0] == 0xA0000000u + i && got[1] == ~word(22, i, 1) && got[2] == word(24, kFirstOfBuffer + i, 2) + 1u ? 0 : 1;
        }
        CHECK(wrong == 0, "u1 still writes title memory (%u of %u elements differ)", wrong, kElements);
    }

    // 5. The title maps another page at the first page, where t0's memory is and where the buffer
    //    of t1 starts. A view of the new page made now shows the new page; t1, whose own memory is
    //    the second page, still shows that.
    const bool remapped = XMemMapPhysicalPages(base, 1, &pages[kPages]) == base;
    CHECK(remapped, "another physical page mapped at the first page");
    if (remapped) {
        std::memset(base, kFill, kPage);
        write_elements(fits_at, kElements, 4, 31);
        write_elements(earlier_at, kElements, 3, 32);
        const D3D12_RESOURCE_DESC memory = buffer_desc(kElements * 16);
        const SrvDescX view = srv_of(fits_at, 0, kElements, 16);
        raw_srv(g.dev, &memory, &view, entry(0));
        out = g.dispatch();
        CHECK(out != nullptr, "the dispatch after the remap completes");
        if (out) {
            CHECK(wrong_elements(out, 0, 4, 31, 0) == 0,
                  "a view of the newly mapped page shows the new page (%u of %u elements differ; element 0 word 0 is 0x%08x, written 0x%08x)",
                  wrong_elements(out, 0, 4, 31, 0), kElements, out[0], word(31, 0, 0));
            CHECK(wrong_elements(out, 4, 3, 32, 0) == 0,
                  "t1 still shows its memory after the page its buffer starts in was replaced (%u of %u elements differ; element 0 word 0 "
                  "is 0x%08x, written 0x%08x)",
                  wrong_elements(out, 4, 3, 32, 0), kElements, out[4], word(32, 0, 0));
        }
    }

    // 6. What the shim says it did.
    const std::string log = read_log();
    if (!log.empty()) {
        CHECK(log.find("the host can wrap title memory in a buffer") != std::string::npos, "the shim found the host able to wrap memory");
        char first_view[160];
        std::snprintf(first_view, sizeof(first_view), "is wrapped for a view of 12-byte elements at 0x%llx, which lies %u bytes into it",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(earlier_at)), 0x1240 + 0x8000);
        CHECK(log.find(first_view) != std::string::npos,
              "the buffer for t1 is the title's memory and starts two host pages before the page of the view (\"%s\")", first_view);
        // Exactly one view is made on a copy, and it is t2.
        char misfit_view[120];
        std::snprintf(misfit_view, sizeof(misfit_view), "a view of 32-byte elements at 0x%llx (%u bytes) is made on a copy",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(misfit_at)), kElements * 32);
        size_t copies = 0;
        for (size_t pos = log.find("is made on a copy"); pos != std::string::npos; pos = log.find("is made on a copy", pos + 1)) ++copies;
        CHECK(copies == 1 && log.find(misfit_view) != std::string::npos, "only t2 is made on a copy (%zu views were; \"%s\")", copies,
              misfit_view);
        CHECK(log.find("is copied, not shared") == std::string::npos, "no memory the shim tried to wrap was refused");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {buffer, g.out, g.heap, g.pso, g.root, g.readback, g.fence, g.list, g.allocator, g.queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    if (root_blob) root_blob->Release();
    slot<ReleaseFn>(g.dev, kRelease)(g.dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_views (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_unified_views (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
