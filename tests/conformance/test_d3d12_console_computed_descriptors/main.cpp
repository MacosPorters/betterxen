/*
 * Conformance test: descriptor indexing of textures and buffers (#822). A console compute shader
 * that loads a texture descriptor and a buffer descriptor from its descriptor table at byte offsets
 * it computes reads the views in those table entries; an entry that holds no view of the kind read,
 * or lies past the table, reads 0.
 *
 * The shader is an original GFX10.3 program assembled with public llvm-mc (gfx1030), in a DXBC
 * container with an FSPX v1 ACCC chunk and a PSV0 chunk ([numthreads(1,1,1)]), as in
 * test_d3d12_console_texture_array. It is the program of gfx10-translate's test
 * buffers_at_computed_table_entries_are_read_from_an_array:
 *   s[24:25] = {s4, 0}                        the table (root parameter 0)
 *   s10 = s5 << 5; s11 = s6 << 5              texture entry and buffer entry (root constants 0, 1)
 *   s_load_dwordx8 s[12:19], s[24:25], s10    the texture descriptor
 *   s_load_dwordx4 s[20:23], s[24:25], s11    the buffer descriptor
 *   v3 = s7                                   the element (root constant 2)
 *   image_load v[4:7], (0, 0), s[12:19]       dim 2D, dmask 0xf
 *   buffer_load_format_xyzw v[8:11], v3, s[20:23], 0 idxen    typed element v3
 *   buffer_load_dword v12, 0, s[20:23], 0 offen               dword at byte 0
 *   s_buffer_load_dword s26, s[20:23], null                   dword at byte 0
 *   stores v[4:7], v[8:11], v12 and s26 at bytes 0, 16, 32 and 36 of the root UAV in s[8:9]
 *   (parameter 2).
 *   s_load_dwordx4 s[32:35], s[24:25], 0xa0                fixed buffer at entry 5
 *   buffer_load_dword v15, v[1:2], s[32:35], 0 idxen offen offset:1
 *       with v1=1 and v2=3, reads byte 12, from stride 8 plus 3 plus 1
 *   store v15 at byte 40 of the root UAV.
 * A console CBV/SRV/UAV descriptor is 32 bytes, so byte offset 32 * k is entry k.
 *
 * The table (root parameter 0, 8 SRVs) holds: entry 0 a 1x1 R8G8B8A8_UNORM texture; entry 1 a
 * constant buffer view; entry 2 an unordered-access view of a buffer; entry 3 nothing; entries 4-7
 * typed buffer views (CreatePlacedRawShaderResourceViewX) of two elements each in title memory, of
 * R32_FLOAT, R16G16B16A16_FLOAT, R8G8B8A8_UNORM and R10G10B10A2_UNORM. Each dispatch names a texture
 * entry, a buffer entry and an element, and writes what it read to its own 64 bytes. Expected values
 * come from the format definitions (public D3D12 / DXGI documentation), computed here from the bytes
 * written, not from the translator:
 *   the texture: its texel as UNORM floats (c / 255); every other entry, entry 8 (one past the
 *   table) and entry 9 read (0, 0, 0, 0);
 *   a typed load: R32_FLOAT x = the float, y = z = 0, w = 1.0; R16G16B16A16_FLOAT binary16 widened
 *   exactly; R8G8B8A8_UNORM c / 255, red in the lowest byte; R10G10B10A2_UNORM r, g, b as c / 1023
 *   and a as c / 3 (UNORM results may differ from the correctly rounded quotient by one unit in the
 *   last place); an entry that holds no buffer view, or none, reads (0, 0, 0, 0);
 *   a raw load and a scalar load: the buffer's first dword, or 0.
 * With BX_TEST_TEXTURE1D=1, entry 3 is a 1D texture. The shader reads texel 1 as 1D
 * and texel (0,0) as 2D from the same computed entry. Only the matching view has
 * a nonzero result. A byte-address buffer and both texture types share the slice.
 * The descriptor heap's GetDesc reports the 16 descriptors it was created with (the shim's host heap
 * holds more, for array slices).
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 16 CreateRootSignature, 17 CreateConstantBufferView,
 * 18 CreateShaderResourceView, 19 CreateUnorderedAccessView, 27 CreateCommittedResource,
 * 36 CreateFence, 48 CreateCommandQueueX, 62 CreateComputePipelineStateX,
 * 70 CreatePlacedRawShaderResourceViewX, 73 CreateCommandListX; resource 8 Map,
 * 11 GetGPUVirtualAddress; descriptor heap 8 GetDesc, 9 GetCPUDescriptorHandleForHeapStart,
 * 10 GetGPUDescriptorHandleForHeapStart; command list 9 Close, 14 Dispatch, 15 CopyBufferRegion,
 * 16 CopyTextureRegion, 25 SetPipelineState, 26 ResourceBarrier, 32 SetDescriptorHeaps,
 * 33 SetComputeRootSignature, 35 SetComputeRootDescriptorTable, 39 SetComputeRoot32BitConstants,
 * 45 SetComputeRootUnorderedAccessView; queue 10 ExecuteCommandLists, 16 Signal; fence
 * 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateConstantBufferView = 17, kDevCreateShaderResourceView = 18, kDevCreateUnorderedAccessView = 19;
constexpr int kDevCreateCommittedResource = 27, kDevCreateFence = 36, kDevCreateCommandQueueX = 48;
constexpr int kDevCreateComputePipelineStateX = 62, kDevCreatePlacedRawSrvX = 70, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11;
constexpr int kHeapGetDesc = 8, kHeapGetCpuStart = 9, kHeapGetGpuStart = 10;
constexpr int kListClose = 9, kListDispatch = 14, kListCopyBufferRegion = 15, kListCopyTextureRegion = 16;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootDescriptorTable = 35;
constexpr int kListSetComputeRoot32BitConstants = 39, kListSetComputeRootUnorderedAccessView = 45;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT kXboxViewSize = 32;   // a console CBV/SRV/UAV descriptor
constexpr UINT kHeapDescriptors = 16;
constexpr UINT kTableEntries = 8;
constexpr UINT kCaseBytes = 256;     // title memory per buffer view
constexpr UINT kOutStride = 64;      // output bytes per dispatch

/* llvm-mc -arch=amdgcn -mcpu=gfx1030 of the program in the header. */
const uint32_t kIndexedCs[] = {
    0xbe980304u, 0xbe990380u, 0x8f0a8505u, 0x8f0b8506u, 0xf40c030cu, 0x14000000u, 0xf408050cu, 0x16000000u,
    0x7e020280u, 0x7e040280u, 0x7e060207u, 0x7e1a0280u, 0xbf8cc07fu, 0xf0001f08u, 0x00030401u, 0xe00c2000u,
    0x80050803u, 0xe0301000u, 0x80050c0du, 0xf420068au, 0xfa000000u, 0xbe9c0308u, 0xbe9d0309u, 0xbe9e03c1u,
    0xbe9f03ffu, 0x31014facu, 0xbf8c0070u, 0x7e1c021au, 0xe0781000u, 0x8007040du, 0xe0781010u, 0x8007080du,
    0xe0701020u, 0x80070c0du, 0xe0701024u, 0x80070e0du,
    0xf408080cu, 0xfa0000a0u, 0x7e020281u, 0x7e040283u, 0xbf8cc07fu, 0xe0303001u, 0x80080f01u,
    0xbf8c3f70u, 0xe0701028u, 0x80070f0du, 0xbf810000u};

