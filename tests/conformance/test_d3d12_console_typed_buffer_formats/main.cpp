/*
 * Conformance test: typed buffer loads (buffer_load_format_*) of a translated console compute
 * shader return the element as its view's format defines it (#822).
 *
 * The shader is an original GFX10.3 program assembled with public llvm-mc (gfx1030), [numthreads(2,1,1)]:
 *   s_mov_b32 s8, s4; s_mov_b32 s9, 0; s_load_dwordx4 s[12:15], s[8:9], 0x0   (table entry 0)
 *   buffer_load_format_xyzw v[2:5], v0, s[12:15], 0 idxen                     (element v0)
 *   v_lshlrev_b32 v6, 4, v0; root UAV (s[5:6]) descriptor in s[0:3]
 *   buffer_store_dwordx4 v[2:5], v6, s[0:3], 0 offen                          (16 bytes per lane)
 * Root signature: parameter 0 a descriptor table (SRV t0), parameter 1 a root UAV (u0).
 *
 * Each case is a typed buffer view of two elements in title memory, made with
 * CreatePlacedRawShaderResourceViewX and copied into a shader-visible table with a plain memcpy,
 * as the target build does. One dispatch per case writes its two elements to the output buffer.
 * Expected values come from the format definitions (public D3D12 / DXGI documentation), computed
 * here from the bytes written, not from the translator:
 *   R32_FLOAT           x = the float; y, z = 0; w = 1.0 (components a format lacks read 0, 0, 1)
 *   R16G16B16A16_FLOAT  IEEE 754 binary16, widened exactly
 *   R8G8B8A8_UNORM      c / 255 per byte, red in the lowest byte
 *   R10G10B10A2_UNORM   r, g, b in bits 9:0, 19:10, 29:20 as c / 1023; a in bits 31:30 as c / 3
 * UNORM results may differ from the correctly rounded quotient by one unit in the last place (the
 * host's float division); everything else is compared bit for bit. A fifth case,
 * R8G8B8A8_SNORM, is a format the translation does not unpack: d3d12_xs logs it
 * (`console_buffer_format`) and the shader reads the raw dword.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 16 CreateRootSignature, 27 CreateCommittedResource, 36 CreateFence,
 * 48 CreateCommandQueueX, 62 CreateComputePipelineStateX, 70 CreatePlacedRawShaderResourceViewX,
 * 73 CreateCommandListX; resource 8 Map, 11 GetGPUVirtualAddress; descriptor heap
 * 9 GetCPUDescriptorHandleForHeapStart, 10 GetGPUDescriptorHandleForHeapStart; command list
 * 9 Close, 14 Dispatch, 15 CopyBufferRegion, 25 SetPipelineState, 26 ResourceBarrier,
 * 32 SetDescriptorHeaps, 33 SetComputeRootSignature, 35 SetComputeRootDescriptorTable,
 * 45 SetComputeRootUnorderedAccessView; queue 10 ExecuteCommandLists, 16 Signal; fence
 * 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cmath>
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
constexpr int kDevCreateCommittedResource = 27, kDevCreateFence = 36, kDevCreateCommandQueueX = 48;
constexpr int kDevCreateComputePipelineStateX = 62, kDevCreatePlacedRawSrvX = 70, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9, kHeapGetGpuStart = 10;
constexpr int kListClose = 9, kListDispatch = 14, kListCopyBufferRegion = 15, kListSetPipelineState = 25;
constexpr int kListResourceBarrier = 26, kListSetDescriptorHeaps = 32, kListSetComputeRootSignature = 33;
constexpr int kListSetComputeRootDescriptorTable = 35, kListSetComputeRootUnorderedAccessView = 45;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

const uint32_t kTypedLoadCs[] = {0xbe880304u, 0xbe890380u, 0xf4080304u, 0xfa000000u, 0xbf8cc07fu, 0xe00c2000u,
                                 0x80030200u, 0xbf8c3f70u, 0x340c0084u, 0xbe800305u, 0xbe810306u, 0xbe8203c1u,
                                 0xbe8303ffu, 0x31014facu, 0xe0781000u, 0x80000206u, 0xbf810000u};

constexpr UINT kDescriptorBytes = 32;   // console CBV/SRV/UAV descriptor
constexpr UINT kCaseBytes = 256;        // title memory per case
constexpr UINT kOutBytes = 256;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                          \
    do {                                                                                          \
        ++g_checks;                                                                               \
        if (!(cond)) {                                                                            \
            ++g_failed;                                                                           \
            std::fprintf(stderr, "FAIL: test_d3d12_console_typed_buffer_formats:%d: ", __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);                                                    \
            std::fprintf(stderr, "\n");                                                           \
        }                                                                                         \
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
using GpuStartFn = D3D12_GPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateComputeXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, UINT, const void*,
                                                     REFIID, void**);
using CreateRawSrvXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using SetRootVaFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
using DispatchFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using CopyBufferFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);
using SerializeRootFn = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);

void put32(std::vector<uint8_t>& out, size_t at, uint32_t value) { std::memcpy(out.data() + at, &value, 4); }

/* A DXBC container with a PSV0 chunk ([numthreads]) and an ACCC chunk carrying a 16-byte FSPX v1
 * section table (section 1 stage=6 compute, section 6 RDNA 2 code), as test_d3d12_console_compute. */
