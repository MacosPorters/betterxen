/*
 * Conformance test: views of placed memory whose descriptions alternate at one address reuse their
 * host resources.
 *
 * CreatePlacedRawShaderResourceViewX makes a view of title memory at an address from a resource
 * description, with no resource object; d3d12_xs backs it with a host resource of its own (an
 * implicit shadow). A view that overlaps an implicit shadow of another address or shape retires that
 * shadow: the title has placed something else there (#782). A title also views the same memory with
 * descriptions that alternate, each view retiring the shadow of the other. Before this test each
 * such view made a new host resource (and, for a buffer, a full copy of title memory): the target
 * build, with console shaders on, made about 91,000 in 120 s.
 *
 * The program views one address of its own memory 200 times, alternating two shapes of a texture in
 * the linear console layout (0x100): A, 16 x 16 R8G8B8A8, and B, 16 x 8 of the same format. Each
 * view is followed by a queue submission. Expected, from the program alone:
 *   - views 3 to 200 each have the address and shape of a view made two views earlier, whose host
 *     resource was retired one submission before (well inside the shim's 64-submission margin), so
 *     at most 2 host resources are made in all (the shim logs `placed_shadow_stats ... created=N
 *     revived=M`, every event with BX_PLACED_LOG_EVERY=1), and at least 190 views take one back;
 *   - the texels A's view shows are the title memory's at that view: every A view is drawn (the
 *     `textured` console pair of test_d3d12_console_texture_contents) and read back. The program
 *     rewrites the texture's memory every third pair of views, so some views find it changed since
 *     their resource was retired and some do not.
 * Then, after 100 ms, A stays live for 10 draws while the program rewrites its memory before each: every copy after
 * the first writes the upload buffer of the one before (`uploads_reused` grows by at least 9, and at
 * most one upload buffer is made, for the first).
 * Without the shim's reuse, created is 200 and no view is revived.
 *
 * Slots (Xbox-layout tables, ADR 0009): as in test_d3d12_console_texture_contents.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

#define BX_TEST_NAME "test_d3d12_placed_shadow_reuse"

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateConstantBufferView = 17, kDevCreateRenderTargetView = 20;
constexpr int kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreatePlacedRawShaderResourceViewX = 70;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73, kDevCreatePipelineState = 86;
constexpr int kResMap = 8, kResUnmap = 9, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9;
constexpr int kAllocatorReset = 8, kListReset = 10;
constexpr int kListClose = 9, kListDrawInstanced = 12, kListCopyTextureRegion = 16;
constexpr int kListIASetPrimitiveTopology = 20, kListRSSetViewports = 21, kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetGraphicsRootSignature = 34, kListSetGraphicsRootDescriptorTable = 36;
constexpr int kListIASetVertexBuffers = 48, kListOMSetRenderTargets = 50, kListClearRenderTargetView = 52;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

constexpr int kPairs = 100;                // 200 views, 200 submissions
constexpr int kLiveDraws = 10;             // draws of a live view whose memory changes before each
constexpr UINT kSize = 16;                 // texture A and the render target, in texels
constexpr UINT kReadPitch = 256;           // readback rows (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
constexpr UINT kLinearPitch = 256;         // linear console layout: rows 256-byte aligned
constexpr UINT kLayoutLinear = 0x100;

/* s_swappc_b64 s[4:5], s[4:5] ; s_load_dwordx4 s[12:15], s[8:9] ; s_buffer_load_dwordx4 s[16:19], s[12:15] ;
 * v_mul_f32 v0, s16, v4 ; v_fma_f32 v1, s17, v5, s19 ; v_mov_b32 v2, 0 ; v_mov_b32 v3, 1.0 ;
 * exp pos0, v0, v1, v2, v3 done ; exp param0, v6, v7, v2, v3 ; s_endpgm */
const uint32_t kTableVs[] = {0xbe842104, 0xf4080304, 0xfa000000, 0xbf8cc07f, 0xf4280406, 0xfa000000, 0xbf8cc07f, 0x10000810, 0xd54b0001,
                             0x004e0a11, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020100, 0xf800020f, 0x03020706, 0xbf810000};
/* gfx10-translate tests/goldens/textured.ps.hex: interpolate parameter 0 .xy, load the texture
 * (entry 1) and the sampler descriptors, image_sample, v4 = v4 * v4, exp mrt0. */