/* llvm-mc for gfx1030: image_load (1D, x=1) through the same s[12:19]
 * descriptor as the 2D load, then write xyzw at byte 44 of the output. */
const uint32_t kRead1d[] = {
    0x7e200281, 0xf0001f00, 0x00031010, 0xbf8c3f70, 0xe078102c, 0x8007100d,
};
const uint8_t kTexels1d[8] = {0, 0, 0, 0, 153, 51, 102, 204};

/* The texture's texel, R G B A bytes. */
const uint8_t kTexel[4] = {0, 51, 255, 102};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                              \
    do {                                                                                              \
        ++g_checks;                                                                                   \
        if (!(cond)) {                                                                                \
            ++g_failed;                                                                               \
            std::fprintf(stderr, "FAIL: test_d3d12_console_computed_descriptors:%d: ", __LINE__);     \
            std::fprintf(stderr, __VA_ARGS__);                                                        \
            std::fprintf(stderr, "\n");                                                               \
        }                                                                                             \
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

using GpuStartFn = D3D12_GPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using HeapGetDescFn = D3D12_DESCRIPTOR_HEAP_DESC*(STDMETHODCALLTYPE*)(void*, D3D12_DESCRIPTOR_HEAP_DESC*);
using CreateCbvFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateRawSrvXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);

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

