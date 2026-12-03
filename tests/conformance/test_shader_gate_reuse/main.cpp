/*
 * The shader gate decides once per shader, PSO kind and stage (#818).
 *
 * A title may create the same pipeline many times: the target build creates pipelines with the
 * same shaders tens of thousands of times in two minutes. The gate's decision depends only on
 * the shader's bytes, so d3d12_xs makes it, and logs its `shader_gate` record, the first time a
 * shader is seen for a PSO kind and stage, and reuses it afterwards.
 *
 * Through D3D12XboxCreateDevice the test creates, 300 times each:
 *  - a compute PSO from a real DXC 1.9.2609 SM 6.6 DXIL blob (fill_cs66, tests/conformance/shaders);
 *    every creation must succeed, and the last pipeline must still run and write all 256
 *    expected words (the reused, prepared DXIL is what the host got);
 *  - a compute PSO from a synthetic ACCC-only container: every creation must return E_NOTIMPL
 *    with no object, as the first one does;
 *  - a stream PSO with the same DXIL as its CS stage.
 * It then requires exactly one `shader_gate` record for each of the three, and one or more
 * `shader_gate_reused` records. Expected outputs come from the D3D12 contract and the documented
 * kernel, not from the shim. Needs bx_shader_bridge.dll next to the shims and BX_LOG_FILE.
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
#include <string>
#include <vector>

#include "fill_cs66.h"  // g_fill_cs66, tests/conformance/shaders

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid, void** ppv);

/* A zeroed D3D12XBOX_CREATE_DEVICE_PARAMETERS block asks for defaults (as in test_shader_gate). */
alignas(8) static const unsigned char kCreateParams[80] = {};

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* desc, ID3DBlob** blob, ID3DBlob** error);

namespace {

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

/* The kernel in fill_cs66.hlsl: Out[i] = hash(i) for 4 groups of 64 threads. */
constexpr uint32_t kWords = 256;
uint32_t expected_word(uint32_t i) {
    uint32_t v = i * 0x9E3779B1u;
    v ^= v >> 15;
    return v + 0x01234567u;
}

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }

/* A DXBC container (version 1) holding one ACCC chunk with a BetterXen FSPX v1 table whose only
 * section is the stage configuration: compute, shader model 6.0. No DXIL. */
std::vector<uint8_t> accc_only_container() {
    std::vector<uint8_t> fspx(40, 0);
    std::memcpy(fspx.data(), "FSPX", 4);
    put32(fspx, 4, 1);   // version
    put32(fspx, 8, 1);   // section count
    put32(fspx, 16, 1);  // section id 1: stage configuration
    put32(fspx, 20, 28); // offset
    put32(fspx, 24, 12); // size
    put32(fspx, 28, 6);  // stage: compute
    put32(fspx, 32, 6);  // shader model 6.0
    put32(fspx, 36, 0);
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

/* Every JSONL line whose text holds `needle`, so shape checks can loop over
 * the records the shim actually wrote rather than the lines typed by hand in
 * the trace-summary fixtures. */
std::vector<std::string> log_lines_with(const std::string& log, const char* needle) {
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < log.size()) {
        size_t end = log.find('\n', start);
        if (end == std::string::npos) end = log.size();
        const std::string line = log.substr(start, end - start);
        if (line.find(needle) != std::string::npos) lines.push_back(line);
        start = end + 1;
    }
    return lines;
}

ID3D12RootSignature* make_root(ID3D12Device* device, const D3D12_ROOT_PARAMETER& param) {
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc = {};
    desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    desc.Desc_1_0.NumParameters = 1;
    desc.Desc_1_0.pParameters = &param;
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

HRESULT create_compute(ID3D12Device* device, ID3D12RootSignature* root, const void* code, size_t size,
                       ID3D12PipelineState** pso) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = root;
    desc.CS.pShaderBytecode = code;
    desc.CS.BytecodeLength = size;
    *pso = nullptr;
    return device->CreateComputePipelineState(&desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(pso));
}

