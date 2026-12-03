/*
 * Conformance test: a console mesh-shader pipeline with no pixel shader (a depth-only pass) is
 * translated at first use and drawn by DispatchMeshX.
 *
 * In a run of the target build, at least 2,048 mesh-shader pipelines without a pixel shader were
 * refused and at least 131,072 DispatchMesh calls skipped: depth-only mesh passes. D3D12 allows a
 * mesh pipeline without a pixel shader; the rasterizer writes depth.
 *
 * The mesh shader is test_d3d12_console_mesh_pipeline's (llvm-mc, gfx1030, wave64): group g draws a
 * quad over the column x in [32 g, 32 g + 32) of a 128 x 128 target at clip-space z = 0. The
 * pipeline has the mesh shader alone, no render targets, a D32_FLOAT depth target with depth
 * writes and comparison ALWAYS. Each depth target is cleared to 1.0, so after the draw a pixel of
 * a drawn column holds depth 0.0 and every other pixel 1.0 (values from the program and the
 * rasterization rules).
 *
 * Checked, through an Xbox-layout device with BX_CONSOLE_SHADERS=1:
 *   1. CreatePipelineState succeeds for the console MS-only stream, with no PS subobject and with an
 *      empty one (a non-null pointer, length 0);
 *   2. DispatchMeshX(4) with the first writes depth 0 in all four columns;
 *   3. DispatchMesh(2, 1, 1) with the second writes depth 0 in the first two columns, the rest 1.0;
 *   4. the log: the pipeline is translated, no "is not drawn", no host refusal, and no
 *      "a mesh shader without a pixel shader" refusal.
 *
 * Slots (Xbox-layout tables, ADR 0009): as test_d3d12_console_mesh_pipeline, plus device
 * 21 CreateDepthStencilView and command list 51 ClearDepthStencilView.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateRenderTargetView = 20, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73, kDevCreatePipelineState = 86;
constexpr int kResMap = 8, kHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListCopyTextureRegion = 16, kListRSSetViewports = 21, kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetGraphicsRootSignature = 34;
constexpr int kListOMSetRenderTargets = 50, kListClearDepthStencilView = 51;
constexpr int kDevCreateDepthStencilView = 21;
constexpr int kListDispatchMeshX = 100, kListDispatchMesh = 129;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

/* The GDK's pipeline subobject number of a mesh shader (shims/d3d12_xs/proxy.cpp, #813). */
constexpr UINT kXboxSubobjectMS = 24;

constexpr UINT kSize = 128;
constexpr UINT kRowPitch = kSize * 4;
constexpr UINT kColumn = 32;   // pixels per group: 0.5 of the clip-space width

/* The mesh shader above (llvm-mc, gfx1030, +wavefrontsize64). */
const uint32_t kMs[] = {
    0xd7650000, 0x020100c1, 0xd7660000, 0x020200c1, 0x9380ff03, 0x00040018, 0x8f008600, 0x4a000000, 0x7e020505,
    0x90018701, 0x7d840080, 0xbe84246a, 0xbf880003, 0xbefc03ff, 0x00002004, 0xbf900009, 0xbefe0404, 0x7e0402ff,
    0x00200400, 0x7d840080, 0x020204ff, 0x00300402, 0x7d880082, 0xbe86246a, 0xbf880002, 0xf8000941, 0x00000001,
    0xbefe0406, 0x7d880084, 0xbe88246a, 0xbf880014, 0x36040081, 0x2c060081, 0x4a080401, 0x7e080d04, 0xd54b0004,
    0x03cde104, 0x7e060d03, 0xd54b0005, 0x03c9eb03, 0x7e040d02, 0x80028101, 0x7e0c0c02, 0x100c0cff, 0x3e800000,
    0x7e0e0280, 0x7e1002f2, 0xf80008cf, 0x08070504, 0xf800020f, 0x08030602, 0xbefe0408, 0xbf810000};
int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                        \
    do {                                                                                        \
        ++g_checks;                                                                             \
        if (!(cond)) {                                                                          \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "FAIL: test_d3d12_console_mesh_depth_only:%d: ", __LINE__);      \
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
using CreateDsvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using CopyTextureFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using ViewportsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_VIEWPORT*);
using ScissorsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RECT*);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using SetTargetsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearDsvFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
/* GDK d3d12_xs.h: DispatchMeshX(ThreadGroupCountX, Flags, IndirectArgsPointer, PayloadPointer). */
using DispatchMeshXFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT64, UINT64, UINT64);
using DispatchMeshFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }
void put16(std::vector<uint8_t>& out, size_t at, uint16_t value) { std::memcpy(out.data() + at, &value, 2); }
void put64(std::vector<uint8_t>& out, size_t at, uint64_t value) { std::memcpy(out.data() + at, &value, 8); }

