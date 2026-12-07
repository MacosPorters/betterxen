/*
 * Conformance test: console compute pipelines are translated when first dispatched (#746).
 *
 * The built-in shaders are original GFX10.3 programs assembled with public llvm-mc and wrapped in
 * DXBC containers carrying a 16-byte FSPX v1 ACCC chunk (section 1 stage=6 compute, section 6 RDNA
 * 2 code) and a PSV0 chunk declaring [numthreads].
 *
 * Checked, through an Xbox-layout device with BX_CONSOLE_SHADERS=1:
 *   1. CreateComputePipelineStateX with a root-constants + root-UAV compute shader ([numthreads(64,1,1)])
 *      dispatched via Dispatch(2, 1, 1) writes the expected 128 dwords;
 *   2. A second pipeline of the same shader hits the disk cache;
 *   3. DispatchX(192, 1, 1, USE_THREAD_DIMENSIONS=0x20) uses the extracted [numthreads(64,1,1)] to
 *      launch 3 thread groups and writes 192 dwords;
 *   4. CreatePipelineState (stream with CS subobject) + descriptor-table RWTexture2D UAV moved via
 *      CopyDescriptorsSimple and a title-side 32-byte memcpy executes image_store and fills a 16x16
 *      R8G8B8A8_UNORM texture with the expected (x/16, y/16, 0.5, 1.0) gradient;
 *   5. LDS (ds_write_b32 / s_barrier / ds_read_b32), cross-half Wave64 (v_readlane_b32 lane 33),
 *      and buffer atomics (buffer_atomic_add ... glc) produce bit-exact output on the host;
 *   6. An untranslatable compute shader is accepted at CreateComputePipelineStateX and skipped at
 *      Dispatch without crashing, logging the refusal reason.
 *   9. A table UAV of a depth-stencil texture (console-only combination) resolves to the null view
 *      the host was given, so a translated dispatch through it completes instead of ending the process.
 *   7. Optional BX_CORPUS_DIR mode: when set, loads all 8 compiled corpus compute containers
 *      (fill, groupid, floatmath, branch, loop, lds, atomic, wave), strips any DXIL chunk in memory
 *      so they are ACCC-only, dispatches each through d3d12_xs, and validates every output dword
 *      against CPU-computed expected values.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 16 CreateRootSignature, 19 CreateUnorderedAccessView,
 * 24 CopyDescriptorsSimple, 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX,
 * 62 CreateComputePipelineStateX, 73 CreateCommandListX, 86 CreatePipelineState; resource 8 Map,
 * 11 GetGPUVirtualAddress; descriptor heap 9 GetCPUDescriptorHandleForHeapStart; command list
 * 9 Close, 10 Reset, 14 Dispatch, 15 CopyBufferRegion, 16 CopyTextureRegion, 25 SetPipelineState,
 * 26 ResourceBarrier, 32 SetDescriptorHeaps, 33 SetComputeRootSignature,
 * 35 SetComputeRootDescriptorTable, 39 SetComputeRoot32BitConstants,
 * 43 SetComputeRootShaderResourceView, 45 SetComputeRootUnorderedAccessView, 80 DispatchX;
 * queue 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <algorithm>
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
constexpr int kDevCreateShaderResourceView = 18;
constexpr int kDevCreateUnorderedAccessView = 19, kDevCopyDescriptorsSimple = 24, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreateCommandQueueX = 48, kDevCreateComputePipelineStateX = 62;
constexpr int kDevCreateCommandListX = 73, kDevCreatePipelineState = 86;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListReset = 10, kListDispatch = 14, kListCopyBufferRegion = 15, kListCopyTextureRegion = 16;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetComputeRootSignature = 33, kListSetComputeRootDescriptorTable = 35;
constexpr int kListSetComputeRoot32BitConstants = 39, kListSetComputeRootShaderResourceView = 43;
constexpr int kListSetComputeRootUnorderedAccessView = 45, kListDispatchX = 80;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

/* Case 1 & 3: [numthreads(64,1,1)], RootConstants(4, b0) in s[4:7], RootUAV(u0) in s[8:9], GroupID.x in s10.
 *   tid = s10 * 64 + v0; u0[tid] = tid * s4 + s5. */
const uint32_t kRootComputeCs[] = {0xd7460001u, 0x04010c0au, 0xd5690002u, 0x02000901u, 0xd5250002u,
                                   0x02000b02u, 0x34060282u, 0xbe800308u, 0xbe810309u, 0xbe8203c1u,
                                   0xbe8303ffu, 0x31014facu, 0xe0701000u, 0x80000203u, 0xbf810000u};

/* Case 4: [numthreads(8,8,1)], DescriptorTable(UAV(u0)) in s4, GroupID.xy in s[5:6].
 *   x = s5 * 8 + v0; y = s6 * 8 + v1; u0[uint2(x, y)] = float4(x / 16.0, y / 16.0, 0.5, 1.0). */
const uint32_t kTableTexCs[] = {0xbe880304u, 0xbe890380u, 0xf40c0304u, 0xfa000000u, 0xd7460002u,
                                0x04010605u, 0xd7460003u, 0x04050606u, 0x7e080d02u, 0x7e0a0d03u,
                                0x100808ffu, 0x3d800000u, 0x100a0affu, 0x3d800000u, 0x7e0c02f0u,
                                0x7e0e02f2u, 0xbf8cc07fu, 0xf0200f08u, 0x00030402u, 0xbf810000u};

/* Case 5: [numthreads(64,1,1)], RootUAV(u0) in s[4:5].
 *   lds[v0] = 100 + v0; barrier; v5 = lds[63 - v0]; s10 = readlane(v5, 33);
 *   old = atomic_add(u0[0], 1); u0[1 + v0] = v5 + s10; u0[65 + v0] = old. */
const uint32_t kLdsAtomicWaveCs[] = {0x34020082u, 0x4a0400ffu, 0x00000064u, 0xd8340000u, 0x00000201u, 0xbf8cc07fu,
                                     0xbf8a0000u, 0x4c0600bfu, 0x34080682u, 0xd8d80000u, 0x05000004u, 0xbf8cc07fu,
                                     0xd760000au, 0x02014305u, 0xd5250006u, 0x02001505u, 0xbe800304u, 0xbe810305u,
                                     0xbe8203c1u, 0xbe8303ffu, 0x31014facu, 0x7e0e0281u, 0x7e100280u, 0xe0c85000u,
                                     0x80000708u, 0xbf8c3f70u, 0x4a120081u, 0x34121282u, 0xe0701000u, 0x80000609u,
                                     0x4a1400ffu, 0x00000041u, 0x34141482u, 0xe0701000u, 0x8000070au, 0xbf810000u};

/* Case 6: image_store through untracked s[20:27] — refused by the translator. */
const uint32_t kUntranslatableCs[] = {0xf0200108u, 0x00050001u, 0xbf810000u};

