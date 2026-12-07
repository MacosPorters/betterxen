/*
 * Conformance test: console pipelines requesting conservative rasterization or an unsupported
 * ForcedSampleCount are sanitized against host support instead of being refused with E_INVALIDARG.
 *
 * Uses the same minimal GFX10.3 vertex/pixel pair as test_d3d12_console_pipeline_first_draw to draw
 * a solid full-screen quad of colour (1.0, 0.5, 0.25, 1.0) into:
 *   1. An R8G8B8A8_UNORM target with ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
 *   2. An R8G8_UNORM target with ForcedSampleCount = 8 (exceeding Apple Silicon's 4x MSAA limit).
 */
#include <windows.h>
#include <d3d12.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateRenderTargetView = 20, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73, kDevCreatePipelineState = 86;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListDrawInstanced = 12, kListCopyTextureRegion = 16;
constexpr int kListIASetPrimitiveTopology = 20, kListRSSetViewports = 21, kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetGraphicsRootSignature = 34;
constexpr int kListIASetVertexBuffers = 48, kListOMSetRenderTargets = 50, kListClearRenderTargetView = 52;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr int kAllocReset = 8, kListReset = 10;

constexpr UINT kSize = 64;

const uint32_t kVs[] = {0xbe842104, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020504, 0xf800020f, 0x030a0908, 0xbf810000};
const uint32_t kPs[] = {0xbefc0302, 0xc8080000, 0xc8090001, 0xc80c0100, 0xc80d0101, 0xc8100200,
                        0xc8110201, 0x7e0a02f2, 0xf800180f, 0x05040302, 0xbf810000};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                        \
    do {                                                                                        \
        ++g_checks;                                                                             \
        if (!(cond)) {                                                                          \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "FAIL: test_d3d12_console_rasterizer:%d: ", __LINE__);         \
            std::fprintf(stderr, __VA_ARGS__);                                                  \
            std::fprintf(stderr, "\n");                                                         \
        }                                                                                       \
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
using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using AllocResetFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ListResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using DrawFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT);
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
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }
void put64(std::vector<uint8_t>& out, size_t at, uint64_t value) { std::memcpy(out.data() + at, &value, 8); }

uint32_t adler32(const std::vector<uint8_t>& data) {
    uint32_t a = 1, b = 0;
    for (uint8_t byte : data) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

std::vector<uint8_t> console_container(const uint32_t* words, size_t count, uint32_t fspx_stage) {
    std::vector<uint8_t> code(12 + count * 4, 0);
    put32(code, 0, 0xD5800000u);
    std::memcpy(code.data() + 12, words, count * 4);
    constexpr size_t kBase = 16, kRecord = 0x80, kCodeOffset = 0xA0;
    std::vector<uint8_t> fssm(kBase + kCodeOffset, 0);
    std::memcpy(fssm.data(), "FSSM", 4);
    for (size_t s = 0x18; s < 0x78; s += 8) put64(fssm, s, 0xDEADBEEFDEADBEEFull);
    put64(fssm, 0x30, kRecord);
    put64(fssm, kBase + kRecord, kCodeOffset);
    put64(fssm, kBase + kRecord + 8, code.size());
    fssm.insert(fssm.end(), code.begin(), code.end());
    std::vector<uint8_t> zlib = {0x78, 0x01, 0x01};
    const uint16_t len = static_cast<uint16_t>(fssm.size());
    const uint16_t nlen = static_cast<uint16_t>(~len);
    zlib.insert(zlib.end(), {static_cast<uint8_t>(len), static_cast<uint8_t>(len >> 8), static_cast<uint8_t>(nlen),
                             static_cast<uint8_t>(nlen >> 8)});
    zlib.insert(zlib.end(), fssm.begin(), fssm.end());
    const uint32_t sum = adler32(fssm);
    zlib.insert(zlib.end(), {static_cast<uint8_t>(sum >> 24), static_cast<uint8_t>(sum >> 16), static_cast<uint8_t>(sum >> 8),
                             static_cast<uint8_t>(sum)});
    std::vector<uint8_t> chunk(40 + 24, 0);
    std::memcpy(chunk.data(), "FSPX", 4);
    put32(chunk, 4, 1);
    put32(chunk, 8, 1);
    put32(chunk, 16, 1);
    put32(chunk, 20, 28);
    put32(chunk, 24, 12);
    put32(chunk, 28, fspx_stage);
    put32(chunk, 32, 6);
    std::memcpy(chunk.data() + 40, "XBCH", 4);
    put32(chunk, 44, 1);
    put64(chunk, 48, zlib.size());
    put64(chunk, 56, fssm.size());
    chunk.insert(chunk.end(), zlib.begin(), zlib.end());
    while (chunk.size() % 4) chunk.push_back(0);
    const uint32_t total = 32 + 4 + 8 + static_cast<uint32_t>(chunk.size());
    std::vector<uint8_t> out(total, 0);
    std::memcpy(out.data(), "DXBC", 4);
    put32(out, 20, 1);
    put32(out, 24, total);
    put32(out, 28, 1);
    put32(out, 32, 36);
    std::memcpy(out.data() + 36, "ACCC", 4);
    put32(out, 40, static_cast<uint32_t>(chunk.size()));
    std::memcpy(out.data() + 44, chunk.data(), chunk.size());
    return out;
}

struct Stream {
    std::vector<uint8_t> bytes;
    template <typename T>
    void add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const T& payload) {
        struct alignas(void*) Subobject {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
            T payload;
        };
        Subobject s{};
        s.type = type;
        s.payload = payload;
        const auto* raw = reinterpret_cast<const uint8_t*>(&s);
        bytes.insert(bytes.end(), raw, raw + sizeof(s));
    }
};

