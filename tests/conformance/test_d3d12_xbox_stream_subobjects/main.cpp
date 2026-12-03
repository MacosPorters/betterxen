/* test_d3d12_xbox_stream_subobjects: a title's pipeline state stream uses the GDK's subobject
 * numbering, not the PC SDK's.
 *
 * The GDK's d3d12_xs.h numbers subobjects 0..22 as the PC SDK does, then AS = 23, MS = 24 and
 * five Xbox-only subobjects at 25..29 (PIXEL_SHADER_OPTIONS, DEPTH_STENCIL_OPTIONS,
 * GRAPHICS_SHADER_LIMITS, TESSELLATION_PARAMETERS, COMPUTE_SHADER_LIMITS). The PC SDK has AS = 24
 * and MS = 25. Through D3D12XboxCreateDevice + ID3D12Device2::CreatePipelineState it checks:
 *  1. a compute stream carrying COMPUTE_SHADER_LIMITS (29) is accepted and its kernel runs;
 *  2. a compute stream carrying all five Xbox-only subobjects, followed by NODE_MASK, is accepted
 *     (their record sizes come from the GDK layouts, so the walk stays in step);
 *  3. a duplicated Xbox-only subobject is rejected with E_INVALIDARG;
 *  4. a shader under tag 24 is gated as stage MS and one under tag 23 as stage AS.
 * Record sizes are taken from this test's own copies of the GDK payload layouts with the
 * CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT record shape (alignas(void*) on the record), not from
 * the shim. Needs bx_shader_bridge.dll beside the shims and BX_LOG_FILE (bx-cli run --log).
 */
#ifndef WIDL_EXPLICIT_AGGREGATE_RETURNS
#define WIDL_EXPLICIT_AGGREGATE_RETURNS
#endif
#include <windows.h>
#include <unknwn.h>
#include <d3d12.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "fill_cs66.h" // g_fill_cs66, tests/conformance/shaders

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid, void** ppv);
extern "C" __declspec(dllimport) HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob, ID3DBlob** error);

/* A zeroed D3D12XBOX_CREATE_DEVICE_PARAMETERS block asks for defaults. */
alignas(8) static const unsigned char kCreateParams[80] = {};