/* A typed buffer view of two elements, in table entry `entry`. */
struct Case {
    const char* name;
    DXGI_FORMAT format;
    uint8_t data[32];      // elements 0 and 1
    uint32_t want[2][4];   // per element: x, y, z, w as bits
    bool unorm;            // one unit in the last place allowed
};

std::vector<Case> make_cases() {
    std::vector<Case> cases;
    {
        Case c{"R32_FLOAT", DXGI_FORMAT_R32_FLOAT, {}, {}, false};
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
        Case c{"R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT, {}, {}, false};
        const uint16_t h[8] = {0x3c00, 0xc000, 0x3800, 0x7bff, 0x3555, 0x8000, 0x0400, 0xfc00};
        std::memcpy(c.data, h, sizeof(h));
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 4; ++k) c.want[e][k] = bits(half_value(h[4 * e + k]));
        }
        cases.push_back(c);
    }
    {
        Case c{"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM, {0, 51, 128, 255, 1, 254, 127, 64}, {}, true};
        for (int e = 0; e < 2; ++e) {
            for (int k = 0; k < 4; ++k) c.want[e][k] = bits(unorm(c.data[4 * e + k], 8));
        }
        cases.push_back(c);
    }
    {
        Case c{"R10G10B10A2_UNORM", DXGI_FORMAT_R10G10B10A2_UNORM, {}, {}, true};
        const uint32_t rgba[2][4] = {{0, 1023, 512, 3}, {1, 341, 1022, 1}};
        for (int e = 0; e < 2; ++e) {
            const uint32_t packed = rgba[e][0] | (rgba[e][1] << 10) | (rgba[e][2] << 20) | (rgba[e][3] << 30);
            std::memcpy(c.data + 4 * e, &packed, 4);
            for (int k = 0; k < 3; ++k) c.want[e][k] = bits(unorm(rgba[e][k], 10));
            c.want[e][3] = bits(unorm(rgba[e][3], 2));
        }
        cases.push_back(c);
    }
    return cases;
}

constexpr UINT kFirstBufferEntry = 4;

