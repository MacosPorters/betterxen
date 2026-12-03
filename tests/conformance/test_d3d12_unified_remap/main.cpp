/*
 * Conformance test: operations that name a unified placed buffer after the title mapped another
 * page under it (#866, follow-up to #843; shims/d3d12_xs/unified_operands.cpp).
 *
 * Contract (the console's memory model, authorized GDK documentation of CreatePlacedResourceX and
 * XMemMapPhysicalPages; PC Direct3D 12 documentation of each method): a buffer a title places at a
 * GPU address is the memory mapped at that address. When the title maps another physical page
 * there, a command recorded afterwards that names the buffer with an offset reads or writes the
 * new page.
 *
 * With BX_UNIFIED_MEMORY=1 (set here) the buffer's host buffer is the title's memory over the old
 * page, and the shim marks it stale when the page is replaced. Each operation below must resolve
 * the buffer to the page mapped now. Without that it uses the old page, and its check here fails.
 *
 * One 64 KiB placed buffer `d` over one page. The old page and the new page hold different values
 * at each offset below (written here, before and after the remap). After the remap, one list:
 *   1. CopyTextureRegion from a placed footprint at d+0x0000 into a texture, and the texture back
 *      to a readback buffer: the texture holds the new page's bytes;
 *   2. CopyTextureRegionX from the texture into a placed footprint at d+0x1000: the bytes are in
 *      the new page;
 *   3. ResolveQueryData of an empty occlusion query into d+0x2000: eight zero bytes in the new page;
 *   4. SetPredication(d+0x3000, EQUAL_ZERO) over a copy: the new page holds 1 (the copy runs), the
 *      old page 0 (it would be skipped);
 *   5. AtomicCopyBufferUINT / UINT64 from d+0x4000 / d+0x4200 to d+0x4100 / d+0x4300: the new
 *      page's source values land in the new page;
 *   6. a UAV made after the remap with its counter at d+0x5000 (new page 0, old page 100), used
 *      by a dispatch of 64 threads that each increment it: the new page's counter becomes 64;
 *   7. ExecuteIndirect of one dispatch with its arguments at d+0x6000 and its count at d+0x600C
 *      (old page: (2, 1, 1) and a count of 0; new page: (1, 1, 1) and a count of 1), counting its
 *      threads on a UAV counter in a plain buffer: 64. Old arguments and new count would give 128,
 *      old count 0. Every value either page holds is bounded.
 * 3, 4 and 5 each first check that the host does the operation at all on a buffer that was not
 * remapped; where it does not, the case is reported as not checked (not as passed).
 * Also logged by the shim: the remap under the live buffer, and no unified_operand_unavailable.
 *
 * Not checked (stated limit): a command recorded before the remap and executed after it.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 11 CreateComputePipelineState, 14 CreateDescriptorHeap, 16 CreateRootSignature,
 * 15 GetDescriptorHandleIncrementSize, 19 CreateUnorderedAccessView, 27 CreateCommittedResource,
 * 36 CreateFence, 39 CreateQueryHeap, 41 CreateCommandSignature, 44 CreatePlacedResourceX, 48 CreateCommandQueueX, 73 CreateCommandListX; resource 8 Map,
 * 9 Unmap; descriptor heap 9/10 Get{CPU,GPU}DescriptorHandleForHeapStart; command list 9 Close,
 * 10 Reset, 14 Dispatch, 15 CopyBufferRegion, 16 CopyTextureRegion, 25 SetPipelineState,
 * 26 ResourceBarrier, 28 BeginQuery, 29 EndQuery, 30 ResolveQueryData, 31 SetPredication,
 * 32 SetDescriptorHeaps, 33 SetComputeRootSignature, 35 SetComputeRootDescriptorTable,
 * 61 ExecuteIndirect, 85 CopyTextureRegionX, 107 AtomicCopyBufferUINT, 108 AtomicCopyBufferUINT64; queue
 * 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "counter_cs66.h"   // g_counter_cs66: DXC 1.9.2609 output of counter_cs66.hlsl, [numthreads(64,1,1)]

extern "C" {
__declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid, void** ppv);
__declspec(dllimport) HRESULT WINAPI D3D12SerializeVersionedRootSignature(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc,
                                                                          ID3DBlob** blob, ID3DBlob** error);
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemMapPhysicalPages(PVOID, ULONG_PTR, PULONG_PTR);
}

// ID3D12Device13 (public DirectX headers; the toolchain's header stops at ID3D12Device10), to ask
// the host itself whether it can wrap memory. At file scope on purpose (see unified_memory.cpp).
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
constexpr int kDevGetDescriptorHandleIncrementSize = 15, kDevCreateCommandSignature = 41;
constexpr int kDevCreateRootSignature = 16, kDevCreateUnorderedAccessView = 19, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateQueryHeap = 39, kDevCreatePlacedResourceX = 44;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9, kHeapGetCpuStart = 9, kHeapGetGpuStart = 10;
constexpr int kListClose = 9, kListReset = 10, kListDispatch = 14, kListCopyBufferRegion = 15, kListCopyTextureRegion = 16;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListBeginQuery = 28, kListEndQuery = 29;
constexpr int kListResolveQueryData = 30, kListSetPredication = 31, kListSetDescriptorHeaps = 32;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootDescriptorTable = 35, kListCopyTextureRegionX = 85;
constexpr int kListAtomicCopyUint = 107, kListAtomicCopyUint64 = 108, kListExecuteIndirect = 61;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;
constexpr uint8_t kFill = 0xA5;
constexpr UINT kTexWidth = 64, kTexHeight = 4, kRowPitch = 256, kTexBytes = kRowPitch * kTexHeight;
constexpr UINT kOutWords = 512;   // the counter kernel writes Out[counter]: both pages' counters stay below

// Offsets in the placed buffer (one per case) and in the readback buffer.
constexpr UINT64 kTexSrc = 0x0000, kTexDst = 0x1000, kQuery = 0x2000, kPredicate = 0x3000;
constexpr UINT64 kAtomicSrc32 = 0x4000, kAtomicDst32 = 0x4100, kAtomicSrc64 = 0x4200, kAtomicDst64 = 0x4300, kCounter = 0x5000;
constexpr UINT64 kIndirect = 0x6000;   // three arguments, then the count
constexpr UINT64 kRbTexture = 0x0000, kRbQueryControl = 0x1000, kRbPredControl = 0x2000, kRbPredicated = 0x3000;
constexpr UINT64 kRbAtomicControl = 0x4000, kRbIndirectCounter = 0x5000;
// In the upload buffer: a pattern to copy, then zeros (a predicate of 0), then atomic sources.
constexpr UINT64 kUpPattern = 0x0000, kUpZero = 0x1000, kUpAtomic = 0x2000;
constexpr uint32_t kOld32 = 0x11111111u, kNew32 = 0x22222222u, kControl32 = 0x33333333u;
constexpr uint64_t kOld64 = 0x1111111144444444ull, kNew64 = 0x2222222255555555ull;
constexpr uint32_t kOldCounter = 100;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                   \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "FAIL: test_d3d12_unified_remap:%d: ", __LINE__);         \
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
struct UavDescX {
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc;
    uint64_t location;
};
using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using CreateAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const ListDescX*, void*, void*, REFIID, void**);
using CreateComputeFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using IncrementFn = UINT(STDMETHODCALLTYPE*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CreateSignatureFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, void*, REFIID, void**);
using ExecuteIndirectFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT, void*, UINT64, void*, UINT64);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateUavFn = void(STDMETHODCALLTYPE*)(void*, void*, void*, const UavDescX*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using CreateQueryHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_QUERY_HEAP_DESC*, REFIID, void**);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using CpuStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using GpuStartFn = D3D12_GPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using DispatchFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using CopyTextureFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CopyTextureXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                                const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*, UINT);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using BarrierFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using QueryFn = void(STDMETHODCALLTYPE*)(void*, void*, D3D12_QUERY_TYPE, UINT);
using ResolveQueryFn = void(STDMETHODCALLTYPE*)(void*, void*, D3D12_QUERY_TYPE, UINT, UINT, void*, UINT64);
using PredicationFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, D3D12_PREDICATION_OP);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using AtomicCopyFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT, void* const*,
                                              const D3D12_SUBRESOURCE_RANGE_UINT64*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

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

uint8_t pattern(UINT64 i, unsigned seed) { return static_cast<uint8_t>(i * 29 + seed * 53 + (i >> 7) * 3 + 1); }
void fill(uint8_t* at, UINT64 n, unsigned seed) {
    for (UINT64 i = 0; i < n; ++i) at[i] = pattern(i, seed);
}
UINT64 wrong(const uint8_t* at, UINT64 n, unsigned seed) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += at[i] != pattern(i, seed);
    return count;
}
UINT64 not_value(const uint8_t* at, UINT64 n, uint8_t value) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += at[i] != value;
    return count;
}
template <typename T>
T load(const uint8_t* at) {
    T v;
    std::memcpy(&v, at, sizeof(v));
    return v;
}
template <typename T>
void store(uint8_t* at, T v) {
    std::memcpy(at, &v, sizeof(v));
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
    UINT64 value = 0;

    // Runs what the list holds and waits up to 10 s; the list is ready for more afterwards.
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
    void barrier(void* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = static_cast<ID3D12Resource*>(resource);
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);
    }
    void copy(void* dst, UINT64 dst_offset, void* src, UINT64 src_offset, UINT64 bytes) {
        slot<CopyRegionFn>(list, kListCopyBufferRegion)(list, dst, dst_offset, src, src_offset, bytes);
    }
};

D3D12_TEXTURE_COPY_LOCATION footprint(void* buffer, UINT64 offset) {
    D3D12_TEXTURE_COPY_LOCATION l{};
    l.pResource = static_cast<ID3D12Resource*>(buffer);
    l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    l.PlacedFootprint.Offset = offset;
    l.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UINT, kTexWidth, kTexHeight, 1, kRowPitch};
    return l;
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
        std::printf("SKIP: test_d3d12_unified_remap: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_unified_remap: this host cannot wrap memory in a buffer "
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

    // The counter kernel: one table with one UAV (u0).
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{};
    rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rsd.Desc_1_0.NumParameters = 1;
    rsd.Desc_1_0.pParameters = &param;
    ID3DBlob* blob = nullptr;
    void* root = nullptr;
    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&rsd, &blob, nullptr)) && blob) {
        slot<CreateRootFn>(g.dev, kDevCreateRootSignature)(g.dev, 0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                           __uuidof(ID3D12RootSignature), &root);
        blob->Release();
    }
    void* pso = nullptr;
    if (root) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        cd.CS = {g_counter_cs66, sizeof(g_counter_cs66)};
        slot<CreateComputeFn>(g.dev, kDevCreateComputePipelineState)(g.dev, &cd, __uuidof(ID3D12PipelineState), &pso);
    }
    void* heap = nullptr;
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    slot<CreateHeapFn>(g.dev, kDevCreateDescriptorHeap)(g.dev, &heap_desc, __uuidof(ID3D12DescriptorHeap), &heap);
    void* queries = nullptr;
    const D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2, 0};
    slot<CreateQueryHeapFn>(g.dev, kDevCreateQueryHeap)(g.dev, &query_desc, __uuidof(ID3D12QueryHeap), &queries);
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC sd{};
    sd.ByteStride = 12;
    sd.NumArgumentDescs = 1;
    sd.pArgumentDescs = &arg;
    void* signature = nullptr;
    slot<CreateSignatureFn>(g.dev, kDevCreateCommandSignature)(g.dev, &sd, nullptr, __uuidof(ID3D12CommandSignature), &signature);

    D3D12_HEAP_PROPERTIES default_heap{}, upload_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    auto committed = slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource);
    const D3D12_RESOURCE_DESC staging = buffer_desc(kPage);
    const D3D12_RESOURCE_DESC out_desc = buffer_desc(kOutWords * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = kTexWidth;
    tex_desc.Height = kTexHeight;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    tex_desc.SampleDesc.Count = 1;
    void* upload = nullptr;
    void* readback = nullptr;
    void* control = nullptr;   // a default buffer that is not title memory, for the controls
    void* out = nullptr;
    void* texture = nullptr;
    void* out2 = nullptr;      // case 7's output; its counter lies in `counter`
    void* counter = nullptr;
    const D3D12_RESOURCE_DESC counter_desc = buffer_desc(4096);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &out_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), &out2);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &counter_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &counter);
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &upload);
    committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &control);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &out_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, __uuidof(ID3D12Resource), &out);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &texture);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !root || !pso || !heap || !queries || !signature || !out2 || !counter || !upload || !readback || !control || !out ||
        !texture) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_remap: setup (root %p pso %p heap %p queries %p)\n", root, pso, heap, queries);
        return 1;
    }
    {
        void* mapped = nullptr;
        if (slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &mapped) == S_OK && mapped) {
            auto* u = static_cast<uint8_t*>(mapped);
            std::memset(u, 0, kPage);
            fill(u + kUpPattern, 256, 7);
            store<uint32_t>(u + kUpAtomic, kControl32);
            slot<UnmapFn>(upload, kResUnmap)(upload, 0, nullptr);
        }
        if (slot<MapFn>(readback, kResMap)(readback, 0, nullptr, &mapped) == S_OK && mapped) {
            std::memset(mapped, kFill, kPage);
            slot<UnmapFn>(readback, kResUnmap)(readback, 0, nullptr);
        }
    }

    // Title memory: a physical page mapped into a mappable reservation, a buffer placed over all of
    // it, and the old page's values. Then another physical page mapped there, with the new values.
    ULONG_PTR count = 2;
    ULONG_PTR pages[2] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count, pages) && count == 2;
    auto* base = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped = allocated && base && XMemMapPhysicalPages(base, 1, &pages[0]) == base;
    CHECK(mapped, "a physical page mapped into a reservation");
    if (!mapped) return 1;
    void* d = nullptr;
    const D3D12_RESOURCE_DESC d_desc = buffer_desc(kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    hr = slot<CreatePlacedXFn>(g.dev, kDevCreatePlacedResourceX)(g.dev, reinterpret_cast<uintptr_t>(base), &d_desc,
                                                                 D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), &d);
    CHECK(hr == S_OK && d, "CreatePlacedResourceX over the page hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!d) return 1;
    std::memset(base, kFill, kPage);
    fill(base + kTexSrc, kTexBytes, 1);
    store<uint64_t>(base + kPredicate, 0);
    store<uint32_t>(base + kAtomicSrc32, kOld32);
    store<uint64_t>(base + kAtomicSrc64, kOld64);
    store<uint32_t>(base + kCounter, kOldCounter);
    const uint32_t old_indirect[4] = {2, 1, 1, 0}, new_indirect[4] = {1, 1, 1, 1};
    std::memcpy(base + kIndirect, old_indirect, sizeof(old_indirect));

    CHECK(XMemMapPhysicalPages(base, 1, &pages[1]) == base, "another physical page mapped at the buffer's address");
    std::memset(base, kFill, kPage);   // into the new page
    fill(base + kTexSrc, kTexBytes, 2);
    store<uint64_t>(base + kPredicate, 1);
    store<uint32_t>(base + kAtomicSrc32, kNew32);
    store<uint64_t>(base + kAtomicSrc64, kNew64);
    store<uint32_t>(base + kCounter, 0);
    std::memcpy(base + kIndirect, new_indirect, sizeof(new_indirect));

    // 1 and 2: texture copies through placed footprints in the buffer.
    {
        const D3D12_TEXTURE_COPY_LOCATION tex{static_cast<ID3D12Resource*>(texture), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        const D3D12_TEXTURE_COPY_LOCATION from_d = footprint(d, kTexSrc);
        slot<CopyTextureFn>(g.list, kListCopyTextureRegion)(g.list, &tex, 0, 0, 0, &from_d, nullptr);
        g.barrier(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_TEXTURE_COPY_LOCATION to_rb = footprint(readback, kRbTexture);
        slot<CopyTextureFn>(g.list, kListCopyTextureRegion)(g.list, &to_rb, 0, 0, 0, &tex, nullptr);
        const D3D12_TEXTURE_COPY_LOCATION to_d = footprint(d, kTexDst);
        slot<CopyTextureXFn>(g.list, kListCopyTextureRegionX)(g.list, &to_d, 0, 0, 0, &tex, nullptr, 0);
    }
    // 3: an empty occlusion query resolved into the buffer, and (control) into a plain buffer.
    {
        auto begin = slot<QueryFn>(g.list, kListBeginQuery);
        auto end = slot<QueryFn>(g.list, kListEndQuery);
        begin(g.list, queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
        end(g.list, queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
        begin(g.list, queries, D3D12_QUERY_TYPE_OCCLUSION, 1);
        end(g.list, queries, D3D12_QUERY_TYPE_OCCLUSION, 1);
        auto resolve = slot<ResolveQueryFn>(g.list, kListResolveQueryData);
        resolve(g.list, queries, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, d, kQuery);
        resolve(g.list, queries, D3D12_QUERY_TYPE_OCCLUSION, 1, 1, readback, kRbQueryControl);
    }
    // 4: predicated copies. Control: a predicate of 0 (EQUAL_ZERO) skips its copy. Then the
    // predicate in the buffer: 1 in the new page, so its copy runs.
    {
        auto predicate = slot<PredicationFn>(g.list, kListSetPredication);
        predicate(g.list, upload, kUpZero, D3D12_PREDICATION_OP_EQUAL_ZERO);
        g.copy(readback, kRbPredControl, upload, kUpPattern, 256);
        predicate(g.list, d, kPredicate, D3D12_PREDICATION_OP_EQUAL_ZERO);
        g.copy(readback, kRbPredicated, upload, kUpPattern, 256);
        predicate(g.list, nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }
    // 5: atomic copies within the buffer, and (control) from upload memory to a plain buffer.
    {
        slot<AtomicCopyFn>(g.list, kListAtomicCopyUint)(g.list, control, 0, upload, kUpAtomic, 0, nullptr, nullptr);
        slot<AtomicCopyFn>(g.list, kListAtomicCopyUint)(g.list, d, kAtomicDst32, d, kAtomicSrc32, 0, nullptr, nullptr);
        slot<AtomicCopyFn>(g.list, kListAtomicCopyUint64)(g.list, d, kAtomicDst64, d, kAtomicSrc64, 0, nullptr, nullptr);
        g.barrier(control, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.copy(readback, kRbAtomicControl, control, 0, 4);
    }
    // 6: a UAV made now, with its counter in the buffer, and a dispatch that counts 64 threads.
    {
        UavDescX view{};
        view.pc.Format = DXGI_FORMAT_UNKNOWN;
        view.pc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        view.pc.Buffer.NumElements = kOutWords;
        view.pc.Buffer.StructureByteStride = 4;
        view.pc.Buffer.CounterOffsetInBytes = kCounter;
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu = slot<CpuStartFn>(heap, kHeapGetCpuStart)(heap);
        slot<CreateUavFn>(g.dev, kDevCreateUnorderedAccessView)(g.dev, out, d, &view, cpu);
        slot<SetHeapsFn>(g.list, kListSetDescriptorHeaps)(g.list, 1, &heap);
        slot<SetObjectFn>(g.list, kListSetComputeRootSignature)(g.list, root);
        slot<SetObjectFn>(g.list, kListSetPipelineState)(g.list, pso);
        slot<SetTableFn>(g.list, kListSetComputeRootDescriptorTable)(g.list, 0, slot<GpuStartFn>(heap, kHeapGetGpuStart)(heap));
        slot<DispatchFn>(g.list, kListDispatch)(g.list, 1, 1, 1);
    }
    // 7: an indirect dispatch whose arguments and count lie in the buffer; its threads are counted
    // on a counter in a plain buffer, set to 0 first.
    {
        const UINT step = slot<IncrementFn>(g.dev, kDevGetDescriptorHandleIncrementSize)(g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        UavDescX view{};
        view.pc.Format = DXGI_FORMAT_UNKNOWN;
        view.pc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        view.pc.Buffer.NumElements = kOutWords;
        view.pc.Buffer.StructureByteStride = 4;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = slot<CpuStartFn>(heap, kHeapGetCpuStart)(heap);
        cpu.ptr += step;
        slot<CreateUavFn>(g.dev, kDevCreateUnorderedAccessView)(g.dev, out2, counter, &view, cpu);
        g.copy(counter, 0, upload, kUpZero, 4);
        g.barrier(counter, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = slot<GpuStartFn>(heap, kHeapGetGpuStart)(heap);
        gpu.ptr += step;
        slot<SetTableFn>(g.list, kListSetComputeRootDescriptorTable)(g.list, 0, gpu);
        slot<ExecuteIndirectFn>(g.list, kListExecuteIndirect)(g.list, signature, 1, d, kIndirect, d, kIndirect + 12);
        g.barrier(counter, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g.copy(readback, kRbIndirectCounter, counter, 0, 4);
    }
    const bool ran = g.run();
    CHECK(ran, "the list with every operation completed within 10 s");
    if (!ran) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_remap (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }

    void* rb_mapped = nullptr;
    const D3D12_RANGE all{0, kPage};
    const bool rb_ok = slot<MapFn>(readback, kResMap)(readback, 0, &all, &rb_mapped) == S_OK && rb_mapped;
    CHECK(rb_ok, "the readback buffer maps");
    if (!rb_ok) return 1;
    const auto* rb = static_cast<const uint8_t*>(rb_mapped);

    // 1, 2.
    CHECK(wrong(rb + kRbTexture, kTexBytes, 2) == 0,
          "CopyTextureRegion from a placed footprint in the remapped buffer reads the new page (%llu of %u bytes differ; %llu match the old page)",
          static_cast<unsigned long long>(wrong(rb + kRbTexture, kTexBytes, 2)), kTexBytes,
          static_cast<unsigned long long>(kTexBytes - wrong(rb + kRbTexture, kTexBytes, 1)));
    CHECK(wrong(base + kTexDst, kTexBytes, 2) == 0,
          "CopyTextureRegionX into a placed footprint in the remapped buffer writes the new page (%llu of %u bytes differ)",
          static_cast<unsigned long long>(wrong(base + kTexDst, kTexBytes, 2)), kTexBytes);
    CHECK(not_value(base + kTexDst + kTexBytes, 256, kFill) == 0, "and nothing after the footprint");
    // 3.
    if (load<uint64_t>(rb + kRbQueryControl) == 0) {
        CHECK(load<uint64_t>(base + kQuery) == 0 && not_value(base + kQuery + 8, 8, kFill) == 0,
              "ResolveQueryData into the remapped buffer writes the new page (0x%016llx there)",
              static_cast<unsigned long long>(load<uint64_t>(base + kQuery)));
    } else {
        std::printf("note: the host does not resolve an empty occlusion query to 0 (control 0x%016llx); ResolveQueryData not checked\n",
                    static_cast<unsigned long long>(load<uint64_t>(rb + kRbQueryControl)));
    }
    // 4.
    if (not_value(rb + kRbPredControl, 256, kFill) == 0) {
        CHECK(wrong(rb + kRbPredicated, 256, 7) == 0,
              "SetPredication reads the predicate from the new page (1: the copy ran; %llu of 256 bytes differ)",
              static_cast<unsigned long long>(wrong(rb + kRbPredicated, 256, 7)));
    } else {
        std::printf("note: the host does not skip a copy predicated on 0; SetPredication not checked\n");
    }
    // 5.
    if (load<uint32_t>(rb + kRbAtomicControl) == kControl32) {
        CHECK(load<uint32_t>(base + kAtomicDst32) == kNew32, "AtomicCopyBufferUINT copies the new page's value into the new page (0x%08x)",
              load<uint32_t>(base + kAtomicDst32));
        CHECK(load<uint64_t>(base + kAtomicDst64) == kNew64,
              "AtomicCopyBufferUINT64 copies the new page's value into the new page (0x%016llx)",
              static_cast<unsigned long long>(load<uint64_t>(base + kAtomicDst64)));
    } else {
        std::printf("note: the host's AtomicCopyBufferUINT did not copy (control 0x%08x); atomic copies not checked\n",
                    load<uint32_t>(rb + kRbAtomicControl));
    }
    // 6.
    CHECK(load<uint32_t>(base + kCounter) == 64, "the UAV counter in the remapped buffer is the new page's: 0 + 64 threads = %u (old page held %u)",
          load<uint32_t>(base + kCounter), kOldCounter);
    // 7.
    CHECK(load<uint32_t>(rb + kRbIndirectCounter) == 64,
          "ExecuteIndirect reads its arguments and count from the new page: 1 group of 64 threads counted (%u)",
          load<uint32_t>(rb + kRbIndirectCounter));
    const D3D12_RANGE none{0, 0};
    slot<UnmapFn>(readback, kResUnmap)(readback, 0, &none);

    const std::string log = read_log();
    if (!log.empty()) {
        CHECK(log.find("the title mapped other pages at") != std::string::npos, "the shim learned of the remap under the live buffer");
        CHECK(log.find("unified_operand_unavailable") == std::string::npos, "no operation was skipped");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {d, texture, out, out2, counter, signature, control, readback, upload, queries, heap, pso, root, g.fence, g.list, g.allocator, g.queue}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    slot<ReleaseFn>(g.dev, kRelease)(g.dev);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_remap (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_unified_remap (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