struct Vertex {
    float x, y;
    float r, g, b;
};

D3D12_RASTERIZER_DESC default_rasterizer() {
    D3D12_RASTERIZER_DESC r{};
    r.FillMode = D3D12_FILL_MODE_SOLID;
    r.CullMode = D3D12_CULL_MODE_NONE;
    r.DepthClipEnable = TRUE;
    r.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    return r;
}

} // namespace

int main() {
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-rast-cache-%lu-%lu", temp, static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long>(GetTickCount()));
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");
    SetEnvironmentVariableA("BX_SHADER_CACHE", cache);

    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(
                                 reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    HMODULE dxc = LoadLibraryA("dxcompiler.dll");
    if (!serialize || !dxc) {
        std::printf("SKIP: test_d3d12_console_rasterizer: %s\n",
                    dxc ? "no root-signature serializer in this bottle"
                        : "no dxcompiler.dll beside the shims (run with bx-cli run --gdk-libraries)");
        return 77;
    }

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_rasterizer: host lacks Xbox-layout device\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "D3D12XboxCreateDevice hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    CHECK(SUCCEEDED(slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue)),
          "CreateCommandQueueX");
    CHECK(SUCCEEDED(slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(
              dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator)),
          "CreateCommandAllocator");
    CHECK(SUCCEEDED(slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr,
                                                                     __uuidof(ID3D12GraphicsCommandList), &list)),
          "CreateCommandListX");
    CHECK(SUCCEEDED(slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence)),
          "CreateFence");

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    CHECK(SUCCEEDED(serialize(&root_desc, &blob, &err)) && blob != nullptr, "serialize root signature");
    void* root = nullptr;
    CHECK(SUCCEEDED(slot<CreateRootFn>(dev, kDevCreateRootSignature)(
              dev, 0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &root)),
          "CreateRootSignature");
    if (blob) blob->Release();
    if (err) err->Release();

    // Full-screen quad with constant colour (1.0, 0.5, 0.25).
    const Vertex verts[6] = {
        {-1.0f, -1.0f, 1.0f, 0.5f, 0.25f}, {-1.0f, 1.0f, 1.0f, 0.5f, 0.25f}, {1.0f, -1.0f, 1.0f, 0.5f, 0.25f},
        {1.0f, -1.0f, 1.0f, 0.5f, 0.25f},  {-1.0f, 1.0f, 1.0f, 0.5f, 0.25f}, {1.0f, 1.0f, 1.0f, 0.5f, 0.25f},
    };
    D3D12_HEAP_PROPERTIES upload_heap{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC vb_desc{};
    vb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    vb_desc.Width = sizeof(verts);
    vb_desc.Height = 1;
    vb_desc.DepthOrArraySize = 1;
    vb_desc.MipLevels = 1;
    vb_desc.SampleDesc.Count = 1;
    vb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* vb = nullptr;
    CHECK(SUCCEEDED(slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
              dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &vb_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
              __uuidof(ID3D12Resource), &vb)),
          "create VB");
    void* mapped = nullptr;
    CHECK(SUCCEEDED(slot<MapFn>(vb, kResMap)(vb, 0, nullptr, &mapped)) && mapped, "map VB");
    if (mapped) std::memcpy(mapped, verts, sizeof(verts));
    const D3D12_VERTEX_BUFFER_VIEW vbv{slot<GetGpuVaFn>(vb, kResGetGpuVirtualAddress)(vb), sizeof(verts), sizeof(Vertex)};

    const std::vector<uint8_t> vs_blob = console_container(kVs, sizeof(kVs) / 4, 2);
    const std::vector<uint8_t> ps_blob = console_container(kPs, sizeof(kPs) / 4, 1);
    const D3D12_INPUT_ELEMENT_DESC elements[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    auto make_pso = [&](DXGI_FORMAT fmt, const D3D12_RASTERIZER_DESC& rast) -> void* {
        Stream s;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE{vs_blob.data(), vs_blob.size()});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{ps_blob.data(), ps_blob.size()});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC{elements, 2});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, rast);
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        D3D12_RT_FORMAT_ARRAY rts{};
        rts.NumRenderTargets = 1;
        rts.RTFormats[0] = fmt;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, rts);
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{s.bytes.size(), s.bytes.data()};
        void* pso = nullptr;
        const HRESULT pso_hr = slot<CreateStreamFn>(dev, kDevCreatePipelineState)(dev, &desc, __uuidof(ID3D12PipelineState), &pso);
        CHECK(SUCCEEDED(pso_hr) && pso != nullptr, "CreatePipelineState hr=0x%08lx", static_cast<unsigned long>(pso_hr));
        return pso;
    };

    D3D12_RASTERIZER_DESC cons_rast = default_rasterizer();
    cons_rast.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
    void* cons_pso = make_pso(DXGI_FORMAT_R8G8B8A8_UNORM, cons_rast);

    D3D12_RASTERIZER_DESC forced_rast = default_rasterizer();
    forced_rast.ForcedSampleCount = 8;
    void* forced_pso = make_pso(DXGI_FORMAT_R8G8_UNORM, forced_rast);

    HANDLE ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    UINT64 fence_val = 0;

    auto draw_and_read = [&](void* pso, DXGI_FORMAT fmt, UINT bpp, const char* label, std::vector<uint8_t>& out_pixel) {
        D3D12_DESCRIPTOR_HEAP_DESC hdesc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        void* rtv_heap = nullptr;
        CHECK(SUCCEEDED(slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hdesc, __uuidof(ID3D12DescriptorHeap), &rtv_heap)),
              "%s: CreateDescriptorHeap", label);
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);

        D3D12_HEAP_PROPERTIES def_heap{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rt_desc{};
        rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rt_desc.Width = kSize;
        rt_desc.Height = kSize;
        rt_desc.DepthOrArraySize = 1;
        rt_desc.MipLevels = 1;
        rt_desc.Format = fmt;
        rt_desc.SampleDesc.Count = 1;
        rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        void* rt = nullptr;
        CHECK(SUCCEEDED(slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
                  dev, &def_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                  __uuidof(ID3D12Resource), &rt)),
              "%s: create RT", label);
        slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, rt, nullptr, rtv);

        const UINT row_pitch = (kSize * bpp + 255u) & ~255u;
        D3D12_HEAP_PROPERTIES rb_heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC rb_desc{};
        rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rb_desc.Width = static_cast<UINT64>(row_pitch) * kSize;
        rb_desc.Height = 1;
        rb_desc.DepthOrArraySize = 1;
        rb_desc.MipLevels = 1;
        rb_desc.SampleDesc.Count = 1;
        rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* rb = nullptr;
        CHECK(SUCCEEDED(slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
                  dev, &rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                  __uuidof(ID3D12Resource), &rb)),
              "%s: create readback", label);

        if (fence_val > 0) {
            CHECK(SUCCEEDED(slot<AllocResetFn>(allocator, kAllocReset)(allocator)), "%s: allocator reset", label);
            CHECK(SUCCEEDED(slot<ListResetFn>(list, kListReset)(list, allocator, nullptr)), "%s: list reset", label);
        }

        const FLOAT clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        slot<ClearFn>(list, kListClearRenderTargetView)(list, rtv, clear, 0, nullptr);
        slot<SetTargetsFn>(list, kListOMSetRenderTargets)(list, 1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(kSize), static_cast<float>(kSize), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
        slot<ViewportsFn>(list, kListRSSetViewports)(list, 1, &vp);
        slot<ScissorsFn>(list, kListRSSetScissorRects)(list, 1, &sc);
        slot<SetObjectFn>(list, kListSetGraphicsRootSignature)(list, root);
        slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
        slot<TopologyFn>(list, kListIASetPrimitiveTopology)(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        slot<SetVbFn>(list, kListIASetVertexBuffers)(list, 0, 1, &vbv);
        slot<DrawFn>(list, kListDrawInstanced)(list, 6, 1, 0, 0);

        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = static_cast<ID3D12Resource*>(rt);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);

        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = static_cast<ID3D12Resource*>(rt);
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = static_cast<ID3D12Resource*>(rb);
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint.Footprint.Format = fmt;
        dst_loc.PlacedFootprint.Footprint.Width = kSize;
        dst_loc.PlacedFootprint.Footprint.Height = kSize;
        dst_loc.PlacedFootprint.Footprint.Depth = 1;
        dst_loc.PlacedFootprint.Footprint.RowPitch = row_pitch;
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst_loc, 0, 0, 0, &src_loc, nullptr);

        CHECK(SUCCEEDED(slot<CloseFn>(list, kListClose)(list)), "%s: Close", label);
        void* lists[1] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
        ++fence_val;
        CHECK(SUCCEEDED(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, fence_val)), "%s: Signal", label);
        CHECK(SUCCEEDED(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, fence_val, ev)), "%s: SetEvent", label);
        CHECK(WaitForSingleObject(ev, 10000) == WAIT_OBJECT_0, "%s: GPU wait", label);

        void* px = nullptr;
        CHECK(SUCCEEDED(slot<MapFn>(rb, kResMap)(rb, 0, nullptr, &px)) && px != nullptr, "%s: map readback", label);
        out_pixel.assign(bpp, 0);
        if (px) {
            const auto* row = static_cast<const uint8_t*>(px) + static_cast<size_t>(kSize / 2) * row_pitch +
                              static_cast<size_t>(kSize / 2) * bpp;
            std::memcpy(out_pixel.data(), row, bpp);
        }
        slot<ReleaseFn>(rb, kRelease)(rb);
        slot<ReleaseFn>(rt, kRelease)(rt);
        slot<ReleaseFn>(rtv_heap, kRelease)(rtv_heap);
    };

    std::vector<uint8_t> p1;
    draw_and_read(cons_pso, DXGI_FORMAT_R8G8B8A8_UNORM, 4, "conservative_raster", p1);
    CHECK(p1.size() == 4 && std::abs(int(p1[0]) - 255) <= 2 && std::abs(int(p1[1]) - 128) <= 2 &&
              std::abs(int(p1[2]) - 64) <= 2,
          "conservative_raster pixel=(%u,%u,%u,%u) want (255,128,64,255)", p1[0], p1[1], p1[2], p1[3]);

    std::vector<uint8_t> p2;
    draw_and_read(forced_pso, DXGI_FORMAT_R8G8_UNORM, 2, "forced_sample_8", p2);
    CHECK(p2.size() == 2 && std::abs(int(p2[0]) - 255) <= 2 && std::abs(int(p2[1]) - 128) <= 2,
          "forced_sample_8 pixel=(%u,%u) want (255,128)", p2[0], p2[1]);

    CloseHandle(ev);
    if (cons_pso) slot<ReleaseFn>(cons_pso, kRelease)(cons_pso);
    if (forced_pso) slot<ReleaseFn>(forced_pso, kRelease)(forced_pso);
    if (vb) slot<ReleaseFn>(vb, kRelease)(vb);
    if (root) slot<ReleaseFn>(root, kRelease)(root);
    if (fence) slot<ReleaseFn>(fence, kRelease)(fence);
    if (list) slot<ReleaseFn>(list, kRelease)(list);
    if (allocator) slot<ReleaseFn>(allocator, kRelease)(allocator);
    if (queue) slot<ReleaseFn>(queue, kRelease)(queue);
    slot<ReleaseFn>(dev, kRelease)(dev);

    if (g_failed) {
        std::printf("FAIL: test_d3d12_console_rasterizer (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_console_rasterizer (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