namespace {

/* GDK d3d12_xs.h, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE. */
constexpr uint32_t kXboxAS = 23;
constexpr uint32_t kXboxMS = 24;
constexpr uint32_t kXboxPixelShaderOptions = 25;
constexpr uint32_t kXboxDepthStencilOptions = 26;
constexpr uint32_t kXboxGraphicsShaderLimits = 27;
constexpr uint32_t kXboxTessellationParameters = 28;
constexpr uint32_t kXboxComputeShaderLimits = 29;

/* GDK payload layouts (d3d12_xs.h), all 4-byte fields. */
struct PixelShaderOptions { UINT per_sample, zorder, texkill, hier_fail, noop, depth_before, conservative_z, ooo; };
struct DepthStencilOptions {
    BOOL back_face_disable, depth_bounds_disable, color_writes_on_fail, color_writes_on_pass_disable;
    UINT8 read_mask_back, write_mask_back, ref_front, ref_back, op_ref_front, op_ref_back;
};
struct GraphicsShaderLimits { UINT late_alloc, vs_disable, reserved0, gs_disable, ps_disable, waves[10]; };
struct TessellationParameters { UINT patches; FLOAT factor_threshold; UINT ds_wave_threshold; };
struct ComputeShaderLimits { UINT disable_flags, max_waves_per_se, max_tg_per_cu, max_waves_cu_lock, tg_walked, simd_walk; };

int g_checks = 0;
int g_failures = 0;

__attribute__((format(gnu_printf, 2, 3)))
bool check(bool ok, const char* fmt, ...) {
    ++g_checks;
    if (!ok) {
        ++g_failures;
        char msg[320];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        std::fprintf(stderr, "FAIL: %s\n", msg);
        std::fflush(stderr);
    }
    return ok;
}

unsigned long ul(HRESULT hr) { return static_cast<unsigned long>(hr); }

int finish() {
    if (g_failures) {
        std::fprintf(stderr, "FAIL: test_d3d12_xbox_stream_subobjects (%d of %d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_xbox_stream_subobjects (%d checks)\n", g_checks);
    return 0;
}

/* The kernel in fill_cs66.hlsl: Out[i] = hash(i) for 4 groups of 64 threads. */
constexpr uint32_t kWords = 256;
uint32_t expected_word(uint32_t i) {
    uint32_t v = i * 0x9E3779B1u;
    v ^= v >> 15;
    return v + 0x01234567u;
}

template<class Payload>
struct alignas(void*) Record {
    uint32_t type;
    Payload payload;
};

struct StreamBuilder {
    std::vector<uint8_t> bytes;
    template<class Payload>
    void add(uint32_t type, const Payload& payload) {
        using R = Record<Payload>;
        const size_t at = bytes.size();
        bytes.resize(at + sizeof(R), 0);
        std::memcpy(bytes.data() + at + offsetof(R, type), &type, sizeof(type));
        std::memcpy(bytes.data() + at + offsetof(R, payload), &payload, sizeof(payload));
    }
    D3D12_PIPELINE_STATE_STREAM_DESC desc() const {
        D3D12_PIPELINE_STATE_STREAM_DESC d = {};
        d.SizeInBytes = bytes.size();
        d.pPipelineStateSubobjectStream = const_cast<uint8_t*>(bytes.data());
        return d;
    }
};

/* Record sizes of the Xbox-only subobjects, as CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT lays them out. */
static_assert(sizeof(Record<PixelShaderOptions>) == 40, "PIXEL_SHADER_OPTIONS record");
static_assert(sizeof(Record<DepthStencilOptions>) == 32, "DEPTH_STENCIL_OPTIONS record");
static_assert(sizeof(Record<GraphicsShaderLimits>) == 64, "GRAPHICS_SHADER_LIMITS record");
static_assert(sizeof(Record<TessellationParameters>) == 16, "TESSELLATION_PARAMETERS record");
static_assert(sizeof(Record<ComputeShaderLimits>) == 32, "COMPUTE_SHADER_LIMITS record");

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }

/* A DXBC container holding one ACCC chunk (FSPX v1, stage configuration only) and no DXIL: the
 * gate refuses it before the host sees it, so the stage name it logs is the shim's reading. */
std::vector<uint8_t> accc_only_container() {
    std::vector<uint8_t> fspx(40, 0);
    std::memcpy(fspx.data(), "FSPX", 4);
    put32(fspx, 4, 1);
    put32(fspx, 8, 1);
    put32(fspx, 16, 1);
    put32(fspx, 20, 28);
    put32(fspx, 24, 12);
    put32(fspx, 28, 6);
    put32(fspx, 32, 6);
    const uint32_t total = 32 + 4 + 8 + static_cast<uint32_t>(fspx.size());
    std::vector<uint8_t> out(total, 0);
    std::memcpy(out.data(), "DXBC", 4);
    put32(out, 20, 1);
    put32(out, 24, total);
    put32(out, 28, 1);
    put32(out, 32, 36);
    std::memcpy(out.data() + 36, "ACCC", 4);
    put32(out, 40, static_cast<uint32_t>(fspx.size()));
    std::memcpy(out.data() + 44, fspx.data(), fspx.size());
    return out;
}

std::string read_log() {
    char path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return {};
    std::string text;
    if (FILE* file = std::fopen(path, "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) text.append(buffer, got);
        std::fclose(file);
    }
    return text;
}

bool log_has(const std::string& log, std::initializer_list<const char*> needles) {
    size_t start = 0;
    while (start < log.size()) {
        size_t end = log.find('\n', start);
        if (end == std::string::npos) end = log.size();
        const std::string line = log.substr(start, end - start);
        bool all = true;
        for (const char* needle : needles) all = all && line.find(needle) != std::string::npos;
        if (all) return true;
        start = end + 1;
    }
    return false;
}

ID3D12RootSignature* make_root(ID3D12Device* device) {
    D3D12_ROOT_PARAMETER uav = {};
    uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0.NumParameters = 1;
    desc.Desc_1_0.pParameters = &uav;
    ID3DBlob* blob = nullptr;
    ID3DBlob* error = nullptr;
    HRESULT hr = D3D12SerializeVersionedRootSignature(&desc, &blob, &error);
    if (error) error->Release();
    if (!check(SUCCEEDED(hr) && blob, "D3D12SerializeVersionedRootSignature hr=0x%08lx", ul(hr))) return nullptr;
    ID3D12RootSignature* root = nullptr;
    hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                     reinterpret_cast<void**>(&root));
    blob->Release();
    check(SUCCEEDED(hr) && root, "CreateRootSignature hr=0x%08lx", ul(hr));
    return root;
}

ID3D12Resource* make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags,
                            D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props = {};
    props.Type = heap;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kWords * 4;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    ID3D12Resource* buffer = nullptr;
    const HRESULT hr = device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                                       __uuidof(ID3D12Resource), reinterpret_cast<void**>(&buffer));
    check(SUCCEEDED(hr) && buffer, "CreateCommittedResource heap=%d hr=0x%08lx", static_cast<int>(heap), ul(hr));
    return buffer;
}

