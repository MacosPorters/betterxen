/*
 * Conformance test: console formats and Xbox-only flag and state bits must not reach the host
 * through the entry points #846 left open (#770): plain CreateCommandQueue / 1, CreateHeap / 1,
 * GetCopyableFootprints / 1, CreatePlacedResource1 / 2, CreateReservedResource1 / 2, the castable
 * formats of CreateCommittedResource3, ResourceBarrier, CopyTextureRegion / X, and the render-target,
 * depth-stencil and vertex formats of CreateGraphicsPipelineState / X and CreatePipelineState.
 *
 * Contract (Xbox Series GDK d3d12_xs.h, against the PC <d3d12.h>):
 *   DXGI_FORMAT                116 R10G10B10_7E3_A2_FLOAT, 118 D16_UNORM_S8_UINT,
 *                              189 R10G10B10_SNORM_A2_UNORM, 190 R4G4_UNORM: console only.
 *   D3D12_TEXTURE_LAYOUT       0x100-0x11F D3D12XBOX_TEXTURE_LAYOUT_SWIZZLE_MODE_*, bank rotation in
 *                              bits 12-15; PC defines 0-3 only.
 *   D3D12_RESOURCE_FLAGS       0x20000 ALLOW_INDIRECT_BUFFER, 0x400000 ALLOW_DCC (Xbox only).
 *   D3D12_HEAP_FLAGS           0x2 D3D12XBOX_HEAP_FLAG_ALLOW_INDIRECT_BUFFERS; PC has no 0x2.
 *   D3D12_RESOURCE_STATES      PRESENT is 0x100000 (PC: 0); PRESERVE_* 0x02000000-0x40000000.
 *   D3D12_COMMAND_QUEUE_DESC   same layout as PC; Flags bits 24-27 D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_*.
 *   D3D12_RESOURCE_BARRIER     same layout as PC; Flags 0x10000
 *                              D3D12XBOX_RESOURCE_BARRIER_FLAG_PREVENT_PIPELINE_FLUSH.
 *   D3D12_SUBRESOURCE_FOOTPRINT, D3D12_HEAP_DESC, D3D12_GRAPHICS_PIPELINE_STATE_DESC: same layout as PC.
 *
 * Expected values, none produced by the code under test:
 *   - every creation succeeds, and GetDesc reports PC values only (no 0x2 heap flag, no queue
 *     priority, PC resource flags and layouts, 64KB_UNDEFINED_SWIZZLE for a reserved texture);
 *   - GetCopyableFootprints of a console description equals the host's answer for the PC
 *     description (BetterXen's host format for 116 is R16G16B16A16_FLOAT, console_formats.h),
 *     asked through the same slot with a PC description, which nothing translates;
 *   - bytes copied buffer -> texture -> buffer with console footprint format 190 come back as
 *     written; barriers with Xbox bits leave the device intact and a cleared colour readable;
 *   - a castable format list is accepted only by a host with relaxed format casting
 *     (D3D12_FEATURE_D3D12_OPTIONS12.RelaxedFormatCastingSupported); a host without it refuses
 *     every list (E_INVALIDARG), which must then be logged ("host_call_failed"), and the same
 *     description without a list must be accepted;
 *   - each entry point logs its first translation ("first seen in <entry point>").
 * Without the translation the host refuses calls, reports console bits back, or aborts, and the
 * log lines are missing.
 *
 * Xbox-layout slots: 2 Release; device 8 CreateCommandQueue, 9 CreateCommandAllocator,
 * 10 CreateGraphicsPipelineState, 13 CheckFeatureSupport, 14 CreateDescriptorHeap, 16 CreateRootSignature,
 * 20 CreateRenderTargetView, 25 GetResourceAllocationInfo, 27 CreateCommittedResource, 28 CreateHeap,
 * 36 CreateFence, 37 GetDeviceRemovedReason, 38 GetCopyableFootprints, 48 CreateCommandQueueX,
 * 60 CreateGraphicsPipelineStateX, 73 CreateCommandListX, 86 CreatePipelineState, 93 CreateHeap1,
 * 94 CreateReservedResource1, 110 CreatePlacedResource1, 112 GetCopyableFootprints1,
 * 124 CreateCommandQueue1, 127 CreateCommittedResource3, 128 CreatePlacedResource2,
 * 129 CreateReservedResource2; heap 8 GetDesc; resource 8 Map, 10 GetDesc; command list 9 Close,
 * 16 CopyTextureRegion, 26 ResourceBarrier, 52 ClearRenderTargetView, 85 CopyTextureRegionX;
 * queue 10 ExecuteCommandLists, 16 Signal, 28 GetDesc; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>
#include <d3dcommon.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandQueue = 8, kDevCreateCommandAllocator = 9, kDevCreateGraphicsPipelineState = 10;
constexpr int kDevCheckFeatureSupport = 13;
constexpr int kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16, kDevCreateRenderTargetView = 20;
constexpr int kDevGetResourceAllocationInfo = 25, kDevCreateCommittedResource = 27, kDevCreateHeap = 28;
constexpr int kDevCreateFence = 36, kDevGetDeviceRemovedReason = 37, kDevGetCopyableFootprints = 38;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateGraphicsPipelineStateX = 60, kDevCreateCommandListX = 73;
constexpr int kDevCreatePipelineState = 86, kDevCreateHeap1 = 93, kDevCreateReservedResource1 = 94;
constexpr int kDevCreatePlacedResource1 = 110, kDevGetCopyableFootprints1 = 112, kDevCreateCommandQueue1 = 124;
constexpr int kDevCreateCommittedResource3 = 127, kDevCreatePlacedResource2 = 128, kDevCreateReservedResource2 = 129;
constexpr int kHeapGetDesc = 8, kResMap = 8, kResGetDesc = 10, kDescriptorHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListCopyTextureRegion = 16, kListResourceBarrier = 26, kListClearRenderTargetView = 52;
constexpr int kListCopyTextureRegionX = 85;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kQueueGetDesc = 28, kFenceSetEventOnCompletion = 9;

// Console values (GDK d3d12_xs.h), by number: the PC headers have no names for them.
constexpr int kFormatR10G10B10_7E3_A2_FLOAT = 116, kFormatD16_UNORM_S8_UINT = 118;
constexpr int kFormatR10G10B10_SNORM_A2_UNORM = 189, kFormatR4G4_UNORM = 190;
constexpr UINT kLayout64KbRBank3 = (3u << 12) | 0x10B;   // D3D12XBOX_BANK_ROTATED_SWIZZLE_MODE(64KB_R, 3)
constexpr UINT kLayoutSwizzleLinear = 0x100;
constexpr UINT kResAllowIndirectBuffer = 0x20000, kResAllowDcc = 0x400000;
constexpr UINT kHeapAllowIndirectBuffers = 0x2;
constexpr UINT kStateXboxPresent = 0x100000;
constexpr UINT kStatePreserveCompressedColor = 0x10000000, kStatePreserveDcc = 0x20000000;
constexpr UINT kQueuePriorityHigh = 0x3u << 24;
constexpr UINT kBarrierPreventPipelineFlush = 0x10000;

int g_checks = 0, g_failed = 0;
bool g_pipelines_ran = false;   // check_pipelines found a shader compiler
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::fprintf(stderr, "FAIL: test_d3d12_xbox_bits_more_sites:%d: ", __LINE__);   \
            std::fprintf(stderr, __VA_ARGS__);                                              \
            std::fprintf(stderr, "\n");                                                     \
        }                                                                                   \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

struct QueueDescX {   // D3D12XBOX_COMMAND_QUEUE_DESC
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags, EngineOrPipeIndex, QueueIndex;
};
struct ListDescX {
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags, NodeMask, ResourceBarrierBatchSize;
};

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using FeatureFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_FEATURE, void*, UINT);
using CreateQueueFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
using CreateQueue1Fn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, REFIID, void**);
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using CreateAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const ListDescX*, void*, void*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_DESC*, REFIID, void**);
using CreateHeap1Fn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_DESC*, void*, REFIID, void**);
using HeapGetDescFn = D3D12_HEAP_DESC*(STDMETHODCALLTYPE*)(void*, D3D12_HEAP_DESC*);
using AllocationInfoFn = D3D12_RESOURCE_ALLOCATION_INFO(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_RESOURCE_DESC*);
using FootprintsFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, UINT, UINT, UINT64,
                                              D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*, UINT64*, UINT64*);
using Footprints1Fn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC1*, UINT, UINT, UINT64,
                                               D3D12_PLACED_SUBRESOURCE_FOOTPRINT*, UINT*, UINT64*, UINT64*);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateCommitted3Fn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                       const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
                                                       const D3D12_CLEAR_VALUE*, void*, UINT32, DXGI_FORMAT*, REFIID, void**);
using CreatePlaced1Fn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64, const D3D12_RESOURCE_DESC1*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlaced2Fn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64, const D3D12_RESOURCE_DESC1*, D3D12_BARRIER_LAYOUT,
                                                    const D3D12_CLEAR_VALUE*, UINT32, DXGI_FORMAT*, REFIID, void**);
using CreateReserved1Fn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
using CreateReserved2Fn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, D3D12_BARRIER_LAYOUT,
                                                      const D3D12_CLEAR_VALUE*, void*, UINT32, DXGI_FORMAT*, REFIID, void**);
using ResGetDescFn = void(STDMETHODCALLTYPE*)(void*, D3D12_RESOURCE_DESC*);
using QueueGetDescFn = void(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_QUEUE_DESC*);
using DescriptorHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using ClearFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CopyRegionXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*, UINT);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using RemovedReasonFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreatePsoFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using CreatePsoXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, UINT, const void*, REFIID,
                                                 void**);
using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                      ID3DBlob**);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

D3D12_RESOURCE_DESC buffer(UINT64 size, UINT flags, UINT layout) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return desc;
}

D3D12_RESOURCE_DESC texture(int format, UINT size, UINT flags, UINT layout) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = size;
    desc.Height = size;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = static_cast<DXGI_FORMAT>(format);
    desc.SampleDesc.Count = 1;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return desc;
}

D3D12_RESOURCE_DESC1 desc1(const D3D12_RESOURCE_DESC& d) {
    D3D12_RESOURCE_DESC1 out{};
    std::memcpy(&out, &d, sizeof(d));   // DESC1 is DESC followed by SamplerFeedbackMipRegion
    return out;
}

std::string read_log() {
    char path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return {};
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char chunk[4096];
        size_t got;
        while ((got = std::fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, got);
        std::fclose(f);
    }
    return text;
}

D3D12_RESOURCE_DESC host_desc(void* resource) {
    D3D12_RESOURCE_DESC got{};
    slot<ResGetDescFn>(resource, kResGetDesc)(resource, &got);
    return got;
}

void release(void*& object) {
    if (object) slot<ReleaseFn>(object, kRelease)(object);
    object = nullptr;
}

/* A castable-format creation: S_OK on a host with relaxed format casting; otherwise refused and
   logged, with the call repeated without the list (`again`) to check the description. */
