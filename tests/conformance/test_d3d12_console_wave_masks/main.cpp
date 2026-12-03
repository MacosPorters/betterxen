/*
 * Conformance test: execution masks in a console compute group of two 64-lane waves. A wave that
 * is not at a block must keep its own saved masks while the other wave runs that block.
 *
 * The shader is an original GFX10.3 wave64 program assembled with public llvm-mc
 * (-mattr=+wavefrontsize64), in a DXBC container with an FSPX v1 ACCC chunk and a PSV0 chunk
 * ([numthreads(128,1,1)]), as in test_d3d12_console_compute. Root signature: one root UAV in s[4:5].
 *
 *   s_mov_b64 s[12:13], exec                both waves save their full mask
 *   v_cmp_gt_u32 vcc, 64, v0                 true in wave 0 (threads 0-63) only
 *   s_and_saveexec_b64 s[10:11], vcc
 *   s_cbranch_execz <restore>                wave 1 has no lanes left and skips the inner block
 *     v_cmp_gt_u32 vcc, 32, v0
 *     s_and_saveexec_b64 s[12:13], vcc       wave 0 only: saves its exec (all 64 lanes)
 *     s_or_b64 exec, exec, s[12:13]
 *   restore: s_or_b64 exec, exec, s[10:11]
 *   s_mov_b64 exec, s[12:13]                 wave 0: its inner saved mask; wave 1: its full mask
 *   u0[4 * v0] = v0 + 1
 *
 * By the RDNA 2 ISA (S_AND_SAVEEXEC_B64: D = EXEC; EXEC = S0 & EXEC; SCC = EXEC != 0), every
 * thread ends with exec set, so all 128 dwords are written: u0[i] = i + 1. Wave 1 never runs the
 * inner s_and_saveexec_b64, so its s[12:13] keeps the full mask. The translation emulates waves in
 * lockstep; before the fix, the inner instruction also overwrote wave 1's s[12:13] (with its
 * forced-off exec) and threads 64-127 wrote nothing.
 *
 * Slots: as test_d3d12_console_wave_masks.
 */
#include <windows.h>
#include <d3d12.h>

#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateRootSignature = 16, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateCommandQueueX = 48, kDevCreateComputePipelineStateX = 62;
constexpr int kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11;
constexpr int kListClose = 9, kListDispatch = 14, kListCopyBufferRegion = 15;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootUnorderedAccessView = 45;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

/* llvm-mc -arch=amdgcn -mcpu=gfx1030 -mattr=+wavefrontsize64 of the program in the header. */
const uint32_t kMaskCs[] = {0xbe8c047eu, 0x7d8800c0u, 0xbe8a246au, 0xbf880003u, 0x7d8800a0u, 0xbe8c246au, 0x88fe0c7eu,
                            0x88fe0a7eu, 0xbefe040cu, 0xbe800304u, 0xbe810305u, 0xbe8203c1u, 0xbe8303ffu, 0x31014facu,
                            0x34020082u, 0x4a040081u, 0xe0701000u, 0x80000201u, 0xbf810000u};
constexpr UINT kThreads = 128;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failed;                                                                      \
            std::fprintf(stderr, "FAIL: test_d3d12_console_wave_masks:%d: ", __LINE__);         \
            std::fprintf(stderr, __VA_ARGS__);                                               \
            std::fprintf(stderr, "\n");                                                      \
        }                                                                                    \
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
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateUavFn = void(STDMETHODCALLTYPE*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
using CopySimpleFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE,
                                             D3D12_DESCRIPTOR_HEAP_TYPE);
using CreateComputeXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*,
                                                     REFIID, void**);
using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetListFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using ResetAllocFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using SetRootConstsFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const void*, UINT);
using SetRootVaFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using DispatchFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using DispatchXFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using CopyBufferFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using CopyTextureFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }

/* Build a DXBC container with a PSV0 chunk ([numthreads]) and an ACCC chunk carrying a 16-byte
 * FSPX v1 section table (section 1 stage=6 compute, section 6 RDNA 2 code). */
std::vector<uint8_t> compute_container(const uint32_t* words, size_t count, uint32_t tx, uint32_t ty, uint32_t tz) {
    // PSV0 payload: u32 info_size (48) + 48 bytes PSVRuntimeInfo2 (numthreads at +36..+48).
    std::vector<uint8_t> psv0(52, 0);
    put32(psv0, 0, 48);
    put32(psv0, 4 + 36, tx);
    put32(psv0, 4 + 40, ty);
    put32(psv0, 4 + 44, tz);

    // ACCC payload: FSPX v1, 2 sections, 16-byte entries.
    const uint32_t code_bytes = static_cast<uint32_t>(count * 4);
    const uint32_t sec1_off = 16 + 2 * 16;   // 48
    const uint32_t sec6_off = sec1_off + 12; // 60
    std::vector<uint8_t> accc(sec6_off + code_bytes, 0);
    std::memcpy(accc.data(), "FSPX", 4);
    put32(accc, 4, 1);  // version
    put32(accc, 8, 2);  // section count
    // Section 0: id=1 (stage config)
    put32(accc, 16, 1);
    put32(accc, 20, sec1_off);
    put32(accc, 24, 12);
    put32(accc, 28, 0);
    // Section 1: id=6 (RDNA 2 code)
    put32(accc, 32, 6);
    put32(accc, 36, sec6_off);
    put32(accc, 40, code_bytes);
    put32(accc, 44, 0);
    // Section 1 data: stage=6 (compute), sm=6
    put32(accc, sec1_off, 6);
    put32(accc, sec1_off + 4, 6);
    // Section 6 data: RDNA 2 words
    std::memcpy(accc.data() + sec6_off, words, code_bytes);

    const uint32_t off0 = 32 + 8;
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

void* make_buffer(void* dev, D3D12_HEAP_TYPE heap_type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
                  D3D12_RESOURCE_STATES initial) {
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
    void* res = nullptr;
    slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, initial, nullptr,
                                                              __uuidof(ID3D12Resource), &res);
    return res;
}

