/*
 * Conformance test: console ALU instructions give the values the RDNA 2 ISA defines when a console
 * compute shader using them is translated (gfx10-translate) and run on the host GPU.
 *
 * The shader is an original GFX10.3 program assembled with public llvm-mc, wrapped in a DXBC
 * container with an FSPX v1 ACCC chunk and a PSV0 chunk ([numthreads(64,1,1)]), as in
 * test_d3d12_console_compute. Root signature: one root UAV (u0) in s[4:5]. Every lane stores the
 * same eleven dwords at the start of u0.
 *
 * Expected values, worked from the AMD "RDNA 2" ISA reference guide's pseudo-code:
 *   0. v_perm_b32 S0=0x8899aabb S1=0x11223344 S2=0x0c0b0705: bytes in[0..7] = 44 33 22 11 bb aa 99 88;
 *      sel 5 -> 0xaa, sel 7 -> 0x88, sel 11 -> in[7][7] * 0xff = 0xff, sel 12 -> 0x00: 0x00ff88aa.
 *   1. the same with S2=0x0d080a00: sel 0 -> 0x44, sel 10 -> in[5][7] * 0xff = 0xff,
 *      sel 8 -> in[1][7] * 0xff = 0x00, sel 13 -> 0xff: 0xff00ff44.
 *   2. v_mad_u32_u24 S0=0x01000003 S1=0xff000005 S2=7: 3 * 5 + 7 = 22.
 *   3. v_mad_i32_i24 S0=0x00fffffe S1=5 S2=100: -2 * 5 + 100 = 90.
 *   4. v_mad_i32_i24 S0=0x00800000 S1=2 S2=0: -8388608 * 2 = 0xff000000.
 *   5. v_fma_mix_f32 S0=0x3c004000 (op_sel 1, op_sel_hi 1: f16 0x3c00 = 1.0), S1=3.0 (f32),
 *      S2=0x00003800 (op_sel_hi 1: f16 0x3800 = 0.5): 1.0 * 3.0 + 0.5 = 3.5 = 0x40600000.
 *   6. v_fma_mix_f32 |S0| with S0=0x0000c000 (f16 -2.0, NEG_HI as absolute value), S1=3.0,
 *      S2=1.0: 2.0 * 3.0 + 1.0 = 7.0 = 0x40e00000.
 *   7. v_bcnt_u32_b32 of all ones plus UINT32_MAX: 32 + UINT32_MAX wraps to 31.
 *   8. s_mulk_i32 uses a signed immediate: -11 * -3 = 33. SCC remains false.
 *   9. v_ffbh_u32 of zero returns 0xffffffff.
 *  10. v_ffbh_u32 of 0x100000ff counts 3 bits before the highest one.
 *
 * BX_TEST_WRITE_LANE=1 runs a 128-thread shader. It enables only lane 1 in each
 * wave's EXEC and writes to selectors 64 and 95. The writes update inactive lanes
 * 0 and 31 in both waves. It restores EXEC and stores every lane's value separately.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 16 CreateRootSignature, 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX,
 * 62 CreateComputePipelineStateX, 73 CreateCommandListX; resource 8 Map, 11 GetGPUVirtualAddress;
 * command list 9 Close, 14 Dispatch, 15 CopyBufferRegion, 25 SetPipelineState, 26 ResourceBarrier,
 * 33 SetComputeRootSignature, 45 SetComputeRootUnorderedAccessView; queue 10 ExecuteCommandLists,
 * 16 Signal; fence 9 SetEventOnCompletion.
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
constexpr int kDevCreateCommandAllocator = 9, kDevCreateRootSignature = 16, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateCommandQueueX = 48, kDevCreateComputePipelineStateX = 62;
constexpr int kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11;
constexpr int kListClose = 9, kListDispatch = 14, kListCopyBufferRegion = 15;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootUnorderedAccessView = 45;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

/* llvm-mc -arch=amdgcn -mcpu=gfx1030 of the program in the header: the moves, v_perm_b32 v10/v11,
 * v_mad_u32_u24 v12, v_mad_i32_i24 v13/v14, v_fma_mix_f32 v15/v16, then s[0:3] = {s4, s5, -1,
 * 0x31014fac} and buffer_store_dword v10..v16 at byte offsets 0..24 of u0.
 * Then v_bcnt_u32_b32 v17, -1, -1 and a store to offset 28.
 * Then s_cmp_lg_u32 0,0; s_mov_b32 s6,-11; s_mulk_i32 s6,-3; s_cselect_b32 s7,0,s6;
 * move s7 to v18 and store to offset 32. Finally, v_ffbh_u32 of zero and
 * 0x100000ff, stored to offsets 36 and 40. */