bool g_relaxed_casting = false;
HRESULT castable_result(HRESULT hr, const char* what) {
    if (g_relaxed_casting) {
        CHECK(hr == S_OK, "%s hr=0x%08lx", what, static_cast<unsigned long>(hr));
    } else {
        CHECK(hr == S_OK || hr == E_INVALIDARG, "%s on a host without relaxed format casting: hr=0x%08lx (want S_OK or E_INVALIDARG)",
              what, static_cast<unsigned long>(hr));
    }
    return hr;
}

const char kShader[] =
    "struct V { float4 pos : SV_Position; float4 col : COLOR; };\n"
    "V vs(float2 p : POSITION, float4 c : COLOR) { V o; o.pos = float4(p, 0.0f, 1.0f); o.col = c; return o; }\n"
    "float4 ps(V i) : SV_Target0 { return i.col; }\n";

ID3DBlob* compile(const char* entry, const char* target) {
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    auto fn = compiler ? reinterpret_cast<D3DCompileFn>(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile"))) : nullptr;
    if (!fn) return nullptr;
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    const HRESULT hr = fn(kShader, sizeof(kShader) - 1, "more_sites", nullptr, nullptr, entry, target, 0, 0, &code, &errors);
    if (errors) errors->Release();
    return SUCCEEDED(hr) ? code : nullptr;
}

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Value>
struct alignas(void*) Subobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Value value;
};
struct Stream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC> layout;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depth;
};