const uint32_t kTexturedPs[] = {0xbe8a047e, 0xbefe0a7e, 0xbefc0302, 0xc8080000, 0xc8090001, 0xc80c0100, 0xc80d0101,
                                0xf40c0004, 0xfa000020, 0xf408030a, 0xfa000000, 0x87fe0a7e, 0xbf8cc07f, 0xf0800f08,
                                0x00600402, 0xbf8c3f70, 0x10080904, 0xf800180f, 0x07060504, 0xbf810000};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                          \
    do {                                                                                          \
        ++g_checks;                                                                               \
        if (!(cond)) {                                                                            \
            ++g_failed;                                                                           \
            std::fprintf(stderr, "FAIL: " BX_TEST_NAME ":%d: ", __LINE__);                        \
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
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreatePlacedRawSrvXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateCbvFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using ResetAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetListFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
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
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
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

/* A console-style container of one stage's code, as in test_d3d12_console_pipeline_first_draw:
 * a DXBC file with one ACCC chunk (a BetterXen FSPX v1 table and the XBCH code record).
 * `fspx_stage` is 1 for pixel, 2 for vertex. */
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

/* Texel (x, y) of texture A in variant v (0 or 1), as R8G8B8A8 bytes. */
void texel(UINT x, UINT y, uint8_t out[4], int variant) {
    out[0] = (x < kSize / 2) == (variant == 0) ? 255 : 0;
    out[1] = static_cast<uint8_t>(variant == 0 ? 16 * y : 255 - 16 * y);
    out[2] = static_cast<uint8_t>(16 * x);
    out[3] = 255;
}

void write_texture(uint8_t* at, int variant) {
    for (UINT y = 0; y < kSize; ++y) {
        for (UINT x = 0; x < kSize; ++x) texel(x, y, at + static_cast<size_t>(y) * kLinearPitch + static_cast<size_t>(x) * 4, variant);
    }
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

/* The value of `key=` in the last `placed_shadow_stats` line of `text`, or -1. */
long long last_stat(const std::string& text, const char* key) {
    const size_t line = text.rfind("\"placed_shadow_stats\"");
    if (line == std::string::npos) return -1;
    const std::string needle = std::string(" ") + key + "=";
    const size_t end = text.find('\n', line);
    const size_t at = text.find(needle, line);
    if (at == std::string::npos || (end != std::string::npos && at > end)) return -1;
    return std::strtoll(text.c_str() + at + needle.size(), nullptr, 10);
}

/* Pixels of a read-back R8G8B8A8 image that differ from texture A's variant by more than 2 in a channel. */
unsigned wrong_pixels(const uint8_t* pixels, int variant) {
    unsigned wrong = 0;
    for (UINT y = 0; y < kSize; ++y) {
        for (UINT x = 0; x < kSize; ++x) {
            const uint8_t* p = pixels + static_cast<size_t>(y) * kReadPitch + static_cast<size_t>(x) * 4;
            uint8_t want[4];
            texel(x, y, want, variant);
            bool ok = true;
            for (int c = 0; c < 4; ++c) ok = ok && std::abs(p[c] - want[c]) <= 2;
            if (!ok) {
                if (wrong < 3) {
                    std::fprintf(stderr, "  pixel (%u, %u): %d %d %d %d, want %d %d %d %d\n", x, y, p[0], p[1], p[2], p[3], want[0],
                                 want[1], want[2], want[3]);
                }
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
    SetEnvironmentVariableA("BX_PLACED_LOG_EVERY", "1");   // every shadow and counted event is logged

    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: " BX_TEST_NAME ": host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto serialize = d3d12 ? reinterpret_cast<SerializeRootFn>(
                                 reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeVersionedRootSignature")))
                           : nullptr;
    // Without the shader libraries the views and counts are still checked; the draws are not.
    const bool draws = serialize && LoadLibraryA("dxcompiler.dll");
    if (!draws) std::printf("note: no dxcompiler.dll beside the shims (bx-cli run --gdk-libraries); the contents checks did not run\n");

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* empty_allocator = nullptr;
    void* empty_list = nullptr;
    void* fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    for (void** a : {&allocator, &empty_allocator}) {
        slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), a);
    }
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, empty_allocator, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                                     &empty_list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

    void* root = nullptr;
    void* pipeline = nullptr;
    if (draws) {
        // Root signature: one table of the title's own ranges, a CBV (entry 0) and an SRV (entry 1).
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        ranges[0].NumDescriptors = 1;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[1].NumDescriptors = 1;
        ranges[1].OffsetInDescriptorsFromTableStart = 1;
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {2, ranges};
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        root_desc.Desc_1_0.NumParameters = 1;
        root_desc.Desc_1_0.pParameters = &param;
        root_desc.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob* root_blob = nullptr;
        hr = serialize(&root_desc, &root_blob, nullptr);
        if (SUCCEEDED(hr) && root_blob) {
            hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                                  __uuidof(ID3D12RootSignature), &root);
        }
        CHECK(hr == S_OK && root, "CreateRootSignature hr=0x%08lx", static_cast<unsigned long>(hr));
        const std::vector<uint8_t> vs = console_container(kTableVs, sizeof(kTableVs) / 4, 2);
        const std::vector<uint8_t> ps = console_container(kTexturedPs, sizeof(kTexturedPs) / 4, 1);
        const D3D12_INPUT_ELEMENT_DESC elements[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        Stream s;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, static_cast<ID3D12RootSignature*>(root));
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE{vs.data(), vs.size()});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{ps.data(), ps.size()});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC{elements, 1});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
        D3D12_RT_FORMAT_ARRAY formats{};
        formats.NumRenderTargets = 1;
        formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, formats);
        D3D12_RASTERIZER_DESC raster{};
        raster.FillMode = D3D12_FILL_MODE_SOLID;
        raster.CullMode = D3D12_CULL_MODE_NONE;
        raster.DepthClipEnable = TRUE;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, raster);
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC{});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC{1, 0});
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{s.bytes.size(), s.bytes.data()};
        hr = slot<CreateStreamFn>(dev, kDevCreatePipelineState)(dev, &desc, __uuidof(ID3D12PipelineState), &pipeline);
        CHECK(hr == S_OK && pipeline, "CreatePipelineState(textured console pair) hr=0x%08lx", static_cast<unsigned long>(hr));
    }

    // Title memory: texture A's texels at its start (16 rows at 256 bytes).
    void* memory = VirtualAlloc(nullptr, 64 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    CHECK(memory != nullptr, "VirtualAlloc for the title memory");
    if (!memory) return 1;
    auto* texels = static_cast<uint8_t*>(memory);
    D3D12_RESOURCE_DESC shape_a{};
    shape_a.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    shape_a.Width = kSize;
    shape_a.Height = kSize;
    shape_a.DepthOrArraySize = 1;
    shape_a.MipLevels = 1;
    shape_a.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    shape_a.SampleDesc.Count = 1;
    shape_a.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(kLayoutLinear);
    D3D12_RESOURCE_DESC shape_b = shape_a;
    shape_b.Height = kSize / 2;

    // Render target, readback, vertices and constants.
    D3D12_HEAP_PROPERTIES default_heap{}, upload_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC target_desc = shape_a;
    target_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    void* target = nullptr;
    void* readback = nullptr;
    void* upload = nullptr;
    hr = committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                   __uuidof(ID3D12Resource), &target);
    CHECK(hr == S_OK && target, "render target hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Width = static_cast<UINT64>(kReadPitch) * kSize;
    hr = committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                   __uuidof(ID3D12Resource), &readback);
    CHECK(hr == S_OK && readback, "readback buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Width = 64 * 1024;
    hr = committed(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                   __uuidof(ID3D12Resource), &upload);
    CHECK(hr == S_OK && upload, "upload buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &rtv_heap_desc, __uuidof(ID3D12DescriptorHeap), &rtv_heap);
    CHECK(hr == S_OK && rtv_heap, "RTV heap hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_DESCRIPTOR_HEAP_DESC view_heap_desc{};
    view_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_heap_desc.NumDescriptors = 4;
    view_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* view_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &view_heap_desc, __uuidof(ID3D12DescriptorHeap), &view_heap);
    CHECK(hr == S_OK && view_heap, "CBV/SRV heap hr=0x%08lx", static_cast<unsigned long>(hr));
    const bool made = queue && allocator && list && empty_allocator && empty_list && fence && target && readback && upload && rtv_heap &&
                      view_heap && (!draws || (root && pipeline));
    if (!made) {
        std::fprintf(stderr, "FAIL: " BX_TEST_NAME ": setup\n");
        return 1;
    }
    CHECK(slot<CloseFn>(empty_list, kListClose)(empty_list) == S_OK, "empty list Close");
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);
    slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, target, nullptr, rtv);

    // A full-target quad (x, y, u, v) at offset 0, the constants (1, 1, 0, 0) at offset 4096.
    const float quad[] = {-1, 1, 0, 0, 1, 1, 1, 0, -1, -1, 0, 1, -1, -1, 0, 1, 1, 1, 1, 0, 1, -1, 1, 1};
    void* mapped = nullptr;
    hr = slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &mapped);
    CHECK(hr == S_OK && mapped, "upload buffer Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!mapped) return 1;
    std::memcpy(mapped, quad, sizeof(quad));
    const float scale[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    std::memset(static_cast<uint8_t*>(mapped) + 4096, 0, 256);
    std::memcpy(static_cast<uint8_t*>(mapped) + 4096, scale, sizeof(scale));
    const D3D12_GPU_VIRTUAL_ADDRESS upload_va = slot<GetGpuVaFn>(upload, kResGetGpuVirtualAddress)(upload);
    const D3D12_VERTEX_BUFFER_VIEW vbv{upload_va, sizeof(quad), 16};

    // Heap slots: 0 the constants, 1 view A (the drawn table is slots 0-1), 3 view B (never drawn).
    const D3D12_CPU_DESCRIPTOR_HANDLE view_start = slot<HeapStartFn>(view_heap, kHeapGetCpuStart)(view_heap);
    const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{upload_va + 4096, 256};
    slot<CreateCbvFn>(dev, kDevCreateConstantBufferView)(dev, &cbv, view_start);
    struct alignas(8) {
        D3D12_SHADER_RESOURCE_VIEW_DESC pc;
        uint64_t location;
    } xbox_srv{};
    xbox_srv.pc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    xbox_srv.pc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    xbox_srv.pc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    xbox_srv.pc.Texture2D.MipLevels = 1;
    xbox_srv.location = reinterpret_cast<uint64_t>(texels);
    auto create_view = slot<CreatePlacedRawSrvXFn>(dev, kDevCreatePlacedRawShaderResourceViewX);
    auto execute = slot<ExecuteFn>(queue, kQueueExecuteCommandLists);
    const D3D12_GPU_DESCRIPTOR_HANDLE table{view_start.ptr};

    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
    const FLOAT grey[4] = {0.5f, 0.5f, 0.5f, 0.5f};
    UINT64 fence_value = 0;
    // One submission: A's view drawn into the target and read back, waited for. Returns the wrong
    // pixels against `variant`, or kSize * kSize + 1 when the GPU work did not complete.
    auto draw_a = [&](int variant) -> unsigned {
        slot<ResetAllocatorFn>(allocator, kAllocatorReset)(allocator);
        slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
        void* heaps[] = {view_heap};
        slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps);
        slot<SetObjectFn>(list, kListSetGraphicsRootSignature)(list, root);
        slot<ViewportsFn>(list, kListRSSetViewports)(list, 1, &viewport);
        slot<ScissorsFn>(list, kListRSSetScissorRects)(list, 1, &scissor);
        slot<SetVbFn>(list, kListIASetVertexBuffers)(list, 0, 1, &vbv);
        slot<TopologyFn>(list, kListIASetPrimitiveTopology)(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        slot<SetObjectFn>(list, kListSetPipelineState)(list, pipeline);
        slot<SetTableFn>(list, kListSetGraphicsRootDescriptorTable)(list, 0, table);
        slot<SetTargetsFn>(list, kListOMSetRenderTargets)(list, 1, &rtv, FALSE, nullptr);
        slot<ClearFn>(list, kListClearRenderTargetView)(list, rtv, grey, 0, nullptr);
        slot<DrawFn>(list, kListDrawInstanced)(list, 6, 1, 0, 0);
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = static_cast<ID3D12Resource*>(target);
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = static_cast<ID3D12Resource*>(readback);
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kReadPitch};
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = static_cast<ID3D12Resource*>(target);
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &b);
        if (slot<CloseFn>(list, kListClose)(list) != S_OK) return kSize * kSize + 1;
        void* lists[] = {list};
        execute(queue, 1, lists);
        ++fence_value;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        bool ok = slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, fence_value) == S_OK &&
                  slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, fence_value, done) == S_OK &&
                  WaitForSingleObject(done, 20000) == WAIT_OBJECT_0;
        CloseHandle(done);
        if (!ok) return kSize * kSize + 1;
        void* result = nullptr;
        if (FAILED(slot<MapFn>(readback, kResMap)(readback, 0, nullptr, &result)) || !result) return kSize * kSize + 1;
        const unsigned wrong = wrong_pixels(static_cast<const uint8_t*>(result), variant);
        slot<UnmapFn>(readback, kResUnmap)(readback, 0, nullptr);
        return wrong;
    };

    // 100 pairs of views at one address: B, then A. The title rewrites A's memory every third pair.
    void* empty[] = {empty_list};
    int variant = 0;
    unsigned wrong_views = 0;
    write_texture(texels, variant);
    for (int pair = 0; pair < kPairs; ++pair) {
        create_view(dev, &shape_b, &xbox_srv, {view_start.ptr + 3 * 32});
        execute(queue, 1, empty);
        if (pair % 3 == 2) {
            variant ^= 1;
            write_texture(texels, variant);
        }
        create_view(dev, &shape_a, &xbox_srv, {view_start.ptr + 32});
        if (draws) {
            const unsigned wrong = draw_a(variant);
            if (wrong) {
                ++wrong_views;
                if (wrong_views <= 3) std::fprintf(stderr, "  pair %d (variant %d): %u pixel(s) differ\n", pair, variant, wrong);
            }
        } else {
            execute(queue, 1, empty);
        }
    }
    if (draws) {
        CHECK(wrong_views == 0, "every draw of view A shows the texels in title memory at that view (%u of %d views differ)",
              wrong_views, kPairs);
    }
    const std::string mid = read_log();

    // A stays live: its memory changes before each of 10 draws. The last view of the loop found it
    // unchanged, after which the shim waits 16 ms before checking it again: wait that out first. A
    // texture found changed is checked again at its next draw, so the draws after it follow at once.
    unsigned wrong_live = 0;
    if (draws) {
        Sleep(100);
        for (int i = 0; i < kLiveDraws; ++i) {
            variant ^= 1;
            write_texture(texels, variant);
            wrong_live += draw_a(variant) ? 1 : 0;
        }
        CHECK(wrong_live == 0, "every draw of the live view A shows its changed texels (%u of %d differ)", wrong_live, kLiveDraws);
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        const std::string views = mid.substr(before.size() <= mid.size() ? before.size() : 0);
        const long long created = last_stat(views, "created"), revived = last_stat(views, "revived");
        const size_t logged = count_of(views, "implicit shadow for a placed view");
        CHECK(created >= 1 && created <= 2, "alternating views at one address make at most 2 host resources (created=%lld)", created);
        CHECK(static_cast<long long>(logged) == created, "each host resource made is logged (%zu lines, created=%lld)", logged,
              created);
        CHECK(revived >= 2 * kPairs - 10, "at least %d views take a retired host resource back (revived=%lld)", 2 * kPairs - 10, revived);
        if (draws) {
            const std::string live = log.substr(mid.size() <= log.size() ? mid.size() : 0);
            const long long made_before = last_stat(views, "uploads_made"), made_after = last_stat(mine, "uploads_made");
            const long long reused_before = last_stat(views, "uploads_reused"), reused_after = last_stat(mine, "uploads_reused");
            // The last view of the loop found A's memory unchanged and released its buffer: the first
            // live draw makes one, the others write it again.
            CHECK(made_before >= 0 && made_after - made_before <= 1,
                  "a live texture changed before each draw makes at most one upload buffer (uploads_made %lld -> %lld)",
                  made_before, made_after);
            CHECK(reused_before >= 0 && reused_after - reused_before >= kLiveDraws - 1,
                  "its copies write the upload buffer of the copy before (uploads_reused %lld -> %lld)", reused_before, reused_after);
            CHECK(count_of(mine, "console_descriptor") == 0, "every table entry read was found through its marker");
        }
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {view_heap, rtv_heap, upload, readback, target}) slot<ReleaseFn>(object, kRelease)(object);
    if (pipeline) slot<ReleaseFn>(pipeline, kRelease)(pipeline);
    if (root) slot<ReleaseFn>(root, kRelease)(root);
    for (void* object : {fence, empty_list, list, empty_allocator, allocator, queue, dev}) slot<ReleaseFn>(object, kRelease)(object);
    VirtualFree(memory, 0, MEM_RELEASE);
    std::printf("%s: " BX_TEST_NAME " (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
