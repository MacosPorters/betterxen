/*
 * Conformance test: console compute shaders using buffer_store_format_xyzw pack and write values
 * into typed UAV buffers according to the bound UAV's DXGI format.
 *
 * Checked, through an Xbox-layout device with BX_CONSOLE_SHADERS=1:
 *   1. R16G16B16A16_FLOAT typed UAV buffer receives IEEE-754 half-float (1.0, 0.5, 0.25, 1.0) at
 *      element 0 and element 1 (stride 8 bytes).
 *   2. R8G8B8A8_UNORM typed UAV buffer receives packed UNORM8 (255, 128, 64, 255) = 0xff4080ff at
 *      element 0 and element 1 (stride 4 bytes).
 *   3. R32G32B32A32_FLOAT typed UAV buffer receives 4 raw float32 dwords (1.0, 0.5, 0.25, 1.0) at
 *      element 0 and element 1 (stride 16 bytes).
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateUnorderedAccessView = 19, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateCommandQueueX = 48, kDevCreateComputePipelineStateX = 62;
constexpr int kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kHeapGetCpuStart = 9, kHeapGetGpuStart = 10;
constexpr int kListClose = 9, kListReset = 10, kListDispatch = 14, kListCopyBufferRegion = 15;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootDescriptorTable = 35;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

/* [numthreads(2,1,1)], DescriptorTable(UAV(u0)) in s4:
 *   s_mov_b32 s20, s4; s_mov_b32 s21, 0; s_load_dwordx4 s[12:15], s[20:21], 0x0;
 *   s_waitcnt lgkmcnt(0);
 *   v_mov_b32 v4, 1.0; v_mov_b32 v5, 0.5; v_mov_b32 v6, 0.25; v_mov_b32 v7, 1.0;
 *   buffer_store_format_xyzw v[4:7], v0, s[12:15], 0 idxen; s_endpgm */
const uint32_t kTypedStoreCs[] = {
    0xbe940304u, 0xbe950380u, 0xf408030au, 0xfa000000u, 0xbf8cc07fu,
    0x7e0802f2u, 0x7e0a02f0u, 0x7e0c02ffu, 0x3e800000u, 0x7e0e02f2u,
    0xe01c2000u, 0x80030400u, 0xbf810000u,
};

int g_checks = 0, g_failed = 0;