/* Builds a stream PSO using the REAL subobject layout: alignas(void*) on the class, so a
 * 4-byte-aligned payload sits at offset 4, not 8. Encoding the layout from the compiler,
 * rather than from the shim's own assumption, is what lets these tests catch a desync in the
 * shim's walker (#576 review). */
template<class Payload>
struct alignas(void*) TestSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    Payload payload;
};

struct StreamBuilder {
    std::vector<uint8_t> bytes;
    template<class Payload>
    void add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const Payload& payload) {
        using Record = TestSubobject<Payload>;
        const size_t at = bytes.size();
        bytes.resize(at + sizeof(Record), 0);
        std::memcpy(bytes.data() + at + offsetof(Record, type), &type, sizeof(type));
        std::memcpy(bytes.data() + at + offsetof(Record, payload), &payload, sizeof(payload));
    }
    D3D12_PIPELINE_STATE_STREAM_DESC desc() const {
        D3D12_PIPELINE_STATE_STREAM_DESC d = {};
        d.SizeInBytes = bytes.size();
        d.pPipelineStateSubobjectStream = const_cast<uint8_t*>(bytes.data());
        return d;
    }
};

StreamBuilder compute_stream(const void* code, size_t size, ID3D12RootSignature* root) {
    StreamBuilder stream;
    D3D12_SHADER_BYTECODE cs = {code, size};
    stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, cs);
    stream.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, root);
    return stream;
}

HRESULT create_stream(ID3D12Device* device, const D3D12_PIPELINE_STATE_STREAM_DESC& desc,
                      ID3D12PipelineState** pso) {
    *pso = nullptr;
    auto* device2 = static_cast<ID3D12Device2*>(device);
    return device2->CreatePipelineState(&desc, __uuidof(ID3D12PipelineState), reinterpret_cast<void**>(pso));
}

/* Runs fill_cs66 and checks every output word. */
void run_dxil(ID3D12Device* device, ID3D12RootSignature* root, ID3D12PipelineState* pso) {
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
        check(fence->GetCompletedValue() != UINT64_MAX, "device removed (fence value UINT64_MAX)");

        void* mapped = nullptr;
        D3D12_RANGE range = {0, kWords * 4};
        hr = readback->Map(0, &range, &mapped);
        if (check(SUCCEEDED(hr) && mapped, "Map hr=0x%08lx", ul(hr))) {
            const auto* words = static_cast<const uint32_t*>(mapped);
            uint32_t mismatched = 0, first = kWords;
            for (uint32_t i = 0; i < kWords; ++i) {
                if (words[i] != expected_word(i)) {
                    if (!mismatched) first = i;
                    ++mismatched;
                }
            }
            check(mismatched == 0, "DXIL readback: %u of %u words wrong (first %u: got 0x%08x want 0x%08x)",
                  mismatched, kWords, first, first < kWords ? words[first] : 0u,
                  first < kWords ? expected_word(first) : 0u);
            D3D12_RANGE none = {0, 0};
            readback->Unmap(0, &none);
            if (!mismatched) std::printf("dxil: %u/%u words verified\n", kWords, kWords);
        }
    }
    if (readback) readback->Release();
    if (out) out->Release();
    if (fence) fence->Release();
    if (list) list->Release();
    if (allocator) allocator->Release();
    if (queue) queue->Release();
}

int finish() {
    if (g_failures) {
        std::fprintf(stderr, "FAIL: test_shader_gate_reuse (%d of %d checks failed)\n", g_failures, g_checks);
        return 1;
    }
    std::printf("PASS: test_shader_gate_reuse (%d checks)\n", g_checks);
    return 0;
}

/* Lines that hold every needle. */
size_t count_lines(const std::string& log, std::initializer_list<const char*> needles) {
    size_t count = 0;
    for (const std::string& line : log_lines_with(log, needles.begin()[0])) {
        bool all = true;
        for (const char* needle : needles) all = all && line.find(needle) != std::string::npos;
        count += all;
    }
    return count;
}

constexpr int kRepeats = 300;

} // namespace

