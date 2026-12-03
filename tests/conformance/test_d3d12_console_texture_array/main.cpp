/*
 * Conformance test: descriptor indexing. A console compute shader that loads a texture descriptor
 * from its descriptor table at a byte offset it computes reads the texture in that table entry.
 *
 * The shader is an original GFX10.3 program assembled with public llvm-mc, in a DXBC container
 * with an FSPX v1 ACCC chunk and a PSV0 chunk ([numthreads(1,1,1)]), as in
 * test_d3d12_console_compute:
 *   s[8:9] = {s4, 0}                      the table (root parameter 0)
 *   s10 = s5 << 5                         the entry from root constant 0 (parameter 1), times 32
 *   s_load_dwordx8 s[12:19], s[8:9], s10  the texture descriptor at that byte offset
 *   image_load v[4:7], (0, 0), s[12:19]   dim 2D, dmask 0xf
 *   buffer_store_dwordx4 v[4:7] at byte 0 of the root UAV in s[6:7] (parameter 2)
 * A console CBV/SRV/UAV descriptor is 32 bytes, so byte offset 32 * k is entry k.
 *
 * Three 1x1 R8G8B8A8_UNORM textures with different texels are made into entries 0, 1 and 2 of a
 * table with CreateShaderResourceView. Dispatches with entry 2, then 0, then 1 each write their
 * texel to their own 16 bytes of the UAV, which must be that texture's texel as UNORM floats.
 * gfx10-translate reads the entry from an unbounded Texture2D array that d3d12_xs aliases to
 * the table; d3d12_xs resolves the table's views at submission.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 16 CreateRootSignature, 18 CreateShaderResourceView,
 * 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX,
 * 62 CreateComputePipelineStateX, 73 CreateCommandListX; resource 8 Map, 11 GetGPUVirtualAddress;
 * descriptor heap 9 GetCPUDescriptorHandleForHeapStart; command list 9 Close, 14 Dispatch,
 * 15 CopyBufferRegion, 16 CopyTextureRegion, 25 SetPipelineState, 26 ResourceBarrier,
 * 32 SetDescriptorHeaps, 33 SetComputeRootSignature, 35 SetComputeRootDescriptorTable,
 * 39 SetComputeRoot32BitConstants, 45 SetComputeRootUnorderedAccessView; queue 10
 * ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateShaderResourceView = 18, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateCommandQueueX = 48, kDevCreateComputePipelineStateX = 62;
constexpr int kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListDispatch = 14, kListCopyBufferRegion = 15, kListCopyTextureRegion = 16;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootDescriptorTable = 35;
constexpr int kListSetComputeRoot32BitConstants = 39, kListSetComputeRootUnorderedAccessView = 45;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT kXboxViewSize = 32;   // a console CBV/SRV/UAV descriptor

/* llvm-mc -arch=amdgcn -mcpu=gfx1030 of the program in the header. */
const uint32_t kIndexedCs[] = {0xbe880304u, 0xbe890380u, 0x8f0a8505u, 0xf40c0304u, 0x14000000u,
                               0x7e020280u, 0x7e040280u, 0xbf8cc07fu, 0xf0001f08u, 0x00030401u,
                               0xbe940306u, 0xbe950307u, 0xbe9603c1u, 0xbe9703ffu, 0x31014facu,
                               0x7e060280u, 0xbf8c3f70u, 0xe0781000u, 0x80050403u, 0xbf810000u};

/* The texel of each texture, R G B A bytes. */
const uint8_t kTexels[3][4] = {{255, 0, 0, 255}, {0, 51, 255, 102}, {204, 153, 0, 0}};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failed;                                                                      \
            std::fprintf(stderr, "FAIL: test_d3d12_console_texture_array:%d: ", __LINE__);   \
            std::fprintf(stderr, __VA_ARGS__);                                               \
            std::fprintf(stderr, "\n");                                                      \
        }                                                                                    \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

using CreateSrvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);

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
    std::snprintf(cache, sizeof(cache), "%sbx-texarray-cache-%lu-%lu", temp,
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
        std::printf("SKIP: test_d3d12_console_texture_array: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_texture_array: %s\n",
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

    // Root signature: DescriptorTable(SRV t0..t3), RootConstants(1, b0), RootUAV(u0).
    void* root = nullptr;
    {
        D3D12_DESCRIPTOR_RANGE r{};
        r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        r.NumDescriptors = 4;
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable = {1, &r};
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {0, 0, 1};
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[2].Descriptor = {0, 0};
        p[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = 3;
        d.Desc_1_0.pParameters = p;
        ID3DBlob* b = nullptr;
        hr = serialize(&d, &b, nullptr);
        if (SUCCEEDED(hr) && b) {
            hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, b->GetBufferPointer(), b->GetBufferSize(),
                                                                  __uuidof(ID3D12RootSignature), &root);
            b->Release();
        }
        CHECK(hr == S_OK && root, "CreateRootSignature(SRV table, constant, root UAV) hr=0x%08lx",
              static_cast<unsigned long>(hr));
    }

    const std::vector<uint8_t> cs = compute_container(kIndexedCs, sizeof(kIndexedCs) / 4, 1, 1, 1);
    void* pso = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        d.CS = {cs.data(), cs.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso);
        CHECK(hr == S_OK && pso, "CreateComputePipelineStateX(indexed texture) hr=0x%08lx", static_cast<unsigned long>(hr));
    }
    if (!root || !pso) return 1;

    // Three 1x1 textures filled from an upload buffer (one 256-byte row each).
    constexpr UINT kRowPitch = 256;
    void* upload = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, 3 * kRowPitch, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ);
    void* upload_ptr = nullptr;
    if (upload) slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &upload_ptr);
    D3D12_HEAP_PROPERTIES default_hp{};
    default_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = 1;
    tex_desc.Height = 1;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc.SampleDesc.Count = 1;
    void* tex[3] = {};
    for (int i = 0; i < 3; ++i) {
        slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &default_hp, D3D12_HEAP_FLAG_NONE, &tex_desc,
                                                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                  __uuidof(ID3D12Resource), &tex[i]);
        if (upload_ptr) std::memcpy(static_cast<uint8_t*>(upload_ptr) + i * kRowPitch, kTexels[i], 4);
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 4;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hd, __uuidof(ID3D12DescriptorHeap), &heap);
    constexpr UINT64 kOutBytes = 256;
    void* out = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    void* rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kOutBytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(upload_ptr && tex[0] && tex[1] && tex[2] && heap && out && rb, "textures, heap and buffers created");
    if (!upload_ptr || !tex[0] || !tex[1] || !tex[2] || !heap || !out || !rb) return 1;

    const D3D12_CPU_DESCRIPTOR_HANDLE heap_start = slot<HeapStartFn>(heap, kHeapGetCpuStart)(heap);
    for (int i = 0; i < 3; ++i) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        slot<CreateSrvFn>(dev, kDevCreateShaderResourceView)(dev, tex[i], &srv, {heap_start.ptr + i * kXboxViewSize});
    }

    for (int i = 0; i < 3; ++i) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = static_cast<ID3D12Resource*>(tex[i]);
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = static_cast<ID3D12Resource*>(upload);
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = static_cast<UINT64>(i) * kRowPitch;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, kRowPitch};
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
        transition(list, tex[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    void* heaps[] = {heap};
    slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps);
    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
    slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, {heap_start.ptr});
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
    const D3D12_GPU_VIRTUAL_ADDRESS out_va = slot<GetGpuVaFn>(out, kResGetGpuVirtualAddress)(out);
    const uint32_t order[3] = {2, 0, 1};
    for (int k = 0; k < 3; ++k) {
        slot<SetRootConstsFn>(list, kListSetComputeRoot32BitConstants)(list, 1, 1, &order[k], 0);
        slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 2, out_va + 16 * k);
        slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
    }
    transition(list, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb, 0, out, 0, kOutBytes);
    UINT64 fence_val = 0;
    CHECK(execute_and_wait(queue, list, fence, fence_val), "dispatches and readback completed");

    void* mapped = nullptr;
    slot<MapFn>(rb, kResMap)(rb, 0, nullptr, &mapped);
    CHECK(mapped != nullptr, "readback mapped");
    if (mapped) {
        const auto* got = static_cast<const float*>(mapped);
        for (int k = 0; k < 3; ++k) {
            for (int c = 0; c < 4; ++c) {
                const float want = kTexels[order[k]][c] / 255.0f;
                const float have = got[4 * k + c];
                CHECK(std::fabs(have - want) < 1e-3f, "dispatch %d (entry %u) component %d: got %f, expected %f", k,
                      order[k], c, static_cast<double>(have), static_cast<double>(want));
            }
        }
    }

    for (void* obj : {rb, out, heap, tex[2], tex[1], tex[0], upload, pso, root, fence, list, allocator, queue, dev}) {
        slot<ReleaseFn>(obj, kRelease)(obj);
    }
    std::printf("%s: test_d3d12_console_texture_array (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