HRESULT create_stream(ID3D12Device* device, const StreamBuilder& stream, ID3D12PipelineState** pso) {
    *pso = nullptr;
    const D3D12_PIPELINE_STATE_STREAM_DESC desc = stream.desc();
    return static_cast<ID3D12Device2*>(device)->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState),
                                                                    reinterpret_cast<void**>(pso));
}

/* Runs fill_cs66 and checks every output word. */
void run_kernel(ID3D12Device* device, ID3D12RootSignature* root, ID3D12PipelineState* pso) {
    D3D12_COMMAND_QUEUE_DESC queue_desc = {};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* allocator = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HRESULT hr = device->CreateCommandQueue(&queue_desc, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&queue));
    if (!check(SUCCEEDED(hr), "CreateCommandQueue hr=0x%08lx", ul(hr))) return;
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                        reinterpret_cast<void**>(&allocator));
    if (check(SUCCEEDED(hr), "CreateCommandAllocator hr=0x%08lx", ul(hr))) {
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, pso,
                                       __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&list));
        check(SUCCEEDED(hr), "CreateCommandList hr=0x%08lx", ul(hr));
    }
    hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    check(SUCCEEDED(hr), "CreateFence hr=0x%08lx", ul(hr));
    ID3D12Resource* out = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource* readback =
        make_buffer(device, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    if (list && fence && out && readback) {
        list->SetComputeRootSignature(root);
        list->SetComputeRootUnorderedAccessView(0, out->GetGPUVirtualAddress());
        list->Dispatch(kWords / 64, 1, 1);
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = out;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &barrier);
        list->CopyResource(readback, out);
        hr = list->Close();
        check(SUCCEEDED(hr), "Close hr=0x%08lx", ul(hr));
        ID3D12CommandList* lists[] = {list};
        queue->ExecuteCommandLists(1, lists);
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        check(SUCCEEDED(queue->Signal(fence, 1)), "Signal");
        if (fence->GetCompletedValue() < 1) {
            check(SUCCEEDED(fence->SetEventOnCompletion(1, done)), "SetEventOnCompletion");
            check(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0, "fence did not complete within 10 s");
        }
        CloseHandle(done);
        void* mapped = nullptr;
        D3D12_RANGE range = {0, kWords * 4};
        hr = readback->Map(0, &range, &mapped);
        if (check(SUCCEEDED(hr) && mapped, "Map hr=0x%08lx", ul(hr))) {
            const auto* words = static_cast<const uint32_t*>(mapped);
            uint32_t mismatched = 0;
            for (uint32_t i = 0; i < kWords; ++i) mismatched += words[i] != expected_word(i);
            check(mismatched == 0, "kernel readback: %u of %u words wrong", mismatched, kWords);
            D3D12_RANGE none = {0, 0};
            readback->Unmap(0, &none);
        }
    }
    if (readback) readback->Release();
    if (out) out->Release();
    if (fence) fence->Release();
    if (list) list->Release();
    if (allocator) allocator->Release();
    if (queue) queue->Release();
}

StreamBuilder compute_stream(ID3D12RootSignature* root) {
    StreamBuilder stream;
    stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
    stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, D3D12_SHADER_BYTECODE{g_fill_cs66, sizeof(g_fill_cs66)});
    return stream;
}

} // namespace