uint32_t adler32(const std::vector<uint8_t>& data) {
    uint32_t a = 1, b = 0;
    for (uint8_t byte : data) {
        a = (a + byte) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

/* A console-style container of one stage's code, as in test_d3d12_console_pipeline_first_draw: a
 * DXBC file whose ACCC chunk holds a BetterXen FSPX v1 table (stage configuration) and the console
 * code record (XBCH: a zlib stream of an FSSM block). `fspx_stage` uses bx_shader_stage_t (1 pixel,
 * 8 mesh). `mesh` adds a PSV0 chunk with the mesh shader's facts, at the byte offsets of the
 * public DXC DxilPipelineStateValidation.h: PSVRuntimeInfo0 MaxOutputVertices / MaxOutputPrimitives
 * (u16 at 12 and 14), PSVRuntimeInfo1 ShaderStage (byte 24, 13 = mesh) and MeshOutputTopology
 * (byte 27, 2 = triangle), PSVRuntimeInfo2 NumThreads (three u32 at 36). */
std::vector<uint8_t> console_container(const uint32_t* words, size_t count, uint32_t fspx_stage, bool mesh) {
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
    std::vector<uint8_t> accc(40 + 24, 0);
    std::memcpy(accc.data(), "FSPX", 4);
    put32(accc, 4, 1);    // version
    put32(accc, 8, 1);    // section count
    put32(accc, 16, 1);   // section id 1: stage configuration
    put32(accc, 20, 28);  // offset
    put32(accc, 24, 12);  // size
    put32(accc, 28, fspx_stage);
    put32(accc, 32, 6);   // shader model 6
    std::memcpy(accc.data() + 40, "XBCH", 4);
    put32(accc, 44, 1);
    put64(accc, 48, zlib.size());
    put64(accc, 56, fssm.size());
    accc.insert(accc.end(), zlib.begin(), zlib.end());
    while (accc.size() % 4) accc.push_back(0);

    std::vector<std::pair<const char*, std::vector<uint8_t>>> chunks;
    if (mesh) {
        std::vector<uint8_t> psv0(4 + 48, 0);
        put32(psv0, 0, 48);
        put16(psv0, 4 + 12, 128);
        put16(psv0, 4 + 14, 128);
        psv0[4 + 24] = 13;
        psv0[4 + 27] = 2;
        put32(psv0, 4 + 36, 128);
        put32(psv0, 4 + 40, 1);
        put32(psv0, 4 + 44, 1);
        chunks.emplace_back("PSV0", psv0);
    }
    chunks.emplace_back("ACCC", accc);
    std::vector<uint8_t> out(32 + 4 * chunks.size(), 0);
    std::memcpy(out.data(), "DXBC", 4);
    put32(out, 20, 1);
    put32(out, 28, static_cast<uint32_t>(chunks.size()));
    for (size_t i = 0; i < chunks.size(); ++i) {
        put32(out, 32 + 4 * i, static_cast<uint32_t>(out.size()));
        const size_t at = out.size();
        out.resize(at + 8);
        std::memcpy(out.data() + at, chunks[i].first, 4);
        put32(out, at + 4, static_cast<uint32_t>(chunks[i].second.size()));
        out.insert(out.end(), chunks[i].second.begin(), chunks[i].second.end());
    }
    put32(out, 24, static_cast<uint32_t>(out.size()));
    return out;
}

/* A pipeline-state stream: subobjects are pointer-aligned { type, payload } pairs. */
struct Stream {
    std::vector<uint8_t> bytes;
    template <typename T>
    void add(UINT type, const T& payload) {
        struct alignas(void*) Subobject {
            UINT type;
            T payload;
        };
        Subobject s{};
        s.type = type;
        s.payload = payload;
        const auto* raw = reinterpret_cast<const uint8_t*>(&s);
        bytes.insert(bytes.end(), raw, raw + sizeof(s));
    }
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

size_t count_of(const std::string& text, const char* needle) {
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1)) ++n;
    return n;
}

/* Compares a read-back D32_FLOAT image with the expected one: 0.0 in the first `groups` columns,
 * 1.0 elsewhere. Every pixel is checked. Returns how many are wrong and prints the first few. */
unsigned wrong_depths(const uint8_t* bytes, UINT groups, const char* what) {
    unsigned wrong = 0;
    for (UINT y = 0; y < kSize; ++y) {
        for (UINT x = 0; x < kSize; ++x) {
            float d = 0;
            std::memcpy(&d, bytes + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4, 4);
            const float want = x / kColumn < groups ? 0.0f : 1.0f;
            if (!(d == want)) {
                if (wrong < 4) std::fprintf(stderr, "  %s: depth (%u, %u) = %f, want %f\n", what, x, y, d, want);
                ++wrong;
            }
        }
    }
    return wrong;
}

} // namespace

