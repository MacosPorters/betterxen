/*
 * Conformance test: an indirect dispatch whose arguments lie in unified title memory (#824).
 *
 * Contract (the console's memory model, authorized GDK documentation of CreatePlacedResourceX and
 * ExecuteIndirect; PC Direct3D 12 documentation of ExecuteIndirect): the GPU reads an indirect
 * command's arguments from the buffer's memory when the command executes. With a buffer the title
 * placed in its own memory, that is the title's memory: what the CPU wrote there before the
 * submission, or what earlier GPU work in the same list wrote there.
 *
 * Seen on the target build on Mullion: an ExecuteIndirect whose arguments the host read straight
 * from a buffer over imported memory never finished, though they held (16, 1, 1). Without a fix
 * this test's first submission does not complete within 10 s.
 *
 * BX_INDIRECT_COPY=0 turns the shim's copy off, so the host reads the arguments where they are: run
 * that way, this test measures the host itself, and case 3 shows whether it sees such a write. Case 4
 * (the shim read the arguments through a buffer of its own) then fails by design.
 *
 * Checked, with expected values computed here (fill_cs66: word i = f(i), the documented kernel):
 *   1. arguments (3, 1, 1) written by the CPU into title memory after the buffer was placed: the
 *      dispatch writes exactly words 0..191 and leaves 192..255 as they were;
 *   2. arguments (2, 1, 1) copied into the same buffer by the GPU earlier in the same list: the
 *      dispatch writes exactly words 0..127;
 *   3. (strict with BX_TEST_ALIAS_VISIBLE=1, on a host with dttdrv/mullion#438; a note otherwise)
 *      arguments (2, 1, 1) copied by the GPU through a second buffer the title placed at the same
 *      address (its own host buffer over the same pages), then an aliasing barrier to the argument
 *      buffer: the dispatch writes exactly words 0..127. A write through one host buffer must be
 *      seen by an indirect read through another over the same memory; on the title, arguments are
 *      written by earlier GPU work, which may reach the memory through another host buffer than
 *      the one the indirect read names (#824);
 *   4. the shim logs that it read the arguments through a buffer of its own.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 11 CreateComputePipelineState, 16 CreateRootSignature, 27 CreateCommittedResource, 36 CreateFence,
 * 41 CreateCommandSignature, 44 CreatePlacedResourceX, 48 CreateCommandQueueX, 73 CreateCommandListX;
 * resource 8 Map, 9 Unmap, 11 GetGPUVirtualAddress; command list 9 Close, 10 Reset,
 * 15 CopyBufferRegion, 25 SetPipelineState, 26 ResourceBarrier, 33 SetComputeRootSignature,
 * 45 SetComputeRootUnorderedAccessView, 61 ExecuteIndirect; queue 10 ExecuteCommandLists, 16 Signal;
 * fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "fill_cs66.h"   // g_fill_cs66: DXC 1.9.2609 output of fill_cs66.hlsl, [numthreads(64,1,1)]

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
constexpr int kDevCreateCommandAllocator = 9, kDevCreateComputePipelineState = 11, kDevCreateRootSignature = 16;
constexpr int kDevCreateCommittedResource = 27, kDevCreateFence = 36, kDevCreateCommandSignature = 41;
constexpr int kDevCreatePlacedResourceX = 44, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9, kResGetGpuVirtualAddress = 11;
constexpr int kListClose = 9, kListReset = 10, kListCopyBufferRegion = 15, kListSetPipelineState = 25;
constexpr int kListResourceBarrier = 26, kListSetComputeRootSignature = 33, kListSetComputeRootUav = 45;
constexpr int kListExecuteIndirect = 61;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;
constexpr UINT kWords = 256;
constexpr uint32_t kUntouched = 0xC0FFEE00u;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                   \
    do {                                                                                   \
        ++g_checks;                                                                        \
        if (!(cond)) {                                                                     \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "FAIL: test_d3d12_unified_indirect:%d: ", __LINE__);      \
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
using CreateComputeFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateSignatureFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, void*, REFIID, void**);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using GetVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using BarrierFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using SetRootVaFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using ExecuteIndirectFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT, void*, UINT64, void*, UINT64);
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

// fill_cs66.hlsl, computed here: word i of the output.
uint32_t expected_word(uint32_t i) {
    uint32_t v = i * 0x9E3779B1u;
    v ^= v >> 15;
    return v + 0x01234567u;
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
};

/* Words of `out` as the GPU sees them: copied to the readback buffer and mapped. */
bool read_words(Gpu& g, void* out, void* readback, uint32_t* words) {
    slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, readback, 0, out, 0, kWords * 4);
    if (!g.run()) return false;
    void* mapped = nullptr;
    const D3D12_RANGE all{0, kWords * 4};
    if (slot<MapFn>(readback, kResMap)(readback, 0, &all, &mapped) != S_OK || !mapped) return false;
    std::memcpy(words, mapped, kWords * 4);
    const D3D12_RANGE none{0, 0};
    slot<UnmapFn>(readback, kResUnmap)(readback, 0, &none);
    return true;
}