void transition(void* list, void* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = static_cast<ID3D12Resource*>(res);
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);
}

bool execute_and_wait(void* queue, void* list, void* fence, UINT64& fence_val) {
    if (slot<CloseFn>(list, kListClose)(list) != S_OK) return false;
    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    ++fence_val;
    if (slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, fence_val) != S_OK) return false;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, fence_val, done) != S_OK) {
        CloseHandle(done);
        return false;
    }
    const DWORD waited = WaitForSingleObject(done, 20000);
    CloseHandle(done);
    return waited == WAIT_OBJECT_0;
}

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-wavemask-cache-%lu-%lu", temp,
                  static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(GetTickCount()));
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");
    SetEnvironmentVariableA("BX_SHADER_CACHE", cache);
    SetEnvironmentVariableA("BX_NULL_RENDER", nullptr);

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_wave_masks: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(
                                 reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    HMODULE dxc = LoadLibraryA("dxcompiler.dll");
    if (!serialize || !dxc) {
        std::printf("SKIP: test_d3d12_console_wave_masks: %s\n",
                    dxc ? "no root-signature serializer in this bottle"
                        : "no dxcompiler.dll beside the shims (run with bx-cli run --gdk-libraries)");
        return 77;
    }

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                             __uuidof(ID3D12CommandAllocator), &allocator);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr,
                                                     __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);
    CHECK(queue && allocator && list && fence, "queue, allocator, list and fence created");
    if (!queue || !allocator || !list || !fence) return 1;

    void* root = nullptr;
    {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p.Descriptor = {0, 0};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = 1;
        d.Desc_1_0.pParameters = &p;
        ID3DBlob* b = nullptr;
        hr = serialize(&d, &b, nullptr);
        if (SUCCEEDED(hr) && b) {
            hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, b->GetBufferPointer(), b->GetBufferSize(),
                                                                  __uuidof(ID3D12RootSignature), &root);
            b->Release();
        }
        CHECK(hr == S_OK && root, "CreateRootSignature(root UAV) hr=0x%08lx", static_cast<unsigned long>(hr));
    }

    const std::vector<uint8_t> cs = compute_container(kMaskCs, sizeof(kMaskCs) / 4, kThreads, 1, 1);
    void* pso = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        d.CS = {cs.data(), cs.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso);
        CHECK(hr == S_OK && pso, "CreateComputePipelineStateX(wave masks) hr=0x%08lx", static_cast<unsigned long>(hr));
    }
    if (!root || !pso) return 1;

    constexpr UINT64 kBufBytes = 4 * kThreads;
    void* buf = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kBufBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    void* rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(buf && rb, "buffers created");
    if (!buf || !rb) return 1;

    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
    slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(
        list, 0, slot<GetGpuVaFn>(buf, kResGetGpuVirtualAddress)(buf));
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
    slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
    transition(list, buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb, 0, buf, 0, kBufBytes);
    UINT64 fence_val = 0;
    CHECK(execute_and_wait(queue, list, fence, fence_val), "dispatch and readback completed");

    void* mapped = nullptr;
    slot<MapFn>(rb, kResMap)(rb, 0, nullptr, &mapped);
    CHECK(mapped != nullptr, "readback mapped");
    if (mapped) {
        const auto* got = static_cast<const uint32_t*>(mapped);
        UINT wrong = 0, first = UINT_MAX;
        for (UINT i = 0; i < kThreads; ++i) {
            if (got[i] != i + 1) {
                ++wrong;
                if (first == UINT_MAX) first = i;
            }
        }
        CHECK(wrong == 0, "%u of %u threads did not write their value (first: thread %u, got 0x%08lx)", wrong, kThreads,
              first, first == UINT_MAX ? 0ul : static_cast<unsigned long>(got[first]));
        CHECK(got[0] == 1 && got[63] == 64, "wave 0 wrote its values");
        CHECK(got[64] == 65 && got[127] == 128, "wave 1 wrote its values (its saved mask kept)");
    }

    for (void* obj : {rb, buf, pso, root, fence, list, allocator, queue, dev}) slot<ReleaseFn>(obj, kRelease)(obj);
    std::printf("%s: test_d3d12_console_wave_masks (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