int main() {
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-shader-cache-%lu-%lu", temp, static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long>(GetTickCount()));
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");
    SetEnvironmentVariableA("BX_SHADER_CACHE", cache);

    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_mesh_depth_only: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_mesh_depth_only: %s\n",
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
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                             &allocator);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

    // An empty root signature: the shaders read no resources.
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    ID3DBlob* root_blob = nullptr;
    hr = serialize(&root_desc, &root_blob, nullptr);
    void* root = nullptr;
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                              __uuidof(ID3D12RootSignature), &root);
    }
    CHECK(hr == S_OK && root, "CreateRootSignature hr=0x%08lx", static_cast<unsigned long>(hr));

    const std::vector<uint8_t> ms = console_container(kMs, sizeof(kMs) / 4, 8, true);
    // Two depth-only pipelines: one stream without a PS subobject, one whose PS subobject is empty
    // with a non-null pointer (a title may hand either).
    void* pipelines[2] = {};
    static const uint8_t kNotAShader[4] = {};
    for (int form = 0; form < 2; ++form) {
        void* pipeline = nullptr;
        {
            Stream s;
            s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, static_cast<ID3D12RootSignature*>(root));
            s.add(kXboxSubobjectMS, D3D12_SHADER_BYTECODE{ms.data(), ms.size()});
            if (form == 1) s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{kNotAShader, 0});
            D3D12_RT_FORMAT_ARRAY formats{};   // no render targets, no pixel shader
            s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
            s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT_D32_FLOAT);
            D3D12_RASTERIZER_DESC raster{};
            raster.FillMode = D3D12_FILL_MODE_SOLID;
            raster.CullMode = D3D12_CULL_MODE_NONE;
            raster.DepthClipEnable = TRUE;
            s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, raster);
            D3D12_DEPTH_STENCIL_DESC depth{};
            depth.DepthEnable = TRUE;
            depth.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            depth.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, depth);
            s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
            const D3D12_PIPELINE_STATE_STREAM_DESC desc{s.bytes.size(), s.bytes.data()};
            hr = slot<CreateStreamFn>(dev, kDevCreatePipelineState)(dev, &desc, __uuidof(ID3D12PipelineState), &pipeline);
        }
        CHECK(hr == S_OK && pipeline, "CreatePipelineState(console MS only, %s) hr=0x%08lx",
              form ? "an empty PS subobject" : "no PS subobject", static_cast<unsigned long>(hr));
        pipelines[form] = pipeline;
    }

    // Two depth targets: DispatchMeshX of four groups, DispatchMesh of two.
    D3D12_HEAP_PROPERTIES default_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = kSize;
    target_desc.Height = kSize;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_D32_FLOAT;
    target_desc.SampleDesc.Count = 1;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = static_cast<UINT64>(kRowPitch) * kSize;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    constexpr int kTargets = 2;
    void* targets[kTargets] = {};
    void* readbacks[kTargets] = {};
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    for (int i = 0; i < kTargets; ++i) {
        D3D12_CLEAR_VALUE one{};
        one.Format = DXGI_FORMAT_D32_FLOAT;
        one.DepthStencil.Depth = 1.0f;
        hr = committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &one,
                       __uuidof(ID3D12Resource), &targets[i]);
        CHECK(hr == S_OK && targets[i], "depth target %d hr=0x%08lx", i, static_cast<unsigned long>(hr));
        hr = committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                       __uuidof(ID3D12Resource), &readbacks[i]);
        CHECK(hr == S_OK && readbacks[i], "readback buffer %d hr=0x%08lx", i, static_cast<unsigned long>(hr));
    }
    // One DSV heap per target: a console descriptor handle is an address.
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    heap_desc.NumDescriptors = 1;
    void* dsv_heaps[kTargets] = {};
    D3D12_CPU_DESCRIPTOR_HANDLE dsvs[kTargets] = {};
    for (int i = 0; i < kTargets; ++i) {
        hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &heap_desc, __uuidof(ID3D12DescriptorHeap), &dsv_heaps[i]);
        CHECK(hr == S_OK && dsv_heaps[i], "DSV heap %d hr=0x%08lx", i, static_cast<unsigned long>(hr));
    }
    if (!queue || !allocator || !list || !fence || !root || !pipelines[0] || !pipelines[1] || !dsv_heaps[0] || !dsv_heaps[1] || !targets[0] ||
        !targets[1] || !readbacks[0] || !readbacks[1]) {
        std::fprintf(stderr, "FAIL: test_d3d12_console_mesh_depth_only: setup\n");
        return 1;
    }
    for (int i = 0; i < kTargets; ++i) {
        dsvs[i] = slot<HeapStartFn>(dsv_heaps[i], kHeapGetCpuStart)(dsv_heaps[i]);
        slot<CreateDsvFn>(dev, kDevCreateDepthStencilView)(dev, targets[i], nullptr, dsvs[i]);
    }

    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
    slot<SetObjectFn>(list, kListSetGraphicsRootSignature)(list, root);
    slot<ViewportsFn>(list, kListRSSetViewports)(list, 1, &viewport);
    slot<ScissorsFn>(list, kListRSSetScissorRects)(list, 1, &scissor);
    for (int i = 0; i < kTargets; ++i) {
        slot<SetObjectFn>(list, kListSetPipelineState)(list, pipelines[i]);
        slot<SetTargetsFn>(list, kListOMSetRenderTargets)(list, 0, nullptr, FALSE, &dsvs[i]);
        slot<ClearDsvFn>(list, kListClearDepthStencilView)(list, dsvs[i], D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
        if (i == 0) slot<DispatchMeshXFn>(list, kListDispatchMeshX)(list, 4, 0, 0, 0);
        if (i == 1) slot<DispatchMeshFn>(list, kListDispatchMesh)(list, 2, 1, 1);
    }
    for (int i = 0; i < kTargets; ++i) {
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = static_cast<ID3D12Resource*>(targets[i]);
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &to_copy);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = static_cast<ID3D12Resource*>(readbacks[i]);
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_D32_FLOAT, kSize, kSize, 1, kRowPitch};
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = static_cast<ID3D12Resource*>(targets[i]);
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
    }
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 20000) == WAIT_OBJECT_0, "GPU work completes");
    CloseHandle(done);

    const UINT drawn_groups[kTargets] = {4, 2};
    const char* what[kTargets] = {"DispatchMeshX(4), no PS subobject", "DispatchMesh(2, 1, 1), an empty PS subobject"};
    for (int i = 0; i < kTargets; ++i) {
        void* result = nullptr;
        hr = slot<MapFn>(readbacks[i], kResMap)(readbacks[i], 0, nullptr, &result);
        CHECK(hr == S_OK && result, "readback %d Map hr=0x%08lx", i, static_cast<unsigned long>(hr));
        if (!result) continue;
        const unsigned wrong = wrong_depths(static_cast<const uint8_t*>(result), drawn_groups[i], what[i]);
        CHECK(wrong == 0, "%s: %u of %u depths differ from the expected image (%u columns drawn)", what[i], wrong, kSize * kSize,
              drawn_groups[i]);
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "a mesh shader without a pixel shader") == 0, "the MS-only pipeline is not refused");
        CHECK(count_of(mine, "kept for translation at first draw") >= 1, "the MS-only pipelines are kept for translation (%zu)",
              count_of(mine, "kept for translation at first draw"));
        CHECK(count_of(mine, "pipeline ms_") >= 1, "the mesh pipelines are translated");
        CHECK(count_of(mine, "is not drawn") == 0, "no console pipeline is refused at its first draw");
        CHECK(count_of(mine, "the host refused the translated pipeline") == 0, "the host accepts the translated MS-only pipeline");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {dsv_heaps[1], dsv_heaps[0], readbacks[1], readbacks[0], targets[1], targets[0], pipelines[1], pipelines[0], root, fence,
                         list, allocator, queue, dev}) {
        slot<ReleaseFn>(object, kRelease)(object);
    }
    std::printf("%s: test_d3d12_console_mesh_depth_only (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
