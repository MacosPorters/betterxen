/*
 * Conformance test: console rectangle lists.
 *
 * Contract (Xbox Series GDK d3d12_xs.h): D3D_PRIMITIVE_TOPOLOGY_RECTLIST = 17 is an Xbox
 * extension that takes three vertices per rectangle, and a pipeline that draws it has topology
 * type D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT = 19. The fourth corner is v0 + v2 - v1, and
 * attributes are extended the same way (the convention of rectangle lists since Direct3D 9 on
 * Xbox; recorded here as the contract the shim implements).
 *
 * PC Direct3D 12 has neither value. The test renders into a 128x128 target through an
 * Xbox-layout device and reads the pixels back:
 *   - top-left quadrant: one rectangle with three differently coloured vertices. Every pixel must
 *     be covered (a single triangle covers half), and the corner that has no vertex of its own
 *     must show v0 + v2 - v1;
 *   - bottom-left quadrant: two rectangles in one draw that starts at a non-zero first vertex;
 *   - top-right quadrant: an ordinary triangle list afterwards, which must still work;
 *   - bottom-right quadrant: nothing drawn, including by an indexed rectangle-list draw, which
 *     is not emulated and must be logged as unimplemented.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 10 CreateGraphicsPipelineState, 14 CreateDescriptorHeap, 16 CreateRootSignature,
 * 20 CreateRenderTargetView, 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX,
 * 73 CreateCommandListX; resource 8 Map, 11 GetGPUVirtualAddress; descriptor heap 9
 * GetCPUDescriptorHandleForHeapStart; command list 9 Close, 12 DrawInstanced,
 * 13 DrawIndexedInstanced, 16 CopyTextureRegion, 20 IASetPrimitiveTopology, 21 RSSetViewports,
 * 22 RSSetScissorRects, 25 SetPipelineState, 26 ResourceBarrier, 34 SetGraphicsRootSignature,
 * 48 IASetVertexBuffers, 50 OMSetRenderTargets, 52 ClearRenderTargetView; queue 10
 * ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateGraphicsPipelineState = 10, kDevCreateDescriptorHeap = 14;
constexpr int kDevCreateRootSignature = 16, kDevCreateRenderTargetView = 20, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListDrawInstanced = 12, kListDrawIndexedInstanced = 13, kListCopyTextureRegion = 16;
constexpr int kListIASetPrimitiveTopology = 20, kListRSSetViewports = 21, kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetGraphicsRootSignature = 34;
constexpr int kListIASetVertexBuffers = 48, kListOMSetRenderTargets = 50, kListClearRenderTargetView = 52;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

constexpr auto kRectList = static_cast<D3D12_PRIMITIVE_TOPOLOGY>(17);            // D3D_PRIMITIVE_TOPOLOGY_RECTLIST
constexpr auto kTopologyTypeRect = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(19);   // D3D12XBOX_PRIMITIVE_TOPOLOGY_TYPE_RECT
constexpr UINT kSize = 128;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                           \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(cond)) {                                                             \
            ++g_failed;                                                            \
            std::fprintf(stderr, "FAIL: test_d3d12_rect_list:%d: ", __LINE__);     \
            std::fprintf(stderr, __VA_ARGS__);                                     \
            std::fprintf(stderr, "\n");                                            \
        }                                                                          \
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
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreatePsoFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using DrawFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT);
using DrawIndexedFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, INT, UINT);
using CopyTextureFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using TopologyFn = void(STDMETHODCALLTYPE*)(void*, D3D12_PRIMITIVE_TOPOLOGY);
using ViewportsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_VIEWPORT*);
using ScissorsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RECT*);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using SetVbFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using SetTargetsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                      ID3DBlob**);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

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
    const HRESULT hr = fn(kShader, sizeof(kShader) - 1, "rect_list", nullptr, nullptr, entry, target, 0, 0, &code, &errors);
    if (FAILED(hr) && errors) std::fprintf(stderr, "D3DCompile(%s): %s\n", entry, static_cast<const char*>(errors->GetBufferPointer()));
    if (errors) errors->Release();
    return SUCCEEDED(hr) ? code : nullptr;
}

struct Vertex {
    float x, y;
    float r, g, b, a;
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

// bx_log_emit writes one object per line, with the event immediately before the detail:
// "event":"unimpl_api","detail":"<dll>!<symbol>". A stub_caller line repeats the symbol and must not count.
size_t count_of(const std::string& text, const char* stub) {
    const std::string needle = std::string("\"event\":\"unimpl_api\",\"detail\":\"d3d12_xs.dll!") + stub + "\"";
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size())) ++n;
    return n;
}

struct Pixel {
    int r, g, b;
};

const uint8_t* g_pixels = nullptr;
constexpr UINT kRowPitch = kSize * 4;   // 512: a multiple of the 256-byte texture data pitch alignment

Pixel at(UINT x, UINT y) {
    const uint8_t* p = g_pixels + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
    return {p[0], p[1], p[2]};
}

bool is_clear(Pixel p) { return p.r < 40 && p.g > 215 && p.b < 40; }   // the clear colour is green

/* Pixels of the half-open quadrant [x0, x0+64) x [y0, y0+64) that still show the clear colour. */
unsigned clear_pixels(UINT x0, UINT y0) {
    unsigned n = 0;
    for (UINT y = y0; y < y0 + kSize / 2; ++y) {
        for (UINT x = x0; x < x0 + kSize / 2; ++x) n += is_clear(at(x, y)) ? 1 : 0;
    }
    return n;
}

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_rect_list: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(
                                 reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    ID3DBlob* vs = compile("vs", "vs_5_0");
    ID3DBlob* ps = compile("ps", "ps_5_0");
    if (!serialize || !vs || !ps) {
        std::printf("SKIP: test_d3d12_rect_list: no shader compiler or root-signature serializer in this bottle\n");
        return 77;
    }

    // Queue, allocator, list, fence.
    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                             &allocator);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

    // Root signature (input assembler only) and the pipeline, created with the console's
    // rectangle topology type.
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* root_blob = nullptr;
    hr = serialize(&root_desc, &root_blob, nullptr);
    void* root = nullptr;
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                              __uuidof(ID3D12RootSignature), &root);
    }
    CHECK(hr == S_OK && root, "CreateRootSignature hr=0x%08lx", static_cast<unsigned long>(hr));

    const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    auto pipeline_desc = [&](D3D12_PRIMITIVE_TOPOLOGY_TYPE type) {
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
        d.PrimitiveTopologyType = type;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        return d;
    };
    void* rect_pipeline = nullptr;
    void* triangle_pipeline = nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = pipeline_desc(kTopologyTypeRect);
    hr = slot<CreatePsoFn>(dev, kDevCreateGraphicsPipelineState)(dev, &pd, __uuidof(ID3D12PipelineState), &rect_pipeline);
    CHECK(hr == S_OK && rect_pipeline, "CreateGraphicsPipelineState(topology type RECT) hr=0x%08lx", static_cast<unsigned long>(hr));
    pd = pipeline_desc(D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    hr = slot<CreatePsoFn>(dev, kDevCreateGraphicsPipelineState)(dev, &pd, __uuidof(ID3D12PipelineState), &triangle_pipeline);
    CHECK(hr == S_OK && triangle_pipeline, "CreateGraphicsPipelineState(TRIANGLE) hr=0x%08lx", static_cast<unsigned long>(hr));

    // Render target, its view, the readback buffer and the vertex buffer.
    D3D12_HEAP_PROPERTIES default_heap{}, upload_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = kSize;
    target_desc.Height = kSize;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    target_desc.SampleDesc.Count = 1;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* target = nullptr;
    void* readback = nullptr;
    void* vertices = nullptr;
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    hr = committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                   __uuidof(ID3D12Resource), &target);
    CHECK(hr == S_OK && target, "render target hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Width = static_cast<UINT64>(kRowPitch) * kSize;
    hr = committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                   __uuidof(ID3D12Resource), &readback);
    CHECK(hr == S_OK && readback, "readback buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Width = 64 * 1024;
    hr = committed(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                   __uuidof(ID3D12Resource), &vertices);
    CHECK(hr == S_OK && vertices, "vertex buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &heap_desc, __uuidof(ID3D12DescriptorHeap), &rtv_heap);
    CHECK(hr == S_OK && rtv_heap, "RTV heap hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!queue || !allocator || !list || !fence || !root || !rect_pipeline || !triangle_pipeline || !target || !readback ||
        !vertices || !rtv_heap) {
        std::fprintf(stderr, "FAIL: test_d3d12_rect_list: setup\n");
        return 1;
    }
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);
    slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, target, nullptr, rtv);

    const float R[4] = {1, 0, 0, 1}, K[4] = {0, 0, 0, 1}, B[4] = {0, 0, 1, 1}, W[4] = {1, 1, 1, 1}, Y[4] = {1, 1, 0, 1};
    auto v = [](float x, float y, const float* c) { return Vertex{x, y, c[0], c[1], c[2], c[3]}; };
    const Vertex data[] = {
        // 0..2: one rectangle over the top-left quadrant; the corner (0, 1) has no vertex.
        v(-1, 1, R), v(-1, 0, K), v(0, 0, B),
        // 3..8: two rectangles that together cover the bottom-left quadrant.
        v(-1, 0, W), v(-1, -1, W), v(-0.5f, -1, W),
        v(-0.5f, 0, W), v(-0.5f, -1, W), v(0, -1, W),
        // 9..11: a triangle inside the top-right quadrant, drawn as a triangle list.
        v(0.1f, 0.9f, Y), v(0.9f, 0.9f, Y), v(0.1f, 0.1f, Y),
    };
    void* mapped = nullptr;
    hr = slot<MapFn>(vertices, kResMap)(vertices, 0, nullptr, &mapped);
    CHECK(hr == S_OK && mapped, "vertex buffer Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!mapped) return 1;
    std::memcpy(mapped, data, sizeof(data));
    const D3D12_VERTEX_BUFFER_VIEW vbv{slot<GetGpuVaFn>(vertices, kResGetGpuVirtualAddress)(vertices), sizeof(data), sizeof(Vertex)};

    const std::string before = read_log();
    const size_t stubs_before = count_of(before, "DrawIndexedInstanced(rectangle list)");

    // Record.
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
    const FLOAT green[4] = {0, 1, 0, 1};
    slot<SetObjectFn>(list, kListSetGraphicsRootSignature)(list, root);
    slot<SetTargetsFn>(list, kListOMSetRenderTargets)(list, 1, &rtv, FALSE, nullptr);
    slot<ViewportsFn>(list, kListRSSetViewports)(list, 1, &viewport);
    slot<ScissorsFn>(list, kListRSSetScissorRects)(list, 1, &scissor);
    slot<ClearFn>(list, kListClearRenderTargetView)(list, rtv, green, 0, nullptr);
    slot<SetVbFn>(list, kListIASetVertexBuffers)(list, 0, 1, &vbv);

    slot<SetObjectFn>(list, kListSetPipelineState)(list, rect_pipeline);
    slot<TopologyFn>(list, kListIASetPrimitiveTopology)(list, kRectList);
    slot<DrawFn>(list, kListDrawInstanced)(list, 3, 1, 0, 0);          // one rectangle
    slot<DrawFn>(list, kListDrawInstanced)(list, 6, 1, 3, 0);          // two rectangles from vertex 3
    slot<DrawIndexedFn>(list, kListDrawIndexedInstanced)(list, 3, 1, 0, 0, 0);   // not emulated: logged, draws nothing

    slot<SetObjectFn>(list, kListSetPipelineState)(list, triangle_pipeline);
    slot<TopologyFn>(list, kListIASetPrimitiveTopology)(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    slot<DrawFn>(list, kListDrawInstanced)(list, 3, 1, 9, 0);          // an ordinary triangle afterwards

    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = static_cast<ID3D12Resource*>(target);
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &to_copy);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = static_cast<ID3D12Resource*>(readback);
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kRowPitch};
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = static_cast<ID3D12Resource*>(target);
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0, "GPU work completes");
    CloseHandle(done);

    void* result = nullptr;
    hr = slot<MapFn>(readback, kResMap)(readback, 0, nullptr, &result);
    CHECK(hr == S_OK && result, "readback Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!result) return 1;
    g_pixels = static_cast<const uint8_t*>(result);

    // Control: the clear reached the target and the untouched quadrant kept it.
    const unsigned half = kSize / 2, quadrant = half * half;
    CHECK(clear_pixels(half, half) == quadrant, "bottom-right quadrant: %u of %u pixels show the clear colour", clear_pixels(half, half),
          quadrant);

    // Top-left: the whole rectangle is covered, and the fourth corner is v0 + v2 - v1.
    CHECK(clear_pixels(0, 0) == 0, "top-left rectangle: %u pixel(s) are not covered (a single triangle leaves about %u)",
          clear_pixels(0, 0), quadrant / 2);
    Pixel p = at(2, 2);
    CHECK(p.r > 200 && p.g < 40 && p.b < 40, "corner v0 is red: (%d, %d, %d)", p.r, p.g, p.b);
    p = at(2, half - 3);
    CHECK(p.r < 40 && p.g < 40 && p.b < 40, "corner v1 is black: (%d, %d, %d)", p.r, p.g, p.b);
    p = at(half - 3, half - 3);
    CHECK(p.r < 40 && p.g < 40 && p.b > 200, "corner v2 is blue: (%d, %d, %d)", p.r, p.g, p.b);
    p = at(half - 3, 2);
    CHECK(p.r > 200 && p.g < 40 && p.b > 200, "the fourth corner is v0 + v2 - v1 = magenta: (%d, %d, %d)", p.r, p.g, p.b);

    // Bottom-left: two rectangles from a non-zero first vertex cover the quadrant in white.
    CHECK(clear_pixels(0, half) == 0, "bottom-left (two rectangles in one draw): %u pixel(s) are not covered", clear_pixels(0, half));
    p = at(half - 3, half + 3);
    CHECK(p.r > 215 && p.g > 215 && p.b > 215, "second rectangle's fourth corner is white: (%d, %d, %d)", p.r, p.g, p.b);

    // Top-right: the triangle list afterwards draws a triangle, and only a triangle.
    p = at(half + 13, 13);   // near (0.2, 0.8): inside
    CHECK(p.r > 215 && p.g > 215 && p.b < 40, "the triangle drawn afterwards is yellow inside: (%d, %d, %d)", p.r, p.g, p.b);
    p = at(kSize - 8, half - 8);   // near (0.88, 0.12): outside the triangle
    CHECK(is_clear(p), "the triangle list is not turned into a rectangle: (%d, %d, %d)", p.r, p.g, p.b);

    const std::string after = read_log();
    if (!after.empty()) {
        CHECK(count_of(after, "DrawIndexedInstanced(rectangle list)") - stubs_before == 1,
              "the indexed rectangle-list draw is logged as unimplemented once (logged %zu time(s))",
              count_of(after, "DrawIndexedInstanced(rectangle list)") - stubs_before);
    } else {
        std::printf("note: no BX_LOG_FILE; the log check did not run\n");
    }

    for (void* object : {rtv_heap, vertices, readback, target, triangle_pipeline, rect_pipeline, root, fence, list, allocator, queue,
                         dev}) {
        slot<ReleaseFn>(object, kRelease)(object);
    }
    std::printf("%s: test_d3d12_rect_list (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