const uint32_t kAluCs[] = {
    0x7e0402ffu, 0x8899aabbu, 0x7e0602ffu, 0x11223344u, 0x7e0802ffu, 0x0c0b0705u, 0xd744000au, 0x04120702u,
    0x7e0802ffu, 0x0d080a00u, 0xd744000bu, 0x04120702u, 0x7e0402ffu, 0x01000003u, 0x7e0602ffu, 0xff000005u,
    0xd543000cu, 0x021e0702u, 0x7e0402ffu, 0x00fffffeu, 0xd542000du, 0x03fd0b02u, 0x00000064u, 0x7e0402ffu,
    0x00800000u, 0xd542000eu, 0x02010502u, 0x7e0402ffu, 0x3c004000u, 0x7e0602ffu, 0x40400000u, 0x7e0802ffu,
    0x00003800u, 0xcc20480fu, 0x0c120702u, 0x7e0402ffu, 0x0000c000u, 0xcc200110u, 0x0bca0702u, 0xbe800304u,
    0xbe810305u, 0xbe8203c1u, 0xbe8303ffu, 0x31014facu, 0x7e020280u, 0xe0701000u, 0x80000a01u, 0xe0701004u,
    0x80000b01u, 0xe0701008u, 0x80000c01u, 0xe070100cu, 0x80000d01u, 0xe0701010u, 0x80000e01u, 0xe0701014u,
    0x80000f01u, 0xe0701018u, 0x80001001u, 0xd7640011u, 0x020182c1u, 0xe070101cu, 0x80001101u,
    0xbf078080u, 0xbe8603cbu, 0xb806fffdu, 0x85070680u, 0x7e240207u, 0xe0701020u, 0x80001201u,
    0x7e267280u, 0x7e2872ffu, 0x100000ffu, 0xe0701024u, 0x80001301u, 0xe0701028u, 0x80001401u, 0xbf810000u};

// llvm-mc, gfx1030 wave64: initialize v10 to 22, narrow EXEC, write 33 to lane
// 64 and 37 to lane 95, restore EXEC and store v10 at 4 * SV_GroupThreadID.x.
const uint32_t kWriteLaneCs[] = {
    0x7e140296, 0x360400bf, 0xbe88047e, 0x7da40481, 0xbe8203c0,
    0xd761000a, 0x020004a1, 0xbe8203ff, 0x0000005f, 0xd761000a,
    0x020004a5, 0xbefe0408, 0x34020082, 0xbe800304, 0xbe810305,
    0xbe8203c1, 0xbe8303ff, 0x31014fac, 0xe0701000, 0x80000a01, 0xbf810000,
};

const uint32_t kExpected[] = {0x00ff88aau, 0xff00ff44u, 22u, 90u, 0xff000000u, 0x40600000u, 0x40e00000u, 31u, 33u, 0xffffffffu, 3u};
const char* const kNames[] = {"v_perm_b32 (sign bytes, zero)", "v_perm_b32 (byte, 0xff)", "v_mad_u32_u24",
                              "v_mad_i32_i24", "v_mad_i32_i24 (negative 24-bit)", "v_fma_mix_f32 (f16 high, f16 low)",
                              "v_fma_mix_f32 (NEG_HI as abs)", "v_bcnt_u32_b32 (wrapping accumulator)",
                              "s_mulk_i32 (signed immediate, unchanged SCC)", "v_ffbh_u32 (zero)", "v_ffbh_u32 (leading zeros)"};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failed;                                                                      \
            std::fprintf(stderr, "FAIL: test_d3d12_console_alu_ops:%d: ", __LINE__);         \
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
    char mode[2] = {};
    const bool write_lane = GetEnvironmentVariableA("BX_TEST_WRITE_LANE", mode, sizeof(mode)) == 1 && mode[0] == '1';

    setvbuf(stdout, nullptr, _IONBF, 0);
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-alu-cache-%lu-%lu", temp,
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
        std::printf("SKIP: test_d3d12_console_alu_ops: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_alu_ops: %s\n",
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

    const std::vector<uint8_t> cs = write_lane
        ? compute_container(kWriteLaneCs, sizeof(kWriteLaneCs) / 4, 128, 1, 1)
        : compute_container(kAluCs, sizeof(kAluCs) / 4, 64, 1, 1);
    void* pso = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        d.CS = {cs.data(), cs.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso);
        CHECK(hr == S_OK && pso, "CreateComputePipelineStateX(ALU ops) hr=0x%08lx", static_cast<unsigned long>(hr));
    }
    if (!root || !pso) return 1;

    const UINT64 buffer_bytes = write_lane ? 128 * sizeof(uint32_t) : 256;
    void* buf = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, buffer_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    void* rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, buffer_bytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(buf && rb, "buffers created");
    if (!buf || !rb) return 1;

    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
    slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(
        list, 0, slot<GetGpuVaFn>(buf, kResGetGpuVirtualAddress)(buf));
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
    slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
    transition(list, buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb, 0, buf, 0, buffer_bytes);
    UINT64 fence_val = 0;
    CHECK(execute_and_wait(queue, list, fence, fence_val), "dispatch and readback completed");

    void* mapped = nullptr;
    slot<MapFn>(rb, kResMap)(rb, 0, nullptr, &mapped);
    CHECK(mapped != nullptr, "readback mapped");
    if (mapped) {
        const auto* got = static_cast<const uint32_t*>(mapped);
        if (write_lane) {
            for (size_t i = 0; i < 128; ++i) {
                const size_t lane = i % 64;
                const uint32_t want = lane == 0 ? 33 : lane == 31 ? 37 : 22;
                CHECK(got[i] == want, "wave %zu lane %zu: got %u, expected %u", i / 64, lane,
                      static_cast<unsigned>(got[i]), static_cast<unsigned>(want));
            }
        } else {
            for (size_t i = 0; i < sizeof(kExpected) / 4; ++i) {
                CHECK(got[i] == kExpected[i], "%s: got 0x%08lx, expected 0x%08lx", kNames[i],
                      static_cast<unsigned long>(got[i]), static_cast<unsigned long>(kExpected[i]));
            }
        }
    }

    for (void* obj : {rb, buf, pso, root, fence, list, allocator, queue, dev}) slot<ReleaseFn>(obj, kRelease)(obj);
    std::printf("%s: test_d3d12_console_alu_ops (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