int main() {
    check(expected_word(0) == 0x01234567u && expected_word(255) == 0x9a664b32u, "expected_word reference values");
    if (!check(GetEnvironmentVariableA("BX_LOG_FILE", nullptr, 0) > 0, "BX_LOG_FILE is not set; run through bx-cli run --log")) {
        return finish();
    }
    ID3D12Device* device = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, kCreateParams, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    if (!check(SUCCEEDED(hr) && device, "D3D12XboxCreateDevice hr=0x%08lx", ul(hr))) return finish();
    ID3D12RootSignature* root = make_root(device);
    if (!root) return finish();
    ID3D12PipelineState* pso = nullptr;

    // 1. COMPUTE_SHADER_LIMITS (29) is a valid Xbox subobject: the stream is accepted and runs.
    {
        StreamBuilder stream = compute_stream(root);
        stream.add(kXboxComputeShaderLimits, ComputeShaderLimits{0, 0, 0, 0, 0, 0});
        hr = create_stream(device, stream, &pso);
        check(SUCCEEDED(hr) && pso, "compute stream with COMPUTE_SHADER_LIMITS (29): hr=0x%08lx", ul(hr));
        if (pso) {
            run_kernel(device, root, pso);
            pso->Release();
        }
    }

    // 2. All five Xbox-only subobjects, then NODE_MASK: each record is stepped over at its GDK size.
    {
        StreamBuilder stream;
        stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
        stream.add(kXboxPixelShaderOptions, PixelShaderOptions{});
        stream.add(kXboxDepthStencilOptions, DepthStencilOptions{});
        stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, D3D12_SHADER_BYTECODE{g_fill_cs66, sizeof(g_fill_cs66)});
        stream.add(kXboxGraphicsShaderLimits, GraphicsShaderLimits{});
        stream.add(kXboxTessellationParameters, TessellationParameters{});
        stream.add(kXboxComputeShaderLimits, ComputeShaderLimits{});
        stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, UINT{0});
        hr = create_stream(device, stream, &pso);
        check(SUCCEEDED(hr) && pso, "compute stream with Xbox subobjects 25..29 and NODE_MASK: hr=0x%08lx", ul(hr));
        if (pso) {
            run_kernel(device, root, pso);
            pso->Release();
        }
    }

    // 3. A duplicated Xbox-only subobject breaks ID3D12Device2's one-of-each rule.
    {
        StreamBuilder stream = compute_stream(root);
        stream.add(kXboxComputeShaderLimits, ComputeShaderLimits{});
        stream.add(kXboxComputeShaderLimits, ComputeShaderLimits{});
        hr = create_stream(device, stream, &pso);
        check(hr == E_INVALIDARG && !pso, "duplicated COMPUTE_SHADER_LIMITS: hr=0x%08lx (want E_INVALIDARG)", ul(hr));
        if (pso) pso->Release();
    }

    // 4. Tag 24 carries a mesh shader and tag 23 an amplification shader. A console-only container
    //    is refused by the gate, which logs the stage it was given.
    const std::vector<uint8_t> accc = accc_only_container();
    for (uint32_t tag : {kXboxMS, kXboxAS}) {
        StreamBuilder stream;
        stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
        stream.add(tag, D3D12_SHADER_BYTECODE{accc.data(), accc.size()});
        hr = create_stream(device, stream, &pso);
        std::printf("tag %u console-only stream: hr=0x%08lx\n", tag, ul(hr));
        if (pso) pso->Release();
    }

    const std::string log = read_log();
    check(log_has(log, {"\"event\":\"shader_gate\"", "pso=stream", "stage=MS", "decision=reject_accc_only"}),
          "the shader under tag 24 was gated as stage MS");
    check(log_has(log, {"\"event\":\"shader_gate\"", "pso=stream", "stage=AS", "decision=reject_accc_only"}),
          "the shader under tag 23 was gated as stage AS");
    check(log_has(log, {"\"event\":\"pso_stream_xbox_subobject\"", "subobject 29 "}),
          "the Xbox-only COMPUTE_SHADER_LIMITS subobject was logged as not applied");

    root->Release();
    device->Release();
    return finish();
}