int main() {
    if (!check(GetEnvironmentVariableA("BX_LOG_FILE", nullptr, 0) > 0,
               "BX_LOG_FILE is not set; run through bx-cli run --log")) {
        return finish();
    }
    ID3D12Device* device = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, kCreateParams, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    if (!check(SUCCEEDED(hr) && device, "D3D12XboxCreateDevice hr=0x%08lx", ul(hr))) return finish();
    D3D12_ROOT_PARAMETER uav = {};
    uav.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uav.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    ID3D12RootSignature* root = make_root(device, uav);
    if (!root) return finish();

    const std::string before = read_log();
    const char* kDxilCompute[] = {"\"event\":\"shader_gate\"", "pso=compute", "stage=CS", "decision=pass_dxil", "sm=6.6"};
    const char* kAcccCompute[] = {"\"event\":\"shader_gate\"", "pso=compute", "stage=CS", "decision=reject_accc_only"};
    const char* kDxilStream[] = {"\"event\":\"shader_gate\"", "pso=stream", "stage=CS", "decision=pass_dxil"};

    // 1. The same DXIL compute pipeline, created again and again.
    ID3D12PipelineState* last = nullptr;
    int dxil_ok = 0;
    for (int i = 0; i < kRepeats; ++i) {
        ID3D12PipelineState* pso = nullptr;
        hr = create_compute(device, root, g_fill_cs66, sizeof(g_fill_cs66), &pso);
        if (SUCCEEDED(hr) && pso) ++dxil_ok;
        if (last) last->Release();
        last = pso;
    }
    check(dxil_ok == kRepeats, "DXIL compute PSO: %d of %d creations succeeded", dxil_ok, kRepeats);
    if (last) {
        run_dxil(device, root, last);   // the reused prepared DXIL must still run correctly
        last->Release();
    }

    // 2. The same ACCC-only container, refused every time.
    const std::vector<uint8_t> accc = accc_only_container();
    int refused = 0;
    for (int i = 0; i < kRepeats; ++i) {
        ID3D12PipelineState* pso = nullptr;
        hr = create_compute(device, root, accc.data(), accc.size(), &pso);
        if (hr == E_NOTIMPL && !pso) ++refused;
        if (pso) pso->Release();
    }
    check(refused == kRepeats, "ACCC-only compute PSO: %d of %d creations returned E_NOTIMPL with no object", refused,
          kRepeats);

    // 3. The same DXIL as the CS stage of a stream PSO: another PSO kind, so its own first record.
    const StreamBuilder stream = compute_stream(g_fill_cs66, sizeof(g_fill_cs66), root);
    int stream_ok = 0;
    for (int i = 0; i < kRepeats; ++i) {
        ID3D12PipelineState* pso = nullptr;
        hr = create_stream(device, stream.desc(), &pso);
        if (SUCCEEDED(hr) && pso) ++stream_ok;
        if (pso) pso->Release();
    }
    check(stream_ok == kRepeats, "DXIL stream PSO: %d of %d creations succeeded", stream_ok, kRepeats);

    const std::string all = read_log();
    const std::string log = all.size() >= before.size() ? all.substr(before.size()) : all;
    const size_t dxil_records = count_lines(log, {kDxilCompute[0], kDxilCompute[1], kDxilCompute[2], kDxilCompute[3], kDxilCompute[4]});
    const size_t accc_records = count_lines(log, {kAcccCompute[0], kAcccCompute[1], kAcccCompute[2], kAcccCompute[3]});
    const size_t stream_records = count_lines(log, {kDxilStream[0], kDxilStream[1], kDxilStream[2], kDxilStream[3]});
    std::printf("shader_gate records over %d creations each: dxil compute=%zu accc compute=%zu dxil stream=%zu\n",
                kRepeats, dxil_records, accc_records, stream_records);
    check(dxil_records == 1, "DXIL compute: %zu shader_gate records, want 1", dxil_records);
    check(accc_records == 1, "ACCC-only compute: %zu shader_gate records, want 1", accc_records);
    check(stream_records == 1, "DXIL stream CS: %zu shader_gate records, want 1", stream_records);
    check(count_lines(log, {"\"event\":\"shader_gate_reused\""}) >= 1, "no shader_gate_reused record");

    root->Release();
    device->Release();
    return finish();
}