/* Pipelines whose render-target, depth-stencil and vertex formats are console formats. */
void check_pipelines(void* dev) {
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(
                                 reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    ID3DBlob* vs = compile("vs", "vs_5_0");
    ID3DBlob* ps = compile("ps", "ps_5_0");
    if (!serialize || !vs || !ps) {
        std::printf("note: no shader compiler or root-signature serializer in this bottle; the pipeline checks did not run\n");
        return;
    }
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* root_blob = nullptr;
    void* root = nullptr;
    HRESULT hr = serialize(&root_desc, &root_blob, nullptr);
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                              __uuidof(ID3D12RootSignature), &root);
    }
    CHECK(hr == S_OK && root, "control: CreateRootSignature hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!root) return;
    g_pipelines_ran = true;

    const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, static_cast<DXGI_FORMAT>(kFormatR10G10B10_SNORM_A2_UNORM), 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = static_cast<ID3D12RootSignature*>(root);
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.InputLayout = {elements, 2};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = static_cast<DXGI_FORMAT>(kFormatR10G10B10_7E3_A2_FLOAT);
    d.DSVFormat = static_cast<DXGI_FORMAT>(kFormatD16_UNORM_S8_UINT);
    d.SampleDesc.Count = 1;

    void* pso = nullptr;
    hr = slot<CreatePsoFn>(dev, kDevCreateGraphicsPipelineState)(dev, &d, __uuidof(ID3D12PipelineState), &pso);
    CHECK(hr == S_OK && pso, "CreateGraphicsPipelineState(RTV 116, DSV 118, vertex 189) hr=0x%08lx", static_cast<unsigned long>(hr));
    release(pso);
    hr = slot<CreatePsoXFn>(dev, kDevCreateGraphicsPipelineStateX)(dev, &d, 0, nullptr, __uuidof(ID3D12PipelineState), &pso);
    CHECK(hr == S_OK && pso, "CreateGraphicsPipelineStateX(RTV 116, DSV 118, vertex 189) hr=0x%08lx", static_cast<unsigned long>(hr));
    release(pso);

    Stream stream{};
    stream.root.value = static_cast<ID3D12RootSignature*>(root);
    stream.vs.value = d.VS;
    stream.ps.value = d.PS;
    stream.layout.value = d.InputLayout;
    stream.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.targets.value.NumRenderTargets = 1;
    stream.targets.value.RTFormats[0] = static_cast<DXGI_FORMAT>(kFormatR10G10B10_7E3_A2_FLOAT);
    stream.depth.value = static_cast<DXGI_FORMAT>(kFormatD16_UNORM_S8_UINT);
    const D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof(stream), &stream};
    hr = slot<CreateStreamFn>(dev, kDevCreatePipelineState)(dev, &sd, __uuidof(ID3D12PipelineState), &pso);
    CHECK(hr == S_OK && pso, "CreatePipelineState(stream: RT 116, DS 118, vertex 189) hr=0x%08lx", static_cast<unsigned long>(hr));
    release(pso);
    release(root);
}

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_xbox_bits_more_sites: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
    if (slot<FeatureFn>(dev, kDevCheckFeatureSupport)(dev, D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12)) == S_OK) {
        g_relaxed_casting = options12.RelaxedFormatCastingSupported != FALSE;
    }
    std::printf("note: host relaxed format casting %s\n", g_relaxed_casting ? "supported" : "not supported");

    // 1. Plain CreateCommandQueue / 1 with a console priority in Flags.
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
                                static_cast<D3D12_COMMAND_QUEUE_FLAGS>(kQueuePriorityHigh), 0};
    void* queue = nullptr;
    hr = slot<CreateQueueFn>(dev, kDevCreateCommandQueue)(dev, &qd, __uuidof(ID3D12CommandQueue), &queue);
    CHECK(hr == S_OK && queue, "CreateCommandQueue(priority HIGH) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (queue) {
        D3D12_COMMAND_QUEUE_DESC got{};
        slot<QueueGetDescFn>(queue, kQueueGetDesc)(queue, &got);
        CHECK(got.Flags == D3D12_COMMAND_QUEUE_FLAG_NONE, "CreateCommandQueue: host queue flags 0x%x, want 0",
              static_cast<UINT>(got.Flags));
        release(queue);
    }
    const GUID creator = {0x5d1e0bd5, 0x7c2a, 0x4f0e, {0x9a, 0x51, 0x13, 0x70, 0x77, 0x0b, 0x00, 0x01}};   // any creator ID
    hr = slot<CreateQueue1Fn>(dev, kDevCreateCommandQueue1)(dev, &qd, creator, __uuidof(ID3D12CommandQueue), &queue);
    CHECK(hr == S_OK && queue, "CreateCommandQueue1(priority HIGH) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (queue) {
        D3D12_COMMAND_QUEUE_DESC got{};
        slot<QueueGetDescFn>(queue, kQueueGetDesc)(queue, &got);
        CHECK(got.Flags == D3D12_COMMAND_QUEUE_FLAG_NONE, "CreateCommandQueue1: host queue flags 0x%x, want 0",
              static_cast<UINT>(got.Flags));
        release(queue);
    }

    // 2. CreateHeap / 1 with the indirect-buffer heap flag.
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = 64 * 1024;
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = static_cast<D3D12_HEAP_FLAGS>(D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS | kHeapAllowIndirectBuffers);
    void* buffer_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateHeap)(dev, &hd, __uuidof(ID3D12Heap), &buffer_heap);
    CHECK(hr == S_OK && buffer_heap, "CreateHeap(flag 0x2) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (buffer_heap) {
        D3D12_HEAP_DESC got{};
        slot<HeapGetDescFn>(buffer_heap, kHeapGetDesc)(buffer_heap, &got);
        CHECK((got.Flags & kHeapAllowIndirectBuffers) == 0, "CreateHeap: host heap flags 0x%x hold 0x2", static_cast<UINT>(got.Flags));
    }
    void* heap1 = nullptr;
    hr = slot<CreateHeap1Fn>(dev, kDevCreateHeap1)(dev, &hd, nullptr, __uuidof(ID3D12Heap), &heap1);
    CHECK(hr == S_OK && heap1, "CreateHeap1(flag 0x2) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (heap1) {
        D3D12_HEAP_DESC got{};
        slot<HeapGetDescFn>(heap1, kHeapGetDesc)(heap1, &got);
        CHECK((got.Flags & kHeapAllowIndirectBuffers) == 0, "CreateHeap1: host heap flags 0x%x hold 0x2", static_cast<UINT>(got.Flags));
        release(heap1);
    }

    // 3. GetCopyableFootprints / 1 of a console description equal the host's answer for the PC one.
    const D3D12_RESOURCE_DESC console_tex = texture(kFormatR10G10B10_7E3_A2_FLOAT, 64, kResAllowDcc, kLayout64KbRBank3);
    const D3D12_RESOURCE_DESC pc_tex = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, 64, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT want_fp{}, got_fp{};
    UINT want_rows = 0, got_rows = 0;
    UINT64 want_row = 0, got_row = 0, want_total = 0, got_total = 0;
    slot<FootprintsFn>(dev, kDevGetCopyableFootprints)(dev, &pc_tex, 0, 1, 0, &want_fp, &want_rows, &want_row, &want_total);
    CHECK(want_total != 0 && want_total != UINT64_MAX, "control: host footprints of a PC texture (total=%llu)",
          static_cast<unsigned long long>(want_total));
    slot<FootprintsFn>(dev, kDevGetCopyableFootprints)(dev, &console_tex, 0, 1, 0, &got_fp, &got_rows, &got_row, &got_total);
    CHECK(got_total == want_total && got_rows == want_rows && got_row == want_row &&
              got_fp.Footprint.RowPitch == want_fp.Footprint.RowPitch && got_fp.Footprint.Format == want_fp.Footprint.Format,
          "GetCopyableFootprints(format 116, layout 0x%x): total=%llu pitch=%u format=%d, want %llu/%u/%d", kLayout64KbRBank3,
          static_cast<unsigned long long>(got_total), got_fp.Footprint.RowPitch, static_cast<int>(got_fp.Footprint.Format),
          static_cast<unsigned long long>(want_total), want_fp.Footprint.RowPitch, static_cast<int>(want_fp.Footprint.Format));
    const D3D12_RESOURCE_DESC1 console_tex1 = desc1(console_tex), pc_tex1 = desc1(pc_tex);
    want_total = got_total = 0;
    slot<Footprints1Fn>(dev, kDevGetCopyableFootprints1)(dev, &pc_tex1, 0, 1, 0, &want_fp, &want_rows, &want_row, &want_total);
    slot<Footprints1Fn>(dev, kDevGetCopyableFootprints1)(dev, &console_tex1, 0, 1, 0, &got_fp, &got_rows, &got_row, &got_total);
    CHECK(want_total != 0 && want_total != UINT64_MAX && got_total == want_total &&
              got_fp.Footprint.RowPitch == want_fp.Footprint.RowPitch,
          "GetCopyableFootprints1(format 116, layout 0x%x): total=%llu pitch=%u, want %llu/%u", kLayout64KbRBank3,
          static_cast<unsigned long long>(got_total), got_fp.Footprint.RowPitch, static_cast<unsigned long long>(want_total),
          want_fp.Footprint.RowPitch);

    // 4. CreatePlacedResource1: a buffer with an Xbox flag, the linear console layout and a
    //    preserve bit, on the heap of step 2.
    if (buffer_heap) {
        const UINT flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResAllowIndirectBuffer;
        const D3D12_RESOURCE_DESC1 placed = desc1(buffer(64 * 1024, flags, kLayoutSwizzleLinear));
        void* resource = nullptr;
        hr = slot<CreatePlaced1Fn>(dev, kDevCreatePlacedResource1)(
            dev, buffer_heap, 0, &placed, static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COMMON | kStatePreserveDcc),
            nullptr, __uuidof(ID3D12Resource), &resource);
        CHECK(hr == S_OK && resource, "CreatePlacedResource1(buffer, Xbox bits) hr=0x%08lx", static_cast<unsigned long>(hr));
        if (resource) {
            const D3D12_RESOURCE_DESC got = host_desc(resource);
            CHECK(static_cast<UINT>(got.Flags) == D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS && got.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                  "CreatePlacedResource1: host flags 0x%x layout 0x%x, want 0x4 / ROW_MAJOR", static_cast<UINT>(got.Flags),
                  static_cast<UINT>(got.Layout));
            release(resource);
        }
    }
    release(buffer_heap);

    // 5. CreatePlacedResource2: an R8G8 texture with a console layout, castable to console R4G4
    //    (BetterXen's host format for 190 is R8G8_UNORM, console_formats.h).
    DXGI_FORMAT castable[] = {static_cast<DXGI_FORMAT>(kFormatR4G4_UNORM)};
    const D3D12_RESOURCE_DESC pc_rg = texture(DXGI_FORMAT_R8G8_UNORM, 64, 0, D3D12_TEXTURE_LAYOUT_UNKNOWN);
    const D3D12_RESOURCE_ALLOCATION_INFO rg_info = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &pc_rg);
    hd.SizeInBytes = (rg_info.SizeInBytes + 0xFFFF) & ~0xFFFFull;
    hd.Alignment = 0;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    void* texture_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateHeap)(dev, &hd, __uuidof(ID3D12Heap), &texture_heap);
    CHECK(hr == S_OK && texture_heap, "control: CreateHeap(textures, %llu bytes) hr=0x%08lx",
          static_cast<unsigned long long>(hd.SizeInBytes), static_cast<unsigned long>(hr));
    if (texture_heap) {
        const D3D12_RESOURCE_DESC1 placed = desc1(texture(DXGI_FORMAT_R8G8_UNORM, 64, 0, kLayout64KbRBank3));
        void* resource = nullptr;
        auto placed2 = slot<CreatePlaced2Fn>(dev, kDevCreatePlacedResource2);
        hr = castable_result(placed2(dev, texture_heap, 0, &placed, D3D12_BARRIER_LAYOUT_COMMON, nullptr, 1, castable,
                                     __uuidof(ID3D12Resource), &resource),
                             "CreatePlacedResource2(layout 0x310b, castable 190)");
        if (hr != S_OK) {
            hr = placed2(dev, texture_heap, 0, &placed, D3D12_BARRIER_LAYOUT_COMMON, nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                         &resource);
            CHECK(hr == S_OK && resource, "CreatePlacedResource2(layout 0x%x, no castable list) hr=0x%08lx", kLayout64KbRBank3,
                  static_cast<unsigned long>(hr));
        }
        if (resource) {
            const D3D12_RESOURCE_DESC got = host_desc(resource);
            CHECK(static_cast<UINT>(got.Layout) <= D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE,
                  "CreatePlacedResource2: host layout 0x%x is not a PC layout", static_cast<UINT>(got.Layout));
            release(resource);
        }
        release(texture_heap);
    }
    CHECK(castable[0] == static_cast<DXGI_FORMAT>(kFormatR4G4_UNORM), "the title's castable list is left as it was");

    // 6. CreateReservedResource1 / 2: a texture with a console layout (a reserved texture becomes
    //    64KB_UNDEFINED_SWIZZLE on PC), a preserve bit, an Xbox flag, castable console R4G4.
    {
        const D3D12_RESOURCE_DESC reserved = texture(DXGI_FORMAT_R8G8_UNORM, 64, kResAllowDcc, kLayout64KbRBank3);
        void* resource = nullptr;
        hr = slot<CreateReserved1Fn>(dev, kDevCreateReservedResource1)(
            dev, &reserved, static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COMMON | kStatePreserveCompressedColor), nullptr,
            nullptr, __uuidof(ID3D12Resource), &resource);
        CHECK(hr == S_OK && resource, "CreateReservedResource1(layout 0x%x, Xbox bits) hr=0x%08lx", kLayout64KbRBank3,
              static_cast<unsigned long>(hr));
        if (resource) {
            const D3D12_RESOURCE_DESC got = host_desc(resource);
            CHECK(got.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE && got.Flags == D3D12_RESOURCE_FLAG_NONE,
                  "CreateReservedResource1: host layout 0x%x flags 0x%x, want 64KB_UNDEFINED_SWIZZLE / 0", static_cast<UINT>(got.Layout),
                  static_cast<UINT>(got.Flags));
            release(resource);
        }
        auto reserved2 = slot<CreateReserved2Fn>(dev, kDevCreateReservedResource2);
        hr = castable_result(reserved2(dev, &reserved, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 1, castable,
                                       __uuidof(ID3D12Resource), &resource),
                             "CreateReservedResource2(layout 0x310b, castable 190)");
        if (hr != S_OK) {
            hr = reserved2(dev, &reserved, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 0, nullptr, __uuidof(ID3D12Resource),
                           &resource);
            CHECK(hr == S_OK && resource, "CreateReservedResource2(layout 0x%x, no castable list) hr=0x%08lx", kLayout64KbRBank3,
                  static_cast<unsigned long>(hr));
        }
        if (resource) {
            const D3D12_RESOURCE_DESC got = host_desc(resource);
            CHECK(got.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE && got.Flags == D3D12_RESOURCE_FLAG_NONE,
                  "CreateReservedResource2: host layout 0x%x flags 0x%x, want 64KB_UNDEFINED_SWIZZLE / 0", static_cast<UINT>(got.Layout),
                  static_cast<UINT>(got.Flags));
            release(resource);
        }
    }

    // 7. CreateCommittedResource3: an R8G8 texture castable to console R4G4.
    D3D12_HEAP_PROPERTIES default_heap{}, upload_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    {
        const D3D12_RESOURCE_DESC1 committed = desc1(pc_rg);
        void* resource = nullptr;
        castable_result(slot<CreateCommitted3Fn>(dev, kDevCreateCommittedResource3)(
                            dev, &default_heap, D3D12_HEAP_FLAG_NONE, &committed, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 1,
                            castable, __uuidof(ID3D12Resource), &resource),
                        "CreateCommittedResource3(castable 190)");
        release(resource);
    }

    // 8. Command work: barriers with Xbox bits, and copies whose footprints name console R4G4.
    const QueueDescX qx{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX lx{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void *allocator = nullptr, *list = nullptr, *fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qx, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                             &allocator);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &lx, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

    constexpr UINT kSize = 64, kPitch = 256;   // 64 texels of R8G8 = 128 bytes, padded to the 256-byte pitch alignment
    const D3D12_RESOURCE_DESC staging = buffer(static_cast<UINT64>(kPitch) * kSize, 0, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const D3D12_RESOURCE_DESC target_desc = texture(DXGI_FORMAT_R8G8B8A8_UNORM, kSize, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, 0);
    const D3D12_RESOURCE_DESC rg_desc = texture(kFormatR4G4_UNORM, kSize, 0, 0);
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    void *target = nullptr, *rg = nullptr, *upload = nullptr, *rg_back = nullptr, *target_back = nullptr, *rtv_heap = nullptr;
    committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
              __uuidof(ID3D12Resource), &target);
    committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &rg_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
              &rg);
    committed(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
              __uuidof(ID3D12Resource), &upload);
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
              __uuidof(ID3D12Resource), &rg_back);
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
              __uuidof(ID3D12Resource), &target_back);
    D3D12_DESCRIPTOR_HEAP_DESC dh{};
    dh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    dh.NumDescriptors = 1;
    slot<DescriptorHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &dh, __uuidof(ID3D12DescriptorHeap), &rtv_heap);
    void* upload_bytes = nullptr;
    if (upload) slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &upload_bytes);
    if (!queue || !allocator || !list || !fence || !target || !rg || !upload || !rg_back || !target_back || !rtv_heap ||
        !upload_bytes) {
        std::fprintf(stderr, "FAIL: test_d3d12_xbox_bits_more_sites: command setup\n");
        return 1;
    }
    for (UINT y = 0; y < kSize; ++y) {
        for (UINT x = 0; x < kSize; ++x) {
            auto* p = static_cast<uint8_t*>(upload_bytes) + y * kPitch + x * 2;
            p[0] = static_cast<uint8_t>(x * 4);
            p[1] = static_cast<uint8_t>(y * 4 + 1);
        }
    }

    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = slot<HeapStartFn>(rtv_heap, kDescriptorHeapGetCpuStart)(rtv_heap);
    slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, target, nullptr, rtv);
    const FLOAT red[4] = {1, 0, 0, 1};
    slot<ClearFn>(list, kListClearRenderTargetView)(list, rtv, red, 0, nullptr);

    auto barrier = slot<BarrierFn>(list, kListResourceBarrier);
    D3D12_RESOURCE_BARRIER b[2]{};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;   // differs only in preserve bits: no host meaning
    b[0].Transition.pResource = static_cast<ID3D12Resource*>(target);
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[0].Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_RENDER_TARGET | kStatePreserveCompressedColor);
    b[1] = b[0];   // RT | preserve -> copy source, without a pipeline flush
    b[1].Flags = static_cast<D3D12_RESOURCE_BARRIER_FLAGS>(kBarrierPreventPipelineFlush);
    b[1].Transition.StateBefore = b[0].Transition.StateAfter;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier(list, 2, b);

    D3D12_TEXTURE_COPY_LOCATION tex_loc{}, buf_loc{};
    tex_loc.pResource = static_cast<ID3D12Resource*>(target);
    tex_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    buf_loc.pResource = static_cast<ID3D12Resource*>(target_back);
    buf_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    buf_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kSize * 4};
    slot<CopyRegionFn>(list, kListCopyTextureRegion)(list, &buf_loc, 0, 0, 0, &tex_loc, nullptr);
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;   // to console PRESENT
    b[0].Transition.StateAfter = static_cast<D3D12_RESOURCE_STATES>(kStateXboxPresent);
    barrier(list, 1, b);

    // Upload -> R4G4 texture (footprint 190, CopyTextureRegion) -> readback (footprint 190, X form).
    tex_loc.pResource = static_cast<ID3D12Resource*>(rg);
    buf_loc.pResource = static_cast<ID3D12Resource*>(upload);
    buf_loc.PlacedFootprint.Footprint = {static_cast<DXGI_FORMAT>(kFormatR4G4_UNORM), kSize, kSize, 1, kPitch};
    slot<CopyRegionFn>(list, kListCopyTextureRegion)(list, &tex_loc, 0, 0, 0, &buf_loc, nullptr);
    D3D12_RESOURCE_BARRIER to_source{};
    to_source.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_source.Transition.pResource = static_cast<ID3D12Resource*>(rg);
    to_source.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_source.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    to_source.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier(list, 1, &to_source);
    buf_loc.pResource = static_cast<ID3D12Resource*>(rg_back);
    slot<CopyRegionXFn>(list, kListCopyTextureRegionX)(list, &buf_loc, 0, 0, 0, &tex_loc, nullptr, 0);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0, "GPU work completes");
    CloseHandle(done);
    const HRESULT removed = slot<RemovedReasonFn>(dev, kDevGetDeviceRemovedReason)(dev);
    CHECK(removed == S_OK, "device intact after barriers with Xbox bits: GetDeviceRemovedReason=0x%08lx",
          static_cast<unsigned long>(removed));

    void *rg_bytes = nullptr, *target_bytes = nullptr;
    slot<MapFn>(rg_back, kResMap)(rg_back, 0, nullptr, &rg_bytes);
    slot<MapFn>(target_back, kResMap)(target_back, 0, nullptr, &target_bytes);
    CHECK(rg_bytes && target_bytes, "readback Map");
    if (rg_bytes && target_bytes) {
        unsigned same = 0, reds = 0;
        for (UINT y = 0; y < kSize; ++y) {
            for (UINT x = 0; x < kSize; ++x) {
                const auto* got = static_cast<const uint8_t*>(rg_bytes) + y * kPitch + x * 2;
                const auto* want = static_cast<const uint8_t*>(upload_bytes) + y * kPitch + x * 2;
                same += got[0] == want[0] && got[1] == want[1] ? 1 : 0;
                const auto* p = static_cast<const uint8_t*>(target_bytes) + y * kSize * 4 + x * 4;
                reds += p[0] > 200 && p[1] < 40 && p[2] < 40 && p[3] > 200 ? 1 : 0;
            }
        }
        CHECK(same == kSize * kSize, "bytes round-trip through footprints of format 190: %u of %u texels", same, kSize * kSize);
        CHECK(reds == kSize * kSize, "the cleared target reads back red after the Xbox-bit barriers: %u of %u texels", reds,
              kSize * kSize);
    }

    // 9. Pipelines with console render-target, depth-stencil and vertex formats.
    check_pipelines(dev);

    // 10. Each entry point logs its first translation.
    const std::string log = read_log();
    if (!log.empty()) {
        for (const char* site : {"CreateCommandQueue", "CreateCommandQueue1", "CreateHeap", "CreateHeap1", "GetCopyableFootprints",
                                 "GetCopyableFootprints1", "CreatePlacedResource1", "CreatePlacedResource2",
                                 "CreateReservedResource1", "CreateReservedResource2", "CreateCommittedResource3",
                                 "ResourceBarrier", "CopyTextureRegion", "CreateGraphicsPipelineState", "CreatePipelineState"}) {
            if (!g_pipelines_ran && std::string(site).find("PipelineState") != std::string::npos) continue;
            const std::string needle = std::string("first seen in ") + site + ")";
            CHECK(log.find(needle) != std::string::npos, "%s logs its first translation", site);
        }
        CHECK(log.find("Xbox-only resource barrier flag value 0x10000") != std::string::npos,
              "PREVENT_PIPELINE_FLUSH is logged as removed");
        CHECK(log.find("xbox_transition_dropped") != std::string::npos, "the transition that differs only in Xbox bits is logged");
        if (!g_relaxed_casting) {
            for (const char* method : {"CreatePlacedResource2", "CreateReservedResource2", "CreateCommittedResource3"}) {
                const std::string needle = std::string("::") + method + " hr=0x80070057";
                CHECK(log.find(needle) != std::string::npos, "the host's refusal of %s's castable list is logged", method);
            }
        }
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    void* const objects[] = {rtv_heap, target_back, rg_back, upload, rg, target, fence, list, allocator, queue, dev};
    for (void* object : objects) slot<ReleaseFn>(object, kRelease)(object);
    std::printf("%s: test_d3d12_xbox_bits_more_sites (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed,
                g_checks);
    return g_failed ? 1 : 0;
}