/* How many of words[0..written) differ from the kernel and of words[written..) from kUntouched. */
UINT mismatches(const uint32_t* words, UINT written) {
    UINT wrong = 0;
    for (UINT i = 0; i < kWords; ++i) wrong += words[i] != (i < written ? expected_word(i) : kUntouched);
    return wrong;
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
        std::printf("SKIP: test_d3d12_unified_indirect: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_unified_indirect: this host cannot wrap memory in a buffer "
                    "(ID3D12Device13::OpenExistingHeapFromAddress1 with a size); argument buffers in title memory stay copies\n");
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

    // Root signature: one root UAV (u0); the kernel; a signature of one dispatch, stride 12.
    D3D12_ROOT_PARAMETER uav{};
    uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{};
    rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rsd.Desc_1_0.NumParameters = 1;
    rsd.Desc_1_0.pParameters = &uav;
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
        cd.CS = {g_fill_cs66, sizeof(g_fill_cs66)};
        slot<CreateComputeFn>(g.dev, kDevCreateComputePipelineState)(g.dev, &cd, __uuidof(ID3D12PipelineState), &pso);
    }
    D3D12_INDIRECT_ARGUMENT_DESC arg{};
    arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC sd{};
    sd.ByteStride = 12;
    sd.NumArgumentDescs = 1;
    sd.pArgumentDescs = &arg;
    void* signature = nullptr;
    slot<CreateSignatureFn>(g.dev, kDevCreateCommandSignature)(g.dev, &sd, nullptr, __uuidof(ID3D12CommandSignature), &signature);

    // Output buffers (one per case), their initial words, and readback.
    D3D12_HEAP_PROPERTIES default_heap{}, upload_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    auto committed = slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource);
    const D3D12_RESOURCE_DESC out_desc = buffer_desc(kWords * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const D3D12_RESOURCE_DESC small = buffer_desc(kWords * 4);
    const D3D12_RESOURCE_DESC staging = buffer_desc(kWords * 8);   // initial words, then GPU-side arguments
    void* out1 = nullptr;
    void* out2 = nullptr;
    void* out3 = nullptr;
    void* upload = nullptr;
    void* readback = nullptr;
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &out_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &out1);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &out_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &out2);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &out_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &out3);
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &upload);
    committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &small, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !root || !pso || !signature || !out1 || !out2 || !out3 || !upload || !readback) {
        std::fprintf(stderr, "FAIL: test_d3d12_unified_indirect: setup (root %p pso %p signature %p)\n", root, pso, signature);
        return 1;
    }
    {
        // Upload: kUntouched in the first kWords words; the GPU-side arguments (2, 1, 1) right after.
        void* mapped = nullptr;
        if (slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &mapped) == S_OK && mapped) {
            auto* w = static_cast<uint32_t*>(mapped);
            for (UINT i = 0; i < kWords; ++i) w[i] = kUntouched;
            w[kWords] = 2;
            w[kWords + 1] = 1;
            w[kWords + 2] = 1;
            slot<UnmapFn>(upload, kResUnmap)(upload, 0, nullptr);
        }
    }

    // Title memory as a title makes it, and an argument buffer placed in it at a page offset.
    // BX_TEST_LARGE=1: a 32 MiB argument buffer with the arguments 20 MiB in, as the target build's.
    char large_v[4] = {};
    const bool large = GetEnvironmentVariableA("BX_TEST_LARGE", large_v, sizeof(large_v)) == 1 && large_v[0] == '1';
    const ULONG_PTR pages_wanted = large ? 512 : 1;
    const UINT64 region = large ? (20ull << 20) : 0;   // where in the buffer the arguments lie
    ULONG_PTR count = pages_wanted;
    static ULONG_PTR page_list[512] = {};
    const bool allocated = XMemAllocatePhysicalPages(0, &count, page_list) && count == pages_wanted;
    auto* base = static_cast<uint8_t*>(XMemVirtualAlloc(nullptr, pages_wanted * kPage, MEM_RESERVE | kMem64KPages,
                                                         kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped = allocated && base && XMemMapPhysicalPages(base, pages_wanted, page_list) == base;
    CHECK(mapped, "%lu physical page(s) mapped into a reservation", static_cast<unsigned long>(pages_wanted));
    if (!mapped) return 1;
    std::memset(base, 0, pages_wanted * kPage);
    uint8_t* const buffer_at = base + 0x340;
    uint8_t* args_at = buffer_at + region;
    void* args = nullptr;
    const D3D12_RESOURCE_DESC args_desc = buffer_desc(large ? pages_wanted * kPage - 0x340 : 256);
    hr = slot<CreatePlacedXFn>(g.dev, kDevCreatePlacedResourceX)(g.dev, reinterpret_cast<uintptr_t>(buffer_at), &args_desc,
                                                                 D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, nullptr, __uuidof(ID3D12Resource),
                                                                 &args);
    CHECK(hr == S_OK && args, "CreatePlacedResourceX of the argument buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!args) return 1;

    auto dispatch = [&](void* out, UINT64 args_offset) {
        slot<SetObjectFn>(g.list, kListSetComputeRootSignature)(g.list, root);
        slot<SetObjectFn>(g.list, kListSetPipelineState)(g.list, pso);
        slot<SetRootVaFn>(g.list, kListSetComputeRootUav)(g.list, 0, slot<GetVaFn>(out, kResGetGpuVirtualAddress)(out));
        slot<ExecuteIndirectFn>(g.list, kListExecuteIndirect)(g.list, signature, 1, args, args_offset, nullptr, 0);
    };
    uint32_t words[kWords] = {};

    // 1. Arguments written by the CPU into title memory, after the buffer was placed, with no Map.
    const uint32_t cpu_args[3] = {3, 1, 1};
    std::memcpy(args_at + 12, cpu_args, sizeof(cpu_args));
    slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, out1, 0, upload, 0, kWords * 4);
    g.barrier(out1, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch(out1, region + 12);
    g.barrier(out1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const bool ran1 = g.run();
    CHECK(ran1, "the indirect dispatch with CPU-written arguments in title memory completed within 10 s");
    if (!ran1) {
        std::printf("FAIL: test_d3d12_unified_indirect (%d of %d checks passed)\n", g_checks - g_failed, g_checks);
        return 1;
    }
    CHECK(read_words(g, out1, readback, words) && mismatches(words, 192) == 0,
          "3 groups ran: words 0..191 written, 192..255 untouched (%u wrong)", mismatches(words, 192));

    // 2. Arguments copied into the same buffer by the GPU earlier in the same list.
    std::memcpy(args_at + 64, cpu_args, sizeof(cpu_args));   // what the CPU last wrote there: 3 groups
    slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, out2, 0, upload, 0, kWords * 4);
    g.barrier(args, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_DEST);
    slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, args, region + 64, upload, kWords * 4, 12);
    g.barrier(args, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    g.barrier(out2, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch(out2, region + 64);
    g.barrier(out2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    CHECK(g.run(), "the indirect dispatch with GPU-written arguments completed within 10 s");
    CHECK(read_words(g, out2, readback, words) && mismatches(words, 128) == 0,
          "the GPU's arguments were read, not the CPU's: 2 groups ran, words 0..127 written (%u wrong)", mismatches(words, 128));
    uint32_t now[3] = {};
    std::memcpy(now, args_at + 64, sizeof(now));
    CHECK(now[0] == 2 && now[1] == 1 && now[2] == 1, "title memory holds the GPU's arguments (%u, %u, %u)", now[0], now[1], now[2]);

    // 3. Arguments copied by the GPU through another buffer placed at the same address.
    void* alias = nullptr;
    hr = slot<CreatePlacedXFn>(g.dev, kDevCreatePlacedResourceX)(g.dev, reinterpret_cast<uintptr_t>(buffer_at), &args_desc,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &alias);
    CHECK(hr == S_OK && alias, "CreatePlacedResourceX of a second buffer at the same address hr=0x%08lx", static_cast<unsigned long>(hr));
    if (alias) {
        std::memcpy(args_at + 128, cpu_args, sizeof(cpu_args));   // what the CPU last wrote there: 3 groups
        slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, out3, 0, upload, 0, kWords * 4);
        slot<CopyRegionFn>(g.list, kListCopyBufferRegion)(g.list, alias, region + 128, upload, kWords * 4, 12);
        g.barrier(alias, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        D3D12_RESOURCE_BARRIER aliasing{};
        aliasing.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
        aliasing.Aliasing.pResourceBefore = static_cast<ID3D12Resource*>(alias);
        aliasing.Aliasing.pResourceAfter = static_cast<ID3D12Resource*>(args);
        slot<BarrierFn>(g.list, kListResourceBarrier)(g.list, 1, &aliasing);
        g.barrier(out3, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch(out3, region + 128);
        g.barrier(out3, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        CHECK(g.run(), "the indirect dispatch with arguments written through an aliasing buffer completed within 10 s");
        // The value needs the host to make a write through one buffer over imported memory visible
        // through another after an aliasing barrier (dttdrv/mullion#438) and the shim's barrier
        // (#842): a hard check with BX_TEST_ALIAS_VISIBLE=1 (a host with that fix), a note otherwise.
        char visible[4] = {};
        const bool strict = GetEnvironmentVariableA("BX_TEST_ALIAS_VISIBLE", visible, sizeof(visible)) == 1 && visible[0] == '1';
        const bool read_back = read_words(g, out3, readback, words);
        CHECK(read_back, "case 3's output was read back");
        const bool read_ok = read_back && mismatches(words, 128) == 0;
        if (strict) {
            CHECK(read_ok, "the aliasing buffer's arguments were read: 2 groups ran, words 0..127 written (%u wrong)",
                  mismatches(words, 128));
        } else if (read_back && !read_ok) {
            std::printf("note: case 3 read stale arguments (%u wrong); the host lacks dttdrv/mullion#438 "
                        "(set BX_TEST_ALIAS_VISIBLE=1 on a host with it to check)\n", mismatches(words, 128));
        }
        uint32_t held[3] = {};
        std::memcpy(held, args_at + 128, sizeof(held));
        unsigned written = 0;
        for (UINT i = 0; i < kWords; ++i) written += words[i] != kUntouched;
        std::printf("case 3: title memory holds (%u, %u, %u) after the run; %u of %u words written\n", held[0], held[1], held[2],
                    written, kWords);
    }

    // 4. How the shim read them.
    const std::string log = read_log();
    if (!log.empty()) {
        CHECK(log.find("the host buffer is the title's memory") != std::string::npos, "the argument buffer is the title's memory");
        CHECK(log.find("are copied into this layer's buffer before the host reads them") != std::string::npos,
              "the shim read the arguments through a buffer of its own");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {alias, args, readback, upload, out3, out2, out1, signature, pso, root, g.fence, g.list, g.allocator, g.queue, g.dev}) {
        if (object) slot<ReleaseFn>(object, kRelease)(object);
    }
    std::printf("%s: test_d3d12_unified_indirect (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