#define CHECK(cond, ...)                                                                               \
    do {                                                                                               \
        ++g_checks;                                                                                    \
        if (!(cond)) {                                                                                 \
            ++g_failed;                                                                                \
            std::fprintf(stderr, "FAIL: test_d3d12_console_buffer_store_format:%d: ", __LINE__);       \
            std::fprintf(stderr, __VA_ARGS__);                                                         \
            std::fprintf(stderr, "\n");                                                                \
        }                                                                                              \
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
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapCpuStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using HeapGpuStartFn = D3D12_GPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateUavFn = void(STDMETHODCALLTYPE*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateComputeXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*,
                                                     REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetListFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using ResetAllocFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using DispatchFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using CopyBufferFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }

std::vector<uint8_t> compute_container(const uint32_t* words, size_t count, uint32_t tx, uint32_t ty, uint32_t tz) {
    std::vector<uint8_t> psv0(52, 0);
    put32(psv0, 0, 48);
    put32(psv0, 4 + 36, tx);
    put32(psv0, 4 + 40, ty);
    put32(psv0, 4 + 44, tz);

    const uint32_t code_bytes = static_cast<uint32_t>(count * 4);
    const uint32_t sec1_off = 48;
    const uint32_t sec6_off = 60;
    std::vector<uint8_t> accc(sec6_off + code_bytes, 0);
    std::memcpy(accc.data(), "FSPX", 4);
    put32(accc, 4, 1);
    put32(accc, 8, 2);
    put32(accc, 16, 1);
    put32(accc, 20, sec1_off);
    put32(accc, 24, 12);
    put32(accc, 32, 6);
    put32(accc, 36, sec6_off);
    put32(accc, 40, code_bytes);
    put32(accc, sec1_off, 6);
    put32(accc, sec1_off + 4, 6);
    std::memcpy(accc.data() + sec6_off, words, code_bytes);

    const uint32_t off0 = 40;
    const uint32_t off1 = off0 + 8 + static_cast<uint32_t>(psv0.size());
    const uint32_t total = off1 + 8 + static_cast<uint32_t>(accc.size());
    std::vector<uint8_t> out(total, 0);
    std::memcpy(out.data(), "DXBC", 4);
    put32(out, 20, 1);
    put32(out, 24, total);
    put32(out, 28, 2);
    put32(out, 32, off0);
    put32(out, 36, off1);
    std::memcpy(out.data() + off0, "PSV0", 4);
    put32(out, off0 + 4, static_cast<uint32_t>(psv0.size()));
    std::memcpy(out.data() + off0 + 8, psv0.data(), psv0.size());
    std::memcpy(out.data() + off1, "ACCC", 4);
    put32(out, off1 + 4, static_cast<uint32_t>(accc.size()));
    std::memcpy(out.data() + off1 + 8, accc.data(), accc.size());
    return out;
}

bool make_buffer(void* dev, D3D12_HEAP_TYPE heap_type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                 D3D12_RESOURCE_STATES state, void** out) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap_type;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = bytes;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    rd.Flags = flags;
    return SUCCEEDED(slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
               dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, __uuidof(ID3D12Resource), out)) &&
           *out;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (!LoadLibraryA("dxcompiler.dll")) {
        std::printf("SKIP: test_d3d12_console_buffer_store_format: no dxcompiler.dll beside the shims "
                    "(run with bx-cli run --gdk-libraries)\n");
        return 77;
    }
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE || !dev) {
        std::printf("SKIP: test_d3d12_console_buffer_store_format: host lacks Xbox-layout device (hr=0x%08lx)\n",
                    static_cast<unsigned long>(hr));
        return 77;
    }

    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(reinterpret_cast<void*>(
                                 GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    CHECK(serialize != nullptr, "D3D12SerializeVersionedRootSignature loaded");
    if (!serialize) return 1;

    D3D12_DESCRIPTOR_RANGE1 range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = 0;
    D3D12_ROOT_PARAMETER1 param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs_desc.Desc_1_1.NumParameters = 1;
    rs_desc.Desc_1_1.pParameters = &param;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    CHECK(SUCCEEDED(serialize(&rs_desc, &blob, &err)) && blob, "serialize root signature");
    if (err) err->Release();
    if (!blob) return 1;

    void* root = nullptr;
    CHECK(SUCCEEDED(slot<CreateRootFn>(dev, kDevCreateRootSignature)(
              dev, 0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &root)) &&
              root,
          "CreateRootSignature");
    blob->Release();

    auto container = compute_container(kTypedStoreCs, sizeof(kTypedStoreCs) / sizeof(kTypedStoreCs[0]), 2, 1, 1);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = static_cast<ID3D12RootSignature*>(root);
    pso_desc.CS = {container.data(), container.size()};
    void* pso = nullptr;
    CHECK(SUCCEEDED(slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(
              dev, &pso_desc, 0, nullptr, __uuidof(ID3D12PipelineState), &pso)) &&
              pso,
          "CreateComputePipelineStateX");

    void *queue = nullptr, *alloc = nullptr, *list = nullptr, *fence = nullptr, *heap = nullptr;
    QueueDescX qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    ListDescX ld{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    CHECK(SUCCEEDED(slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qd, __uuidof(ID3D12CommandQueue), &queue)), "queue");
    CHECK(SUCCEEDED(slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                             __uuidof(ID3D12CommandAllocator), &alloc)),
          "alloc");
    CHECK(SUCCEEDED(slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ld, alloc, nullptr,
                                                                     __uuidof(ID3D12GraphicsCommandList), &list)),
          "list");
    CHECK(SUCCEEDED(slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence)),
          "fence");
    CHECK(SUCCEEDED(slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hd, __uuidof(ID3D12DescriptorHeap), &heap)),
          "heap");
    if (g_failed) return 1;

    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    UINT64 fence_val = 0;

    auto run_format = [&](DXGI_FORMAT fmt, UINT elem_bytes, std::vector<uint8_t>& out_bytes) {
        void *uav_buf = nullptr, *rb = nullptr;
        const UINT64 total_bytes = 64;
        CHECK(make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, total_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                          D3D12_RESOURCE_STATE_COMMON, &uav_buf),
              "uav buffer fmt=%d", static_cast<int>(fmt));
        CHECK(make_buffer(dev, D3D12_HEAP_TYPE_READBACK, total_bytes, D3D12_RESOURCE_FLAG_NONE,
                          D3D12_RESOURCE_STATE_COPY_DEST, &rb),
              "readback buffer fmt=%d", static_cast<int>(fmt));
        if (!uav_buf || !rb) return;

        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = fmt;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.FirstElement = 0;
        ud.Buffer.NumElements = static_cast<UINT>(total_bytes / elem_bytes);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu = slot<HeapCpuStartFn>(heap, kHeapGetCpuStart)(heap);
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu = slot<HeapGpuStartFn>(heap, kHeapGetGpuStart)(heap);
        slot<CreateUavFn>(dev, kDevCreateUnorderedAccessView)(dev, uav_buf, nullptr, &ud, cpu);

        if (fence_val > 0) {
            CHECK(SUCCEEDED(slot<ResetAllocFn>(alloc, 8)(alloc)), "reset alloc");
            CHECK(SUCCEEDED(slot<ResetListFn>(list, kListReset)(list, alloc, nullptr)), "reset list");
        }
        void* heaps[1] = {heap};
        slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps);
        slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
        slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, gpu);
        slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
        slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);

        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {static_cast<ID3D12Resource*>(uav_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);
        slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb, 0, uav_buf, 0, total_bytes);
        CHECK(SUCCEEDED(slot<CloseFn>(list, kListClose)(list)), "close list");

        void* lists[1] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
        ++fence_val;
        CHECK(SUCCEEDED(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, fence_val)), "signal");
        CHECK(SUCCEEDED(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, fence_val, ev)), "event");
        CHECK(WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0, "wait fence");

        void* mapped = nullptr;
        CHECK(SUCCEEDED(slot<MapFn>(rb, kResMap)(rb, 0, nullptr, &mapped)) && mapped, "map rb");
        out_bytes.resize(total_bytes);
        if (mapped) std::memcpy(out_bytes.data(), mapped, total_bytes);

        slot<ReleaseFn>(rb, kRelease)(rb);
        slot<ReleaseFn>(uav_buf, kRelease)(uav_buf);
    };

    // 1. R16G16B16A16_FLOAT: (1.0=0x3c00, 0.5=0x3800, 0.25=0x3400, 1.0=0x3c00)
    {
        std::vector<uint8_t> bytes;
        run_format(DXGI_FORMAT_R16G16B16A16_FLOAT, 8, bytes);
        const uint16_t want[4] = {0x3c00, 0x3800, 0x3400, 0x3c00};
        for (int elem = 0; elem < 2; ++elem) {
            uint16_t got[4] = {};
            std::memcpy(got, bytes.data() + elem * 8, 8);
            CHECK(std::memcmp(got, want, 8) == 0,
                  "R16G16B16A16_FLOAT elem %d got %04x %04x %04x %04x want 3c00 3800 3400 3c00", elem, got[0], got[1],
                  got[2], got[3]);
        }
    }

    // 2. R8G8B8A8_UNORM: (255=0xff, 128=0x80, 64=0x40, 255=0xff)
    {
        std::vector<uint8_t> bytes;
        run_format(DXGI_FORMAT_R8G8B8A8_UNORM, 4, bytes);
        for (int elem = 0; elem < 2; ++elem) {
            uint32_t got = 0;
            std::memcpy(&got, bytes.data() + elem * 4, 4);
            CHECK(got == 0xff4080ffu, "R8G8B8A8_UNORM elem %d got 0x%08x want 0xff4080ff", elem, got);
        }
    }

    // 3. R32G32B32A32_FLOAT: (1.0=0x3f800000, 0.5=0x3f000000, 0.25=0x3e800000, 1.0=0x3f800000)
    {
        std::vector<uint8_t> bytes;
        run_format(DXGI_FORMAT_R32G32B32A32_FLOAT, 16, bytes);
        const uint32_t want[4] = {0x3f800000u, 0x3f000000u, 0x3e800000u, 0x3f800000u};
        for (int elem = 0; elem < 2; ++elem) {
            uint32_t got[4] = {};
            std::memcpy(got, bytes.data() + elem * 16, 16);
            CHECK(std::memcmp(got, want, 16) == 0,
                  "R32G32B32A32_FLOAT elem %d got %08x %08x %08x %08x", elem, got[0], got[1], got[2], got[3]);
        }
    }

    CloseHandle(ev);
    slot<ReleaseFn>(heap, kRelease)(heap);
    slot<ReleaseFn>(fence, kRelease)(fence);
    slot<ReleaseFn>(list, kRelease)(list);
    slot<ReleaseFn>(alloc, kRelease)(alloc);
    slot<ReleaseFn>(queue, kRelease)(queue);
    slot<ReleaseFn>(pso, kRelease)(pso);
    slot<ReleaseFn>(root, kRelease)(root);
    slot<ReleaseFn>(dev, kRelease)(dev);

    if (g_failed) {
        std::printf("FAIL: test_d3d12_console_buffer_store_format (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_console_buffer_store_format (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