/* A dispatch: the texture entry, the buffer entry and the element it reads. */
struct Work {
    uint32_t texture, buffer, element;
};
const Work kWork[] = {
    {0, 4, 1},   // the texture; R32_FLOAT element 1
    {1, 5, 0},   // a constant buffer view as a texture; R16G16B16A16_FLOAT element 0
    {2, 6, 1},   // an unordered-access view as a texture; R8G8B8A8_UNORM element 1
    {3, 7, 0},   // an empty entry as a texture; R10G10B10A2_UNORM element 0
    {9, 0, 0},   // past the table as a texture; the texture as a buffer
    {0, 9, 1},   // the texture again; past the table as a buffer
    {8, 3, 1},   // one past the table as a texture; an empty entry as a buffer
    {0, 1, 0},   // the texture; a constant buffer view as a buffer (a buffer of no format)
};

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    char mode[2] = {};
    const bool test_1d = GetEnvironmentVariableA("BX_TEST_TEXTURE1D", mode, sizeof(mode)) == 1 && mode[0] == '1';
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-computed-desc-cache-%lu-%lu", temp,
                  static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(GetTickCount()));
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");
    SetEnvironmentVariableA("BX_SHADER_CACHE", cache);
    SetEnvironmentVariableA("BX_NULL_RENDER", nullptr);
    SetEnvironmentVariableA("BX_TEXTURE_ARRAYS", nullptr);
    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_computed_descriptors: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_computed_descriptors: %s\n",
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

    // Root signature: DescriptorTable(SRV t0..t7), RootConstants(3, b0), RootUAV(u0).
    void* root = nullptr;
    {
        D3D12_DESCRIPTOR_RANGE r{};
        r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        r.NumDescriptors = kTableEntries;
        D3D12_ROOT_PARAMETER p[3] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable = {1, &r};
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[1].Constants = {0, 0, 3};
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
        CHECK(hr == S_OK && root, "CreateRootSignature(SRV table, constants, root UAV) hr=0x%08lx",
              static_cast<unsigned long>(hr));
    }

    std::vector<uint32_t> shader(std::begin(kIndexedCs), std::end(kIndexedCs));
    if (test_1d) shader.insert(shader.end() - 1, std::begin(kRead1d), std::end(kRead1d));
    const std::vector<uint8_t> cs = compute_container(shader.data(), shader.size(), 1, 1, 1);
    void* pso = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        d.CS = {cs.data(), cs.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso);
        CHECK(hr == S_OK && pso, "CreateComputePipelineStateX(indexed texture and buffer) hr=0x%08lx",
              static_cast<unsigned long>(hr));
    }
    if (!root || !pso) return 1;

    // The texture (entry 0), filled from an upload buffer that also backs the constant buffer view.
    constexpr UINT kRowPitch = 256;
    constexpr UINT kUpload1dOffset = 2 * kRowPitch;
    void* upload = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, (test_1d ? 3 : 2) * kRowPitch, D3D12_RESOURCE_FLAG_NONE,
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
    void* tex = nullptr;
    slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &default_hp, D3D12_HEAP_FLAG_NONE, &tex_desc,
                                                              D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                              __uuidof(ID3D12Resource), &tex);
    void* tex1d = nullptr;
    if (test_1d) {
        tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
        tex_desc.Width = 2;
        hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &default_hp, D3D12_HEAP_FLAG_NONE, &tex_desc,
                                                                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                       __uuidof(ID3D12Resource), &tex1d);
        CHECK(hr == S_OK && tex1d, "Texture1D creation hr=0x%08lx", static_cast<unsigned long>(hr));
        if (!tex1d) return 1;
    }
    if (upload_ptr) {
        std::memcpy(upload_ptr, kTexel, 4);
        if (test_1d) std::memcpy(static_cast<uint8_t*>(upload_ptr) + kUpload1dOffset, kTexels1d, sizeof(kTexels1d));
        std::memset(static_cast<uint8_t*>(upload_ptr) + kRowPitch, 0x5a, kRowPitch);   // the constant buffer
    }
    void* uav_buffer = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kHeapDescriptors;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hd, __uuidof(ID3D12DescriptorHeap), &heap);
    constexpr UINT64 kOutBytes = sizeof(kWork) / sizeof(kWork[0]) * kOutStride;
    void* out = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kOutBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    void* rb = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kOutBytes, D3D12_RESOURCE_FLAG_NONE,
                           D3D12_RESOURCE_STATE_COPY_DEST);
    auto* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    CHECK(upload_ptr && tex && uav_buffer && heap && out && rb && memory, "texture, heap, buffers and title memory created");
    if (!upload_ptr || !tex || !uav_buffer || !heap || !out || !rb || !memory) return 1;

    D3D12_DESCRIPTOR_HEAP_DESC seen{};
    slot<HeapGetDescFn>(heap, kHeapGetDesc)(heap, &seen);
    CHECK(seen.NumDescriptors == kHeapDescriptors && seen.Type == hd.Type && seen.Flags == hd.Flags,
          "GetDesc reports the heap as created: %u descriptors, type %d, flags 0x%x", seen.NumDescriptors,
          static_cast<int>(seen.Type), static_cast<unsigned>(seen.Flags));

    const D3D12_CPU_DESCRIPTOR_HANDLE heap_start = slot<HeapStartFn>(heap, kHeapGetCpuStart)(heap);
    const D3D12_GPU_DESCRIPTOR_HANDLE heap_gpu = slot<GpuStartFn>(heap, kHeapGetGpuStart)(heap);
    const auto entry = [&](UINT k) { return D3D12_CPU_DESCRIPTOR_HANDLE{heap_start.ptr + static_cast<SIZE_T>(k) * kXboxViewSize}; };
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        slot<CreateSrvFn>(dev, kDevCreateShaderResourceView)(dev, tex, &srv, entry(0));
        if (test_1d) slot<CreateSrvFn>(dev, kDevCreateShaderResourceView)(dev, tex1d, nullptr, entry(3));
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
        cbv.BufferLocation = slot<GetGpuVaFn>(upload, kResGetGpuVirtualAddress)(upload) + kRowPitch;
        cbv.SizeInBytes = 256;
        slot<CreateCbvFn>(dev, kDevCreateConstantBufferView)(dev, &cbv, entry(1));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = 64;
        slot<CreateUavFn>(dev, kDevCreateUnorderedAccessView)(dev, uav_buffer, nullptr, &uav, entry(2));
    }
    const std::vector<Case> cases = make_cases();
    D3D12_RESOURCE_DESC view_resource{};
    view_resource.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    view_resource.Width = kCaseBytes;
    view_resource.Height = 1;
    view_resource.DepthOrArraySize = 1;
    view_resource.MipLevels = 1;
    view_resource.SampleDesc.Count = 1;
    view_resource.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (UINT k = 0; k < cases.size(); ++k) {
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
        raw.pc.Buffer.NumElements = 2;
        raw.location = reinterpret_cast<uint64_t>(at);
        slot<CreateRawSrvXFn>(dev, kDevCreatePlacedRawSrvX)(dev, &view_resource, &raw, entry(kFirstBufferEntry + k));
    }

    {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = static_cast<ID3D12Resource*>(tex);
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = static_cast<ID3D12Resource*>(upload);
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, kRowPitch};
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
        transition(list, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        if (test_1d) {
            dst.pResource = static_cast<ID3D12Resource*>(tex1d);
            src.PlacedFootprint.Offset = kUpload1dOffset;
            src.PlacedFootprint.Footprint.Width = 2;
            slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
            transition(list, tex1d, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
    }
    void* heaps[] = {heap};
    slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps);
    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
    slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, heap_gpu);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
    const D3D12_GPU_VIRTUAL_ADDRESS out_va = slot<GetGpuVaFn>(out, kResGetGpuVirtualAddress)(out);
    constexpr size_t kWorkCount = sizeof(kWork) / sizeof(kWork[0]);
    for (size_t k = 0; k < kWorkCount; ++k) {
        const uint32_t constants[3] = {kWork[k].texture, kWork[k].buffer, kWork[k].element};
        slot<SetRootConstsFn>(list, kListSetComputeRoot32BitConstants)(list, 1, 3, constants, 0);
        slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 2, out_va + kOutStride * k);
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
        for (size_t k = 0; k < kWorkCount; ++k) {
            const Work& w = kWork[k];
            const auto* got = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped) + kOutStride * k);
            // The texture read.
            for (int c = 0; c < 4; ++c) {
                float have = 0;
                std::memcpy(&have, &got[c], 4);
                const float want = w.texture == 0 ? kTexel[c] / 255.0f : 0.0f;
                CHECK(std::fabs(have - want) < 1e-3f, "dispatch %zu: texture entry %u component %c: %f, expected %f", k, w.texture,
                      "xyzw"[c], static_cast<double>(have), static_cast<double>(want));
            }
            if (test_1d) {
                for (int c = 0; c < 4; ++c) {
                    float have = 0;
                    std::memcpy(&have, &got[11 + c], 4);
                    const float want = w.texture == 3 ? kTexels1d[4 + c] / 255.0f : 0.0f;
                    CHECK(std::fabs(have - want) < 1e-3f, "dispatch %zu: Texture1D entry %u component %c: %f, expected %f", k,
                          w.texture, "xyzw"[c], static_cast<double>(have), static_cast<double>(want));
                }
            }
            // The buffer reads. Entry 1, a constant buffer view, is a buffer of no format: its typed
            // load reads raw dwords (0x5a5a5a5a) and its raw loads its first dword.
            const bool typed = w.buffer >= kFirstBufferEntry && w.buffer < kFirstBufferEntry + cases.size();
            const bool constant = w.buffer == 1;
            for (int c = 0; c < 4; ++c) {
                const uint32_t want = typed ? cases[w.buffer - kFirstBufferEntry].want[w.element][c] : constant ? 0x5a5a5a5au : 0u;
                const uint32_t have = got[4 + c];
                const uint32_t diff = have > want ? have - want : want - have;
                const bool ok = typed && cases[w.buffer - kFirstBufferEntry].unorm ? diff <= 1 : have == want;
                CHECK(ok, "dispatch %zu: typed load of buffer entry %u element %u component %c: 0x%08x, expected 0x%08x", k, w.buffer,
                      w.element, "xyzw"[c], static_cast<unsigned>(have), static_cast<unsigned>(want));
            }
            uint32_t first = constant ? 0x5a5a5a5au : 0u;
            if (typed) std::memcpy(&first, cases[w.buffer - kFirstBufferEntry].data, 4);
            CHECK(got[8] == first, "dispatch %zu: raw load of buffer entry %u: 0x%08x, expected 0x%08x", k, w.buffer,
                  static_cast<unsigned>(got[8]), static_cast<unsigned>(first));
            CHECK(got[9] == first, "dispatch %zu: scalar load of buffer entry %u: 0x%08x, expected 0x%08x", k, w.buffer,
                  static_cast<unsigned>(got[9]), static_cast<unsigned>(first));
            uint32_t fixed = 0;
            std::memcpy(&fixed, reinterpret_cast<const uint8_t*>(cases[1].data) + 12, sizeof(fixed));
            CHECK(got[10] == fixed, "dispatch %zu: fixed entry used the bound stride, got 0x%08x, expected 0x%08x", k,
                  static_cast<unsigned>(got[10]), static_cast<unsigned>(fixed));
        }
    }

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "is not dispatched") == 0 && count_of(mine, "is not translated") == 0 && count_of(mine, "is not drawn") == 0,
              "the pipeline and its dispatches are not refused");
        CHECK(count_of(mine, "console_array_slice") == 0, "every dispatch's array slice is bound and filled (%zu)",
              count_of(mine, "console_array_slice"));
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    if (tex1d) slot<ReleaseFn>(tex1d, kRelease)(tex1d);
    for (void* obj : {rb, out, heap, uav_buffer, tex, upload, pso, root, fence, list, allocator, queue, dev}) {
        slot<ReleaseFn>(obj, kRelease)(obj);
    }
    VirtualFree(memory, 0, MEM_RELEASE);
    std::printf("%s: test_d3d12_console_computed_descriptors (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