/* Case 8: [numthreads(8,8,1)], DescriptorTable(UAV/SRV(0)) in s4, RootUAV(u0) in s[5:6].
 *   c = image_load(t0, v0, v1); idx = (v1 * 8 + v0) * 16; u0[idx..idx+16] = c.
 *   Tests reading a UAV-bound RWTexture2D via image_load (resolved as SRV) and skipping dispatches
 *   when the bound descriptor table slot holds no view created by d3d12_xs. */
const uint32_t kTexFromUavCs[] = {0xbe880304u, 0xbe890380u, 0xf40c0304u, 0xfa000000u, 0xbf8cc07fu,
                                  0xf0000f08u, 0x00030400u, 0xbf8c3f70u, 0xd7460008u, 0x04010701u,
                                  0x34101084u, 0xbe800305u, 0xbe810306u, 0xbe8203c1u, 0xbe8303ffu,
                                  0x31014facu, 0xe0781000u, 0x80000408u, 0xbf810000u};

/* GFX1030: s_getpc + 64 points to the pool after s_endpgm. Read pool word one through
 * s_load_dword and write it to u0 byte zero. The other pool word is a distinct sentinel. */
constexpr uint32_t kInlineDataCs[] = {
    0xbea01f00u, 0x8020c020u, 0x82218021u, 0x80222084u, 0x82232180u,
    0xf4000911u, 0xfa000000u, 0xbf8cc07fu, 0x7e000224u, 0xbe800308u,
    0xbe810309u, 0xbe8203c1u, 0xbe8303ffu, 0x31014facu, 0xe0700000u,
    0x80000000u, 0xbf810000u, 0x10203040u, 0x6a4b9d2fu,
};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        ++g_checks;                                                                          \
        if (!(cond)) {                                                                       \
            ++g_failed;                                                                      \
            std::fprintf(stderr, "FAIL: test_d3d12_console_compute:%d: ", __LINE__);         \
            std::fprintf(stderr, __VA_ARGS__);                                               \
            std::fprintf(stderr, "\n");                                                      \
        }                                                                                    \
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
using CreateSrvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*,
                                              D3D12_CPU_DESCRIPTOR_HANDLE);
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
uint32_t get32(const uint8_t* p, size_t at) {
    uint32_t v = 0;
    std::memcpy(&v, p + at, 4);
    return v;
}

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

/* Strip any DXIL / DXBC-IL chunk from an xdxc .xs.cso container so the shader gate refuses it and
 * d3d12_xs must translate the ACCC RDNA 2 code. */