std::vector<uint8_t> compute_container(const uint32_t* words, size_t count, uint32_t tx, uint32_t ty, uint32_t tz) {
    std::vector<uint8_t> psv0(52, 0);
    put32(psv0, 0, 48);
    put32(psv0, 4 + 36, tx);
    put32(psv0, 4 + 40, ty);
    put32(psv0, 4 + 44, tz);
    const uint32_t code_bytes = static_cast<uint32_t>(count * 4);
    const uint32_t sec1_off = 16 + 2 * 16;
    const uint32_t sec6_off = sec1_off + 12;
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

uint32_t bits(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    return u;
}

/* IEEE 754 binary16: sign bit 15, exponent bits 14:10 (bias 15), fraction bits 9:0. */
float half_value(uint16_t h) {
    const int sign = (h >> 15) ? -1 : 1;
    const int exponent = (h >> 10) & 0x1f;
    const int fraction = h & 0x3ff;
    if (exponent == 0x1f) return fraction ? NAN : sign * INFINITY;
    if (exponent == 0) return sign * std::ldexp(static_cast<float>(fraction), -24);
    return sign * std::ldexp(static_cast<float>(1024 + fraction), exponent - 25);
}

/* UNORM c of `n` bits: c / (2^n - 1). */
float unorm(uint32_t c, int n) { return static_cast<float>(c) / static_cast<float>((1u << n) - 1u); }

struct Case {
    const char* name;
    DXGI_FORMAT format;
    UINT element;            // bytes per element
    uint8_t data[32];        // elements 0 and 1
    uint32_t want[2][4];     // per element: x, y, z, w as bits
    bool unorm;              // one unit in the last place allowed
};

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-typed-format-cache-%lu-%lu", temp, static_cast<unsigned long>(GetCurrentProcessId()),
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
        std::printf("SKIP: test_d3d12_console_typed_buffer_formats: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_typed_buffer_formats: %s\n",
                    dxc ? "no root-signature serializer in this bottle"
                        : "no dxcompiler.dll beside the shims (run with bx-cli run --gdk-libraries)");
        return 77;
    }

    // The cases: element bytes and, from the format definitions, the values the load returns.
    std::vector<Case> cases;
    {
        Case c{"R32_FLOAT", DXGI_FORMAT_R32_FLOAT, 4, {}, {}, false};
        const float v[2] = {1.5f, -0.25f};
        std::memcpy(c.data, v, sizeof(v));
        for (int e = 0; e < 2; ++e) {
            c.want[e][0] = bits(v[e]);
            c.want[e][1] = 0;
            c.want[e][2] = 0;
            c.want[e][3] = bits(1.0f);
        }
        cases.push_back(c);
    }
    {
        Case c{"R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT, 8, {}, {}, false};
        // 1, -2, 0.5, 65504 (largest finite); 0.33325..., -0, 2^-14 (smallest normal), -infinity.
        const uint16_t h[8] = {0x3c00, 0xc000, 0x3800, 0x7bff, 0x3555, 0x8000, 0x0400, 0xfc00};
        std::memcpy(c.data, h, sizeof(h));
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 4; ++k) c.want[e][k] = bits(half_value(h[4 * e + k]));
        }
        cases.push_back(c);
    }
    {
        Case c{"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM, 4, {0, 51, 128, 255, 1, 254, 127, 64}, {}, true};
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 4; ++k) c.want[e][k] = bits(unorm(c.data[4 * e + k], 8));
        }
        cases.push_back(c);
    }
    {
        Case c{"R10G10B10A2_UNORM", DXGI_FORMAT_R10G10B10A2_UNORM, 4, {}, {}, true};
        const uint32_t rgba[2][4] = {{0, 1023, 512, 3}, {1, 341, 1022, 1}};
        for (int e = 0; e < 2; ++e) {
            const uint32_t packed = rgba[e][0] | (rgba[e][1] << 10) | (rgba[e][2] << 20) | (rgba[e][3] << 30);
            std::memcpy(c.data + 4 * e, &packed, 4);
            for (int k = 0; k < 3; ++k) c.want[e][k] = bits(unorm(rgba[e][k], 10));
            c.want[e][3] = bits(unorm(rgba[e][3], 2));
        }
        cases.push_back(c);
    }
    constexpr size_t kTranslated = 4;
    {
        // Not unpacked: logged, and x is the element's raw dword.
        Case c{"R8G8B8A8_SNORM", DXGI_FORMAT_R8G8B8A8_SNORM, 4, {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x08}, {}, false};
        c.want[0][0] = 0x44332211u;
        cases.push_back(c);
    }
    const UINT n = static_cast<UINT>(cases.size());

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

    // Parameter 0: a table of one SRV (t0); parameter 1: a root UAV (u0).
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = {1, &range};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[1].Descriptor = {0, 0};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0.NumParameters = 2;
    root_desc.Desc_1_0.pParameters = params;
    ID3DBlob* root_blob = nullptr;
    hr = serialize(&root_desc, &root_blob, nullptr);
    void* root = nullptr;
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                              __uuidof(ID3D12RootSignature), &root);
        root_blob->Release();
    }
    CHECK(hr == S_OK && root, "CreateRootSignature(SRV table + root UAV) hr=0x%08lx", static_cast<unsigned long>(hr));

    const std::vector<uint8_t> cs = compute_container(kTypedLoadCs, sizeof(kTypedLoadCs) / 4, 2, 1, 1);
    void* pso = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        desc.CS = {cs.data(), cs.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &desc, 0, nullptr, __uuidof(ID3D12PipelineState),
                                                                          &pso);
    }
    CHECK(hr == S_OK && pso, "CreateComputePipelineStateX(typed load) hr=0x%08lx", static_cast<unsigned long>(hr));

    D3D12_HEAP_PROPERTIES default_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = kOutBytes;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    void* out = nullptr;
    void* readback = nullptr;
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    hr = committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                   __uuidof(ID3D12Resource), &out);
    CHECK(hr == S_OK && out, "output buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    hr = committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                   __uuidof(ID3D12Resource), &readback);
    CHECK(hr == S_OK && readback, "readback buffer hr=0x%08lx", static_cast<unsigned long>(hr));

    D3D12_DESCRIPTOR_HEAP_DESC cpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC gpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    void* cpu_heap = nullptr;
    void* gpu_heap = nullptr;
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &cpu_desc, __uuidof(ID3D12DescriptorHeap), &cpu_heap);
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &gpu_desc, __uuidof(ID3D12DescriptorHeap), &gpu_heap);
    CHECK(cpu_heap && gpu_heap, "CBV/SRV/UAV heaps");

    // The elements, in title memory (CPU and GPU share it on the console).
    auto* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    CHECK(memory != nullptr, "title memory for the elements");
    if (!queue || !allocator || !list || !fence || !root || !pso || !out || !readback || !cpu_heap || !gpu_heap || !memory) {
        std::fprintf(stderr, "FAIL: test_d3d12_console_typed_buffer_formats: setup\n");
        return 1;
    }

    // Case k: a typed view of its two elements made in a CPU-only heap, its 32 bytes copied into
    // slot k of the shader-visible heap with a plain memcpy.
    const D3D12_CPU_DESCRIPTOR_HANDLE staging = slot<HeapStartFn>(cpu_heap, kHeapGetCpuStart)(cpu_heap);
    const D3D12_CPU_DESCRIPTOR_HANDLE table_cpu = slot<HeapStartFn>(gpu_heap, kHeapGetCpuStart)(gpu_heap);
    const D3D12_GPU_DESCRIPTOR_HANDLE table_gpu = slot<GpuStartFn>(gpu_heap, kHeapGetGpuStart)(gpu_heap);
    D3D12_RESOURCE_DESC view_resource = buffer_desc;
    view_resource.Width = kCaseBytes;
    for (UINT k = 0; k < n; ++k) {
        uint8_t* at = memory + static_cast<size_t>(k) * kCaseBytes;
        std::memcpy(at, cases[k].data, sizeof(cases[k].data));
        struct {
            D3D12_SHADER_RESOURCE_VIEW_DESC pc;
            uint64_t location;
        } raw{};
        static_assert(sizeof(raw) == 48, "Xbox view description: PC description, then the resource location");
        raw.pc.Format = cases[k].format;
        raw.pc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.pc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.pc.Buffer.FirstElement = 0;
        raw.pc.Buffer.NumElements = 2;
        raw.pc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
        raw.location = reinterpret_cast<uint64_t>(at);
        const D3D12_CPU_DESCRIPTOR_HANDLE source{staging.ptr + static_cast<SIZE_T>(k) * kDescriptorBytes};
        slot<CreateRawSrvXFn>(dev, kDevCreatePlacedRawSrvX)(dev, &view_resource, &raw, source);
        std::memcpy(reinterpret_cast<void*>(table_cpu.ptr + static_cast<SIZE_T>(k) * kDescriptorBytes),
                    reinterpret_cast<const void*>(source.ptr), kDescriptorBytes);
    }

    // One dispatch per case: its table, and 32 bytes of output.
    const D3D12_GPU_VIRTUAL_ADDRESS out_va = slot<GetGpuVaFn>(out, kResGetGpuVirtualAddress)(out);
    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
    slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, &gpu_heap);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
    for (UINT k = 0; k < n; ++k) {
        slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, {table_gpu.ptr + static_cast<UINT64>(k) * kDescriptorBytes});
        slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 1, out_va + static_cast<UINT64>(k) * 32);
        slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
    }
    D3D12_RESOURCE_BARRIER to_copy{};
    to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    to_copy.Transition.pResource = static_cast<ID3D12Resource*>(out);
    to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &to_copy);
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, readback, 0, out, 0, kOutBytes);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 20000) == WAIT_OBJECT_0, "GPU work completes");
    CloseHandle(done);

    void* result = nullptr;
    const D3D12_RANGE all{0, kOutBytes};
    hr = slot<MapFn>(readback, kResMap)(readback, 0, &all, &result);
    CHECK(hr == S_OK && result, "readback Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!result) return 1;
    const auto* got = static_cast<const uint32_t*>(result);
    for (size_t k = 0; k < kTranslated; ++k) {
        for (int e = 0; e < 2; ++e) {
            for (int c = 0; c < 4; ++c) {
                const uint32_t have = got[k * 8 + e * 4 + c];
                const uint32_t want = cases[k].want[e][c];
                const uint32_t diff = have > want ? have - want : want - have;
                const bool ok = cases[k].unorm ? diff <= 1 : have == want;
                CHECK(ok, "%s element %d component %c: 0x%08x, want 0x%08x", cases[k].name, e, "xyzw"[c],
                      static_cast<unsigned>(have), static_cast<unsigned>(want));
            }
        }
    }
    CHECK(got[kTranslated * 8] == cases[kTranslated].want[0][0], "%s (not unpacked) element 0 x: 0x%08x, want the raw dword 0x%08x",
          cases[kTranslated].name, static_cast<unsigned>(got[kTranslated * 8]), static_cast<unsigned>(cases[kTranslated].want[0][0]));

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "is not dispatched") == 0, "the pipeline and its dispatches are not refused (%zu)",
              count_of(mine, "is not dispatched"));
        CHECK(count_of(mine, "console_buffer_format") == 1, "the untranslated format is logged once (%zu)",
              count_of(mine, "console_buffer_format"));
        CHECK(count_of(mine, "a format typed buffer loads do not translate") == 1, "the log says why");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {gpu_heap, cpu_heap, readback, out, pso, root, fence, list, allocator, queue, dev}) {
        slot<ReleaseFn>(object, kRelease)(object);
    }
    VirtualFree(memory, 0, MEM_RELEASE);
    std::printf("%s: test_d3d12_console_typed_buffer_formats (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