std::vector<uint8_t> strip_dxil_chunks(const std::vector<uint8_t>& blob) {
    if (blob.size() < 32 || std::memcmp(blob.data(), "DXBC", 4) != 0) return {};
    const uint32_t count = get32(blob.data(), 28);
    struct Chunk {
        uint8_t fourcc[4];
        std::vector<uint8_t> data;
    };
    std::vector<Chunk> kept;
    for (uint32_t i = 0; i < count; ++i) {
        if (32 + (i + 1) * 4 > blob.size()) return {};
        const uint32_t off = get32(blob.data(), 32 + i * 4);
        if (off + 8 > blob.size()) return {};
        const uint32_t sz = get32(blob.data(), off + 4);
        if (off + 8 + sz > blob.size()) return {};
        if (std::memcmp(blob.data() + off, "DXIL", 4) == 0 || std::memcmp(blob.data() + off, "ILDB", 4) == 0) {
            continue;
        }
        Chunk c;
        std::memcpy(c.fourcc, blob.data() + off, 4);
        c.data.assign(blob.begin() + off + 8, blob.begin() + off + 8 + sz);
        kept.push_back(std::move(c));
    }
    uint32_t cursor = 32 + static_cast<uint32_t>(kept.size()) * 4;
    std::vector<uint32_t> offsets;
    for (const Chunk& c : kept) {
        offsets.push_back(cursor);
        cursor += 8 + static_cast<uint32_t>(c.data.size());
    }
    std::vector<uint8_t> out(cursor, 0);
    std::memcpy(out.data(), "DXBC", 4);
    put32(out, 20, 1);
    put32(out, 24, cursor);
    put32(out, 28, static_cast<uint32_t>(kept.size()));
    for (size_t i = 0; i < kept.size(); ++i) {
        put32(out, 32 + i * 4, offsets[i]);
        std::memcpy(out.data() + offsets[i], kept[i].fourcc, 4);
        put32(out, offsets[i] + 4, static_cast<uint32_t>(kept[i].data.size()));
        std::memcpy(out.data() + offsets[i] + 8, kept[i].data.data(), kept[i].data.size());
    }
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

std::vector<uint8_t> read_file_bytes(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    if (sz <= 0) {
        std::fclose(f);
        return {};
    }
    std::fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    const size_t got = std::fread(buf.data(), 1, buf.size(), f);
    std::fclose(f);
    if (got != buf.size()) return {};
    return buf;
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

void uav_barrier(void* list, void* res) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = static_cast<ID3D12Resource*>(res);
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

void run_corpus_suite(void* dev, void* queue, void* allocator, void* list, void* fence, UINT64& fence_val,
                      SerializeRootFn serialize, const std::string& dir) {
    // Shared corpus root signature: RootConstants(4, b0), SRV(t0), UAV(u0).
    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[1].Descriptor = {0, 0};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[2].Descriptor = {0, 0};
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rs_desc.Desc_1_0.NumParameters = 3;
    rs_desc.Desc_1_0.pParameters = params;
    ID3DBlob* rs_blob = nullptr;
    void* root = nullptr;
    HRESULT hr = serialize(&rs_desc, &rs_blob, nullptr);
    if (SUCCEEDED(hr) && rs_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, rs_blob->GetBufferPointer(),
                                                              rs_blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                              &root);
        rs_blob->Release();
    }
    CHECK(hr == S_OK && root, "corpus CreateRootSignature hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!root) return;

    constexpr UINT kElems = 512;
    constexpr UINT64 kBufBytes = 65536;
    void* in_buf = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ);
    void* zero_buf = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                                 D3D12_RESOURCE_STATE_GENERIC_READ);
    void* out_buf = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kBufBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_COPY_DEST);
    void* rb_buf = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                               D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(in_buf && zero_buf && out_buf && rb_buf, "corpus buffers created");
    if (!in_buf || !zero_buf || !out_buf || !rb_buf) return;

    uint32_t* in_ptr = nullptr;
    void* zero_ptr = nullptr;
    slot<MapFn>(in_buf, kResMap)(in_buf, 0, nullptr, reinterpret_cast<void**>(&in_ptr));
    slot<MapFn>(zero_buf, kResMap)(zero_buf, 0, nullptr, &zero_ptr);
    std::memset(zero_ptr, 0, kBufBytes);
    const D3D12_GPU_VIRTUAL_ADDRESS in_va = slot<GetGpuVaFn>(in_buf, kResGetGpuVirtualAddress)(in_buf);
    const D3D12_GPU_VIRTUAL_ADDRESS out_va = slot<GetGpuVaFn>(out_buf, kResGetGpuVirtualAddress)(out_buf);

    auto run_kernel = [&](const char* name, const uint32_t consts[4], UINT gx, UINT gy, UINT gz,
                          const std::vector<uint32_t>& inputs, std::vector<uint32_t>& outputs) -> bool {
        const std::string path = dir + "/" + name + ".xs.cso";
        const std::vector<uint8_t> raw = read_file_bytes(path);
        const std::vector<uint8_t> stripped = strip_dxil_chunks(raw);
        CHECK(!stripped.empty(), "corpus[%s]: loaded and stripped DXIL (%zu -> %zu bytes)", name, raw.size(),
              stripped.size());
        if (stripped.empty()) return false;

        std::memset(in_ptr, 0, kBufBytes);
        std::memcpy(in_ptr, inputs.data(), inputs.size() * 4);

        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = static_cast<ID3D12RootSignature*>(root);
        desc.CS = {stripped.data(), stripped.size()};
        void* pso = nullptr;
        const HRESULT pso_hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(
            dev, &desc, 0, nullptr, __uuidof(ID3D12PipelineState), &pso);
        CHECK(pso_hr == S_OK && pso, "corpus[%s]: CreateComputePipelineStateX hr=0x%08lx", name,
              static_cast<unsigned long>(pso_hr));
        if (!pso) return false;

        slot<ResetAllocFn>(allocator, 8)(allocator);   // CommandAllocator::Reset = slot 8
        slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
        slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, out_buf, 0, zero_buf, 0, kBufBytes);
        transition(list, out_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root);
        slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
        slot<SetRootConstsFn>(list, kListSetComputeRoot32BitConstants)(list, 0, 4, consts, 0);
        slot<SetRootVaFn>(list, kListSetComputeRootShaderResourceView)(list, 1, in_va);
        slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 2, out_va);
        slot<DispatchFn>(list, kListDispatch)(list, gx, gy, gz);
        uav_barrier(list, out_buf);
        transition(list, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb_buf, 0, out_buf, 0, kBufBytes);
        transition(list, out_buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);

        const bool ok = execute_and_wait(queue, list, fence, fence_val);
        CHECK(ok, "corpus[%s]: GPU execution completed", name);
        slot<ReleaseFn>(pso, kRelease)(pso);
        if (!ok) return false;

        void* rb_raw = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kBufBytes)};
        slot<MapFn>(rb_buf, kResMap)(rb_buf, 0, &all, &rb_raw);
        const auto* rb = static_cast<const uint32_t*>(rb_raw);
        outputs.assign(rb, rb + kElems);
        return true;
    };

    std::vector<uint32_t> in128(128);
    for (uint32_t i = 0; i < 128; ++i) in128[i] = i + 1;
    std::vector<uint32_t> out;

    // 1. fill
    {
        const uint32_t c[4] = {0, 0, 0, 0};
        if (run_kernel("fill", c, 2, 1, 1, in128, out)) {
            UINT wrong = 0;
            for (uint32_t i = 0; i < 128; ++i) {
                const uint32_t v = i * 0x9e3779b1u;
                const uint32_t want = (v ^ (v >> 15)) + 0x01234567u;
                if (out[i] != want) ++wrong;
            }
            CHECK(wrong == 0, "corpus[fill]: all 128 outputs exact (%u wrong)", wrong);
        }
    }
    // 2. groupid (2x2 groups of 8x8 -> 256 threads, c0 = 2)
    {
        const uint32_t c[4] = {2, 0, 0, 0};
        if (run_kernel("groupid", c, 2, 2, 1, in128, out)) {
            UINT wrong = 0;
            for (uint32_t gy = 0; gy < 2; ++gy) {
                for (uint32_t gx = 0; gx < 2; ++gx) {
                    for (uint32_t ly = 0; ly < 8; ++ly) {
                        for (uint32_t lx = 0; lx < 8; ++lx) {
                            const uint32_t gi = ly * 8 + lx;
                            const uint32_t idx = (gy * 2 + gx) * 64 + gi;
                            const uint32_t tx = gx * 8 + lx;
                            const uint32_t ty = gy * 8 + ly;
                            const uint32_t want = (lx << 24) | (ly << 16) | (tx << 8) | ty;
                            if (out[idx] != want) ++wrong;
                        }
                    }
                }
            }
            CHECK(wrong == 0, "corpus[groupid]: all 256 outputs exact (%u wrong)", wrong);
        }
    }
    // 3. floatmath
    {
        const float scale = 0.25f;
        uint32_t scale_bits = 0;
        std::memcpy(&scale_bits, &scale, 4);
        const uint32_t c[4] = {scale_bits, 0, 0, 0};
        if (run_kernel("floatmath", c, 2, 1, 1, in128, out)) {
            UINT wrong = 0;
            for (uint32_t i = 0; i < 128; ++i) {
                const float f = static_cast<float>(in128[i]) * scale;
                const float g = f * 0.5f + 1.0f;
                const float h = std::sqrt(std::fabs(g)) + (1.0f / (g + 2.0f));
                uint32_t h_bits = 0;
                std::memcpy(&h_bits, &h, 4);
                const uint32_t floor_part = static_cast<uint32_t>(std::floor(h * 256.0f));
                const uint32_t got_h_bits = out[i] ^ floor_part;
                float got_h = 0.0f;
                std::memcpy(&got_h, &got_h_bits, 4);
                // Allow 2 ULP on rcp/sqrt approximation across GPUs.
                if (std::fabs(got_h - h) > 1e-5f) ++wrong;
            }
            if (wrong) {
                std::fprintf(stderr, "  corpus[floatmath] sample out[0..3]=0x%08x 0x%08x 0x%08x 0x%08x\n", out[0], out[1],
                             out[2], out[3]);
            }
            CHECK(wrong == 0, "corpus[floatmath]: all 128 outputs within float tolerance (%u wrong)", wrong);
        }
    }
    // 4. branch
    {
        const uint32_t c[4] = {0, 0, 0, 0};
        if (run_kernel("branch", c, 2, 1, 1, in128, out)) {
            UINT wrong = 0;
            for (uint32_t i = 0; i < 128; ++i) {
                const uint32_t x = in128[i];
                const uint32_t want = (x & 1u) ? (x * 3u + 1u) : (x >> 1);
                if (out[i] != want) ++wrong;
            }
            if (wrong) {
                std::fprintf(stderr, "  corpus[branch] sample out[0..3]=%u %u %u %u\n", out[0], out[1], out[2], out[3]);
            }
            CHECK(wrong == 0, "corpus[branch]: all 128 outputs exact (%u wrong)", wrong);
        }
    }
    // 5. loop
    {
        const uint32_t c[4] = {15, 7, 200, 0};
        if (run_kernel("loop", c, 2, 1, 1, in128, out)) {
            UINT wrong = 0;
            for (uint32_t i = 0; i < 128; ++i) {
                const uint32_t n = in128[i] % (c[0] + 1u);
                uint32_t acc = 0;
                for (uint32_t k = 0; k < n; ++k) {
                    acc += k * c[1];
                    if (acc > c[2]) break;
                }
                if (out[i] != acc) ++wrong;
            }
            CHECK(wrong == 0, "corpus[loop]: all 128 outputs exact (%u wrong)", wrong);
        }
    }
    // 6. lds (2 groups of 64 -> per-group sum)
    {
        const uint32_t c[4] = {0, 0, 0, 0};
        if (run_kernel("lds", c, 2, 1, 1, in128, out)) {
            uint32_t sum0 = 0, sum1 = 0;
            for (uint32_t i = 0; i < 64; ++i) sum0 += in128[i];
            for (uint32_t i = 64; i < 128; ++i) sum1 += in128[i];
            CHECK(out[0] == sum0 && out[1] == sum1, "corpus[lds]: group sums exact (got %u, %u; want %u, %u)", out[0],
                  out[1], sum0, sum1);
        }
    }
    // 7. atomic (2 groups of 64, input = 1..128)
    {
        const uint32_t c[4] = {0, 0, 0, 0};
        if (run_kernel("atomic", c, 2, 1, 1, in128, out)) {
            uint32_t total = 0;
            for (uint32_t x : in128) total += x;
            std::vector<uint32_t> befores(out.begin() + 2, out.begin() + 2 + 128);
            std::sort(befores.begin(), befores.end());
            bool unique = true;
            for (size_t i = 1; i < befores.size(); ++i) {
                if (befores[i] == befores[i - 1]) unique = false;
            }
            CHECK(out[0] == total && out[1] == 128 && unique && befores.front() == 0,
                  "corpus[atomic]: sum=%u (want %u) max=%u (want 128) unique_before=%d min_before=%u", out[0], total,
                  out[1], unique ? 1 : 0, befores.front());
        }
    }
    // 8. wave (2 groups of 64 -> 64-lane wave sum, prefix, readlanefirst, odd ballot count)
    {
        const uint32_t c[4] = {0, 0, 0, 0};
        if (run_kernel("wave", c, 2, 1, 1, in128, out)) {
            UINT wrong = 0;
            for (uint32_t g = 0; g < 2; ++g) {
                uint32_t wsum = 0, odd = 0;
                for (uint32_t l = 0; l < 64; ++l) {
                    wsum += in128[g * 64 + l];
                    if (in128[g * 64 + l] & 1u) ++odd;
                }
                const uint32_t first = in128[g * 64];
                uint32_t pref = 0;
                for (uint32_t l = 0; l < 64; ++l) {
                    const uint32_t tid = g * 64 + l;
                    const uint32_t got_sum = out[tid * 4 + 0];
                    const uint32_t got_pref = out[tid * 4 + 1];
                    const uint32_t got_first = out[tid * 4 + 2];
                    const uint32_t got_cnt = out[tid * 4 + 3];
                    if (got_sum != wsum || got_pref != pref || got_first != first || got_cnt != odd) {
                        if (wrong < 4) {
                            std::fprintf(stderr,
                                         "  corpus[wave] tid=%u: got (%u,%u,%u,%u) want (%u,%u,%u,%u)\n", tid,
                                         got_sum, got_pref, got_first, got_cnt, wsum, pref, first, odd);
                        }
                        ++wrong;
                    }
                    pref += in128[tid];
                }
            }
            CHECK(wrong == 0, "corpus[wave]: all 128 lanes exact across Wave64-on-Wave32 (%u wrong)", wrong);
        }
    }

    for (void* obj : {rb_buf, out_buf, zero_buf, in_buf, root}) slot<ReleaseFn>(obj, kRelease)(obj);
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-compute-cache-%lu-%lu", temp,
                  static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long>(GetTickCount()));
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");
    SetEnvironmentVariableA("BX_SHADER_CACHE", cache);
    SetEnvironmentVariableA("BX_NULL_RENDER", nullptr);

    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_compute: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_compute: %s\n",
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

    // Root signature 1: RootConstants(4, b0), RootUAV(u0).
    void* root1 = nullptr;
    {
        D3D12_ROOT_PARAMETER p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[0].Constants = {0, 0, 4};
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[1].Descriptor = {0, 0};
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = 2;
        d.Desc_1_0.pParameters = p;
        ID3DBlob* b = nullptr;
        hr = serialize(&d, &b, nullptr);
        if (SUCCEEDED(hr) && b) {
            hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, b->GetBufferPointer(), b->GetBufferSize(),
                                                                  __uuidof(ID3D12RootSignature), &root1);
            b->Release();
        }
        CHECK(hr == S_OK && root1, "CreateRootSignature(root consts + UAV) hr=0x%08lx", static_cast<unsigned long>(hr));
    }

    // Root signature 2: DescriptorTable(UAV(u0, 1)).
    void* root2 = nullptr;
    {
        D3D12_DESCRIPTOR_RANGE r{};
        r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        r.NumDescriptors = 1;
        r.BaseShaderRegister = 0;
        r.RegisterSpace = 0;
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p.DescriptorTable = {1, &r};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = 1;
        d.Desc_1_0.pParameters = &p;
        ID3DBlob* b = nullptr;
        hr = serialize(&d, &b, nullptr);
        if (SUCCEEDED(hr) && b) {
            hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, b->GetBufferPointer(), b->GetBufferSize(),
                                                                  __uuidof(ID3D12RootSignature), &root2);
            b->Release();
        }
        CHECK(hr == S_OK && root2, "CreateRootSignature(UAV table) hr=0x%08lx", static_cast<unsigned long>(hr));
    }

    // Root signature 3: RootUAV(u0).
    void* root3 = nullptr;
    {
        D3D12_ROOT_PARAMETER p{};
        p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p.Descriptor = {0, 0};
        p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{};
        d.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        d.Desc_1_0.NumParameters = 1;
        d.Desc_1_0.pParameters = &p;
        ID3DBlob* b = nullptr;
        hr = serialize(&d, &b, nullptr);
        if (SUCCEEDED(hr) && b) {
            hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, b->GetBufferPointer(), b->GetBufferSize(),
                                                                  __uuidof(ID3D12RootSignature), &root3);
            b->Release();
        }
        CHECK(hr == S_OK && root3, "CreateRootSignature(single root UAV) hr=0x%08lx", static_cast<unsigned long>(hr));
    }

    // Pipelines
    const std::vector<uint8_t> cs1 = compute_container(kRootComputeCs, sizeof(kRootComputeCs) / 4, 64, 1, 1);
    const std::vector<uint8_t> cs2 = compute_container(kTableTexCs, sizeof(kTableTexCs) / 4, 8, 8, 1);
    const std::vector<uint8_t> cs3 = compute_container(kLdsAtomicWaveCs, sizeof(kLdsAtomicWaveCs) / 4, 64, 1, 1);
    const std::vector<uint8_t> cs_bad = compute_container(kUntranslatableCs, sizeof(kUntranslatableCs) / 4, 64, 1, 1);

    void* pso1 = nullptr;
    void* pso1_cached = nullptr;
    void* pso2 = nullptr;
    void* pso3 = nullptr;
    void* pso_bad = nullptr;
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = static_cast<ID3D12RootSignature*>(root1);
        d.CS = {cs1.data(), cs1.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso1);
        CHECK(hr == S_OK && pso1, "CreateComputePipelineStateX(root compute) hr=0x%08lx", static_cast<unsigned long>(hr));
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso1_cached);
        CHECK(hr == S_OK && pso1_cached, "CreateComputePipelineStateX(cached) hr=0x%08lx",
              static_cast<unsigned long>(hr));

        d.CS = {cs_bad.data(), cs_bad.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso_bad);
        CHECK(hr == S_OK && pso_bad, "CreateComputePipelineStateX(untranslatable) hr=0x%08lx",
              static_cast<unsigned long>(hr));
    }
    {
        // Case 4 via CreatePipelineState (CS stream subobject)
        Stream s;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, static_cast<ID3D12RootSignature*>(root2));
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS, D3D12_SHADER_BYTECODE{cs2.data(), cs2.size()});
        const D3D12_PIPELINE_STATE_STREAM_DESC sd{s.bytes.size(), s.bytes.data()};
        hr = slot<CreateStreamFn>(dev, kDevCreatePipelineState)(dev, &sd, __uuidof(ID3D12PipelineState), &pso2);
        CHECK(hr == S_OK && pso2, "CreatePipelineState(CS stream) hr=0x%08lx", static_cast<unsigned long>(hr));
    }
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = static_cast<ID3D12RootSignature*>(root3);
        d.CS = {cs3.data(), cs3.size()};
        hr = slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                          __uuidof(ID3D12PipelineState), &pso3);
        CHECK(hr == S_OK && pso3, "CreateComputePipelineStateX(LDS+atomic+wave) hr=0x%08lx",
              static_cast<unsigned long>(hr));
    }
    if (!root1 || !root2 || !root3 || !pso1 || !pso1_cached || !pso2 || !pso3 || !pso_bad) return 1;

    // The harness can select the first shader and root-signature key from a timing-only run.
    // Both copies must be ready while the fixture has yet to record any dispatch.
    if (GetEnvironmentVariableA("BX_TEST_COMPUTE_PREWARM", nullptr, 0)) {
        const bool prewarm_root = GetEnvironmentVariableA("BX_TEST_COMPUTE_PREWARM_ROOT", nullptr, 0) != 0;
        const size_t expected_jobs = prewarm_root ? 3 : 2;
        const ULONGLONG deadline = GetTickCount64() + 5000;
        std::string mine;
        do {
            const std::string current = read_log();
            mine = current.substr(before.size() <= current.size() ? before.size() : 0);
            if (count_of(mine, "phase=ready") >= 2 && (!prewarm_root || count_of(mine, "phase=failed") >= 1)) break;
            Sleep(10);
        } while (GetTickCount64() < deadline);
        CHECK(count_of(mine, "phase=ready") == 2 && count_of(mine, "phase=prewarm_begin") == expected_jobs &&
                  count_of(mine, "phase=failed") == (prewarm_root ? 1u : 0u) &&
                  count_of(mine, "phase=first_dispatch") == 0,
              "only the selected shader's two pipelines are ready before dispatch");
        CHECK(count_of(mine, "phase=dxc_begin") == 1 && count_of(mine, "phase=dxil_cache_hit") == 1,
              "the two concurrent prewarms compile the shared shader only once");
    }

    // Resources for Cases 1-5
    constexpr UINT64 kBufBytes = 1024;
    void* buf1 = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kBufBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    void* rb1 = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                            D3D12_RESOURCE_STATE_COPY_DEST);
    void* buf3 = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kBufBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_COPY_DEST);
    void* zero3 = make_buffer(dev, D3D12_HEAP_TYPE_UPLOAD, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ);
    void* rb3 = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                            D3D12_RESOURCE_STATE_COPY_DEST);
    void* zero3_ptr = nullptr;
    slot<MapFn>(zero3, kResMap)(zero3, 0, nullptr, &zero3_ptr);
    std::memset(zero3_ptr, 0, kBufBytes);

    constexpr UINT kTexSize = 16;
    constexpr UINT kRowPitch = 256; // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
    D3D12_HEAP_PROPERTIES default_hp{};
    default_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = kTexSize;
    tex_desc.Height = kTexSize;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc.SampleDesc.Count = 1;
    tex_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* tex2 = nullptr;
    slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &default_hp, D3D12_HEAP_FLAG_NONE, &tex_desc,
                                                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                              __uuidof(ID3D12Resource), &tex2);
    void* rb2 = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, static_cast<UINT64>(kRowPitch) * kTexSize,
                            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = 8;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* heap = nullptr;
    slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &hd, __uuidof(ID3D12DescriptorHeap), &heap);
    CHECK(buf1 && rb1 && buf3 && zero3 && rb3 && tex2 && rb2 && heap, "resources and UAV heap created");
    if (!buf1 || !rb1 || !buf3 || !zero3 || !rb3 || !tex2 || !rb2 || !heap) return 1;

    // Create UAV at slot 0, CopyDescriptorsSimple -> slot 3, title memcpy -> slot 2.
    const D3D12_CPU_DESCRIPTOR_HANDLE heap_start = slot<HeapStartFn>(heap, kHeapGetCpuStart)(heap);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
    uav_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    slot<CreateUavFn>(dev, kDevCreateUnorderedAccessView)(dev, tex2, nullptr, &uav_desc, heap_start);
    slot<CopySimpleFn>(dev, kDevCopyDescriptorsSimple)(dev, 1, {heap_start.ptr + 3 * 32}, heap_start,
                                                       D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    std::memcpy(reinterpret_cast<void*>(heap_start.ptr + 2 * 32),
                reinterpret_cast<const void*>(heap_start.ptr + 3 * 32), 32);
    const D3D12_GPU_DESCRIPTOR_HANDLE uav_table{heap_start.ptr + 2 * 32};

    const D3D12_GPU_VIRTUAL_ADDRESS buf1_va = slot<GetGpuVaFn>(buf1, kResGetGpuVirtualAddress)(buf1);
    const D3D12_GPU_VIRTUAL_ADDRESS buf3_va = slot<GetGpuVaFn>(buf3, kResGetGpuVirtualAddress)(buf3);

    // Record Cases 1, 2, 3, 4, 5, 6 in one command list.
    // Case 1: Dispatch(2, 1, 1) with scale=7, bias=11 -> 128 dwords.
    const uint32_t c_dispatch[4] = {7, 11, 0, 0};
    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root1);
    slot<SetRootConstsFn>(list, kListSetComputeRoot32BitConstants)(list, 0, 4, c_dispatch, 0);
    slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 1, buf1_va);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso1);
    slot<DispatchFn>(list, kListDispatch)(list, 2, 1, 1);
    uav_barrier(list, buf1);

    // Case 2 & 3: pso1_cached (hits disk cache) + DispatchX(192, 1, 1, USE_THREAD_DIMENSIONS=0x20) -> 3 groups.
    const uint32_t c_dispatch_x[4] = {13, 5, 0, 0};
    slot<SetRootConstsFn>(list, kListSetComputeRoot32BitConstants)(list, 0, 4, c_dispatch_x, 0);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso1_cached);
    slot<DispatchXFn>(list, kListDispatchX)(list, 192, 1, 1, 0x20);
    uav_barrier(list, buf1);

    // Case 6: untranslatable compute shader — skipped safely.
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso_bad);
    slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);

    // Case 4: descriptor-table RWTexture2D UAV via CreatePipelineState(CS stream).
    void* heaps[] = {heap};
    slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps);
    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root2);
    slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, uav_table);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso2);
    slot<DispatchFn>(list, kListDispatch)(list, 2, 2, 1);
    uav_barrier(list, tex2);

    // Case 5: LDS + cross-half Wave64 readlane + buffer_atomic_add(glc).
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, buf3, 0, zero3, 0, kBufBytes);
    transition(list, buf3, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root3);
    slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 0, buf3_va);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pso3);
    slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
    uav_barrier(list, buf3);

    // Copy all outputs to readback buffers.
    transition(list, buf1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb1, 0, buf1, 0, kBufBytes);
    transition(list, buf3, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb3, 0, buf3, 0, kBufBytes);
    transition(list, tex2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = static_cast<ID3D12Resource*>(rb2);
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kTexSize, kTexSize, 1, kRowPitch};
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = static_cast<ID3D12Resource*>(tex2);
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
    }

    UINT64 fence_val = 0;
    CHECK(execute_and_wait(queue, list, fence, fence_val), "synthetic compute GPU work completed");

    // Verify Cases 1-3: buf1 has 192 dwords = tid * 13 + 5 (overwritten by DispatchX(192,1,1,0x20)).
    {
        void* raw = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kBufBytes)};
        CHECK(slot<MapFn>(rb1, kResMap)(rb1, 0, &all, &raw) == S_OK && raw, "rb1 Map");
        const auto* data = static_cast<const uint32_t*>(raw);
        UINT wrong = 0;
        if (data) {
            for (uint32_t i = 0; i < 192; ++i) {
                if (data[i] != i * 13u + 5u) ++wrong;
            }
        }
        CHECK(data && wrong == 0, "Root UAV + DispatchX(USE_THREAD_DIMENSIONS) wrote 192 exact dwords (%u wrong)",
              wrong);
    }

    // Verify Case 4: 16x16 RWTexture2D gradient.
    {
        void* raw = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kRowPitch) * kTexSize};
        CHECK(slot<MapFn>(rb2, kResMap)(rb2, 0, &all, &raw) == S_OK && raw, "rb2 Map");
        const auto* pixels = static_cast<const uint8_t*>(raw);
        UINT wrong = 0;
        if (pixels) {
            for (UINT y = 0; y < kTexSize; ++y) {
                for (UINT x = 0; x < kTexSize; ++x) {
                    const uint8_t* p = pixels + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
                    const int wr = static_cast<int>(static_cast<float>(x) / 16.0f * 255.0f + 0.5f);
                    const int wg = static_cast<int>(static_cast<float>(y) / 16.0f * 255.0f + 0.5f);
                    if (std::abs(p[0] - wr) > 2 || std::abs(p[1] - wg) > 2 || std::abs(p[2] - 128) > 2 ||
                        p[3] < 253) {
                        if (wrong < 4) {
                            std::fprintf(stderr, "  tex(%u,%u): got (%d,%d,%d,%d) want (%d,%d,128,255)\n", x, y, p[0],
                                         p[1], p[2], p[3], wr, wg);
                        }
                        ++wrong;
                    }
                }
            }
        }
        CHECK(pixels && wrong == 0, "Table RWTexture2D UAV image_store wrote 16x16 gradient (%u wrong)", wrong);
    }

    // Verify Case 5: LDS + Wave64 readlane(33) + buffer_atomic_add(glc).
    {
        void* raw = nullptr;
        const D3D12_RANGE all{0, static_cast<SIZE_T>(kBufBytes)};
        CHECK(slot<MapFn>(rb3, kResMap)(rb3, 0, &all, &raw) == S_OK && raw, "rb3 Map");
        const auto* data = static_cast<const uint32_t*>(raw);
        UINT lds_wrong = 0;
        bool atomic_perm_ok = false;
        if (data) {
            for (uint32_t i = 0; i < 64; ++i) {
                if (data[1 + i] != 293u - i) ++lds_wrong;
            }
            std::vector<uint32_t> olds(data + 65, data + 65 + 64);
            std::sort(olds.begin(), olds.end());
            atomic_perm_ok = (data[0] == 64u);
            for (uint32_t i = 0; i < 64; ++i) {
                if (olds[i] != i) atomic_perm_ok = false;
            }
        }
        CHECK(data && lds_wrong == 0, "LDS + Wave64 readlane(33) wrote 64 exact dwords (%u wrong)", lds_wrong);
        CHECK(data && atomic_perm_ok, "buffer_atomic_add(glc) sum=%u and returned permutation 0..63",
              data ? data[0] : 0u);
    }

    // Verify logs for synthetic cases.
    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "kept for translation at first draw") == 5,
              "five compute pipelines kept for translation (%zu)",
              count_of(mine, "kept for translation at first draw"));
        CHECK(mine.find("total=4, compiled=3, from cache=1") != std::string::npos,
              "three distinct compute shaders compiled and one served from disk cache");
        CHECK(count_of(mine, "ms (shaders from the disk cache)") == 1,
              "one compute shader came from disk cache (%zu)",
              count_of(mine, "ms (shaders from the disk cache)"));
        CHECK(count_of(mine, "is not dispatched") == 1 && mine.find("image_store") != std::string::npos,
              "untranslatable compute shader logged once (%zu)", count_of(mine, "is not dispatched"));
        CHECK(count_of(mine, "the host refused the translated compute pipeline") == 0,
              "host accepted all translated compute pipelines");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    // Optional Case 7: run all 8 xdxc corpus compute kernels (with DXIL stripped to ACCC-only).
    char corpus_dir[MAX_PATH] = {};
    const DWORD cn = GetEnvironmentVariableA("BX_CORPUS_DIR", corpus_dir, sizeof(corpus_dir));
    if (cn > 0 && cn < sizeof(corpus_dir)) {
        run_corpus_suite(dev, queue, allocator, list, fence, fence_val, serialize, corpus_dir);
    }

    // Case 8: image_load against a UAV-bound texture (resolved as SRV) + unbound table slot guard.
    {
        D3D12_DESCRIPTOR_RANGE r{};
        r.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        r.NumDescriptors = 1;
        r.BaseShaderRegister = 0;
        r.RegisterSpace = 0;
        D3D12_ROOT_PARAMETER p[2] = {};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[0].DescriptorTable = {1, &r};
        p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[1].Descriptor = {0, 0};
        p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rsd{};
        rsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        rsd.Desc_1_0.NumParameters = 2;
        rsd.Desc_1_0.pParameters = p;
        ID3DBlob* b = nullptr;
        void* root8 = nullptr;
        if (SUCCEEDED(serialize(&rsd, &b, nullptr)) && b) {
            slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, b->GetBufferPointer(), b->GetBufferSize(),
                                                             __uuidof(ID3D12RootSignature), &root8);
            b->Release();
        }
        const std::vector<uint8_t> cs8 = compute_container(kTexFromUavCs, sizeof(kTexFromUavCs) / 4, 8, 8, 1);
        void* pso8 = nullptr;
        if (root8) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
            d.pRootSignature = static_cast<ID3D12RootSignature*>(root8);
            d.CS = {cs8.data(), cs8.size()};
            slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(dev, &d, 0, nullptr,
                                                                         __uuidof(ID3D12PipelineState), &pso8);
        }
        CHECK(root8 && pso8, "CreateComputePipelineStateX(image_load on UAV texture)");
        if (root8 && pso8) {
            void* buf8 = make_buffer(dev, D3D12_HEAP_TYPE_DEFAULT, kBufBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     D3D12_RESOURCE_STATE_COPY_DEST);
            void* rb8 = make_buffer(dev, D3D12_HEAP_TYPE_READBACK, kBufBytes, D3D12_RESOURCE_FLAG_NONE,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
            const D3D12_GPU_VIRTUAL_ADDRESS buf8_va = slot<GetGpuVaFn>(buf8, kResGetGpuVirtualAddress)(buf8);

            // 8a. Unmarked descriptor slot 6 -> skipped cleanly without writing buf8.
            const std::string pre8 = read_log();
            slot<ResetAllocFn>(allocator, 8)(allocator);
            slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
            slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, buf8, 0, zero3, 0, kBufBytes);
            transition(list, buf8, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            transition(list, tex2, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            void* heaps8[] = {heap};
            slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps8);
            slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root8);
            slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, {heap_start.ptr + 6 * 32});
            slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 1, buf8_va);
            slot<SetObjectFn>(list, kListSetPipelineState)(list, pso8);
            slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
            transition(list, buf8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb8, 0, buf8, 0, kBufBytes);
            // Update the slot after recording. Its submitted state should still be visible
            // in the diagnostic even though the original dispatch was skipped.
            std::memcpy(reinterpret_cast<void*>(heap_start.ptr + 6 * 32),
                        reinterpret_cast<const void*>(uav_table.ptr), 32);
            CHECK(execute_and_wait(queue, list, fence, fence_val), "Case 8a unbound dispatch completed");

            void* raw8 = nullptr;
            const D3D12_RANGE all8{0, static_cast<SIZE_T>(kBufBytes)};
            slot<MapFn>(rb8, kResMap)(rb8, 0, &all8, &raw8);
            bool stayed_zero = raw8 != nullptr;
            for (size_t i = 0; stayed_zero && i < 64 * 4; ++i) {
                if (static_cast<const uint32_t*>(raw8)[i] != 0) stayed_zero = false;
            }
            CHECK(stayed_zero, "Case 8a: dispatch with unmarked descriptor slot was skipped");
            const std::string log8a = read_log();
            if (!log8a.empty()) {
                const std::string delta = log8a.substr(pre8.size() <= log8a.size() ? pre8.size() : 0);
                CHECK(delta.find("console_dispatch_unbound") != std::string::npos,
                      "Case 8a: console_dispatch_unbound logged");
                CHECK(delta.find("console_dispatch_binding_at_submit") != std::string::npos &&
                          delta.find("recorded=untracked submitted=UAV changed=yes") != std::string::npos,
                      "Case 8a: the rejected slot was observed changing before submission");
            }

            using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
            const D3D12_RANGE empty_range{0, 0};
            if (raw8) slot<UnmapFn>(rb8, 9)(rb8, 0, &empty_range);
            raw8 = nullptr;

            // 8b. UAV-marked slot (uav_table) -> resolved as SRV and reads Case 4's gradient.
            slot<ResetAllocFn>(allocator, 8)(allocator);
            slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
            transition(list, buf8, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps8);
            slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root8);
            slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, uav_table);
            slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 1, buf8_va);
            slot<SetObjectFn>(list, kListSetPipelineState)(list, pso8);
            slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
            uav_barrier(list, buf8);
            transition(list, buf8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb8, 0, buf8, 0, kBufBytes);
            CHECK(execute_and_wait(queue, list, fence, fence_val), "Case 8b UAV-as-SRV dispatch completed");

            slot<MapFn>(rb8, kResMap)(rb8, 0, &all8, &raw8);
            const auto* floats = static_cast<const float*>(raw8);
            UINT wrong8 = 0;
            if (floats) {
                for (UINT y = 0; y < 8; ++y) {
                    for (UINT x = 0; x < 8; ++x) {
                        const float* px = floats + (y * 8 + x) * 4;
                        const float wx = static_cast<float>(x) / 16.0f;
                        const float wy = static_cast<float>(y) / 16.0f;
                        if (std::fabs(px[0] - wx) > 0.02f || std::fabs(px[1] - wy) > 0.02f ||
                            std::fabs(px[2] - 0.5f) > 0.02f || std::fabs(px[3] - 1.0f) > 0.02f) {
                            ++wrong8;
                        }
                    }
                }
            }
            CHECK(floats && wrong8 == 0, "Case 8b: image_load read 8x8 texels from UAV-bound RWTexture2D (%u wrong)",
                  wrong8);

            if (raw8) slot<UnmapFn>(rb8, 9)(rb8, 0, &empty_range);
            raw8 = nullptr;

            // 8c. Copy an explicit null SRV through title memory. The dispatch must replace the
            // gradient left by 8b with zeros. Skipping it leaves that gradient intact.
            D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
            null_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            null_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            null_srv.Texture2D.MipLevels = 1;
            const auto null_source = heap_start.ptr + 7 * 32;
            const auto null_slot = heap_start.ptr + 6 * 32;
            slot<CreateSrvFn>(dev, kDevCreateShaderResourceView)(dev, nullptr, &null_srv, {null_source});
            std::memcpy(reinterpret_cast<void*>(null_slot), reinterpret_cast<const void*>(null_source), 32);

            slot<ResetAllocFn>(allocator, 8)(allocator);
            slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
            transition(list, buf8, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps8);
            slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root8);
            slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, {null_slot});
            slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 1, buf8_va);
            slot<SetObjectFn>(list, kListSetPipelineState)(list, pso8);
            slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
            uav_barrier(list, buf8);
            transition(list, buf8, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb8, 0, buf8, 0, kBufBytes);
            CHECK(execute_and_wait(queue, list, fence, fence_val), "Case 8c copied null SRV dispatch completed");
            slot<MapFn>(rb8, kResMap)(rb8, 0, &all8, &raw8);
            const auto* null_pixels = static_cast<const uint32_t*>(raw8);
            bool read_null = null_pixels != nullptr;
            for (size_t i = 0; read_null && i < 64 * 4; ++i) read_null = null_pixels[i] == 0;
            CHECK(read_null, "Case 8c: null texture reads replaced the previous output with zeros");
            if (raw8) slot<UnmapFn>(rb8, 9)(rb8, 0, &empty_range);

            slot<ReleaseFn>(rb8, kRelease)(rb8);
            slot<ReleaseFn>(buf8, kRelease)(buf8);
        }
        if (pso8) slot<ReleaseFn>(pso8, kRelease)(pso8);
        if (root8) slot<ReleaseFn>(root8, kRelease)(root8);
    }

    // Case 9: a table UAV of a depth-stencil texture. The console allows ALLOW_DEPTH_STENCIL with
    // ALLOW_UNORDERED_ACCESS; the host cannot make that view, and Metal ends the process on it, so
    // the shim gives the host a null view. The descriptor's console marker must resolve to the same
    // null view at a translated dispatch: before the fix it resolved to a view of the depth texture,
    // and the process ended at this dispatch (no PASS line).
    {
        D3D12_RESOURCE_DESC depth_desc = tex_desc;
        depth_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        void* depth9 = nullptr;
        const HRESULT hr9 = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
            dev, &default_hp, D3D12_HEAP_FLAG_NONE, &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
            __uuidof(ID3D12Resource), &depth9);
        if (hr9 == S_OK && depth9) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC depth_uav{};
            depth_uav.Format = DXGI_FORMAT_R32_FLOAT;
            depth_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            // Made at slot 4, carried to slot 5 by a title-side memcpy, as the title does.
            slot<CreateUavFn>(dev, kDevCreateUnorderedAccessView)(dev, depth9, nullptr, &depth_uav,
                                                                  {heap_start.ptr + 4 * 32});
            std::memcpy(reinterpret_cast<void*>(heap_start.ptr + 5 * 32),
                        reinterpret_cast<const void*>(heap_start.ptr + 4 * 32), 32);
            slot<ResetAllocFn>(allocator, 8)(allocator);
            slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
            void* heaps9[] = {heap};
            slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps9);
            slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root2);
            slot<SetTableFn>(list, kListSetComputeRootDescriptorTable)(list, 0, {heap_start.ptr + 5 * 32});
            slot<SetObjectFn>(list, kListSetPipelineState)(list, pso2);
            slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
            CHECK(execute_and_wait(queue, list, fence, fence_val),
                  "Case 9: a dispatch through a depth-stencil texture's UAV (a null view) completed");
            slot<ReleaseFn>(depth9, kRelease)(depth9);
        } else {
            // A host that refuses the resource cannot reach the view; say so instead of passing silently.
            std::printf("note: host refused a depth-stencil texture with unordered access (hr=0x%08lx); Case 9 did not run\n",
                        static_cast<unsigned long>(hr9));
        }
    }

    // Case 10: a console compute shader reads an inline constant rather than a resource.
    {
        const std::vector<uint8_t> cs = compute_container(kInlineDataCs, sizeof(kInlineDataCs) / 4, 1, 1, 1);
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = static_cast<ID3D12RootSignature*>(root1);
        desc.CS = {cs.data(), cs.size()};
        void* pso = nullptr;
        slot<CreateComputeXFn>(dev, kDevCreateComputePipelineStateX)(
            dev, &desc, 0, nullptr, __uuidof(ID3D12PipelineState), &pso);
        CHECK(pso, "Case 10: inline-data pipeline created");
        if (pso) {
            slot<ResetAllocFn>(allocator, 8)(allocator);
            slot<ResetListFn>(list, kListReset)(list, allocator, nullptr);
            transition(list, buf3, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            slot<SetObjectFn>(list, kListSetComputeRootSignature)(list, root1);
            slot<SetRootVaFn>(list, kListSetComputeRootUnorderedAccessView)(list, 1, buf3_va);
            slot<SetObjectFn>(list, kListSetPipelineState)(list, pso);
            slot<DispatchFn>(list, kListDispatch)(list, 1, 1, 1);
            uav_barrier(list, buf3);
            transition(list, buf3, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            slot<CopyBufferFn>(list, kListCopyBufferRegion)(list, rb3, 0, buf3, 0, sizeof(uint32_t));
            CHECK(execute_and_wait(queue, list, fence, fence_val), "Case 10: inline-data dispatch completed");
            void* raw = nullptr;
            const D3D12_RANGE read_word{0, sizeof(uint32_t)};
            slot<MapFn>(rb3, kResMap)(rb3, 0, &read_word, &raw);
            CHECK(raw && *static_cast<const uint32_t*>(raw) == 0x6a4b9d2fu,
                  "Case 10: the GPU returned the second inline constant");
            if (raw) {
                using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
                const D3D12_RANGE no_writes{0, 0};
                slot<UnmapFn>(rb3, 9)(rb3, 0, &no_writes);
            }
            slot<ReleaseFn>(pso, kRelease)(pso);
        }
    }

    for (void* obj :
         {heap, rb2, tex2, rb3, zero3, buf3, rb1, buf1, pso_bad, pso3, pso2, pso1_cached, pso1, root3, root2, root1,
          fence, list, allocator, queue, dev}) {
        slot<ReleaseFn>(obj, kRelease)(obj);
    }
    std::printf("%s: test_d3d12_console_compute (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
