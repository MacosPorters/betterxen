/*
 * Conformance test: a console mesh shader + pixel shader pipeline is translated at first use and
 * drawn by DispatchMeshX (#814).
 *
 * The mesh shader is a program of our own in GFX10.3 assembly (wave64), assembled with the public
 * LLVM assembler (llvm-mc -mcpu=gfx1030 -mattr=+wavefrontsize64), in the form the translator
 * models for console mesh shaders (docs/research/console-shader-abi.md, "Mesh stage"):
 *
 *   v_mbcnt_lo_u32_b32 v0, -1, 0 ; v_mbcnt_hi_u32_b32 v0, -1, v0     lane
 *   s_bfe_u32 s0, s3, 0x40018 ; s_lshl_b32 s0, s0, 6                  wave index (s3 bits 27:24) * 64
 *   v_add_nc_u32 v0, s0, v0                                           t = thread index in the group
 *   v_readfirstlane_b32 s1, v5 ; s_lshr_b32 s1, s1, 7                 g = group index
 *   thread 0:  s_mov_b32 m0, 0x2004 ; s_sendmsg 9                     GS_ALLOC_REQ: 4 vertices, 2 triangles
 *   t < 2:     exp prim v1 done, v1 = t == 0 ? (0, 1, 2) : (2, 1, 3)  indices in bits 8:0, 18:10, 28:20
 *   t < 4:     xi = t & 1, yi = t >> 1
 *              exp pos0 (-1 + 0.5 * (g + xi), 1 - 2 * yi, 0, 1) done
 *              exp param0 (xi, (g + 1) * 0.25, yi, 1)
 *   s_endpgm
 *
 * Its container's PSV0 part says [numthreads(128, 1, 1)], 128 vertices, 128 triangles (the shape of
 * every mesh shader of the target build). The pixel shader exports its interpolated parameter 0 as
 * the colour (the pixel shader of test_d3d12_console_pipeline_first_draw).
 *
 * So group g draws a quad over the column x in [32 g, 32 g + 32) of a 128 x 128 target (four
 * columns for four groups), and at pixel centre (x, y) of column g:
 *   red   = (x - 32 g + 0.5) / 32        (xi goes from 0 at the column's left edge to 1 at its right)
 *   green = (g + 1) / 4                  (the same at every vertex of the group)
 *   blue  = (y + 0.5) / 128              (yi goes from 0 at the top to 1 at the bottom)
 *   alpha = 1
 * These values come from the program and the rasterization rules, not from the translator.
 *
 * With BX_TEST_MESH_TYPED_BUFFERS set, the mesh shader takes green from an R8G8B8A8_UNORM
 * buffer at table entry 1 and the pixel shader takes alpha from an R32_FLOAT buffer at entry 0.
 * The red and blue interpolants still follow the same formula. This tests that two different
 * formats are bound to the correct slots during a linked draw. The four-column output
 * is then passed to PresentX and the framebuffer dump is checked against the same image.
 *
 * Checked, through an Xbox-layout device with BX_CONSOLE_SHADERS=1:
 *   1. CreatePipelineState succeeds for the console MS + PS stream (refused without translation);
 *   2. DispatchMeshX(4, 0, 0, 0) (Xbox command list slot 100) draws the four columns;
 *   3. DispatchMesh(2, 1, 1) (slot 129) draws the first two columns and nothing else;
 *   4. DispatchMeshX with an indirect-arguments address draws nothing and logs that it is not
 *      implemented, instead of guessing a group count;
 *   5. the log: the pipeline is kept for translation once and translated, no "is not drawn", no
 *      host refusal.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 16 CreateRootSignature, 20 CreateRenderTargetView,
 * 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX, 73 CreateCommandListX,
 * 86 CreatePipelineState; resource 8 Map; descriptor heap 9 GetCPUDescriptorHandleForHeapStart;
 * command list 9 Close, 16 CopyTextureRegion, 21 RSSetViewports, 22 RSSetScissorRects,
 * 25 SetPipelineState, 26 ResourceBarrier, 34 SetGraphicsRootSignature, 50 OMSetRenderTargets,
 * 52 ClearRenderTargetView, 100 DispatchMeshX, 129 DispatchMesh; queue 10 ExecuteCommandLists,
 * 16 Signal; fence 9 SetEventOnCompletion.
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
constexpr int kDevCreateCommandQueueX = 48, kDevCreatePlacedRawSrvX = 70, kDevCreateCommandListX = 73;
constexpr int kDevCreatePipelineState = 86;
constexpr int kResMap = 8, kHeapGetCpuStart = 9, kHeapGetGpuStart = 10;
constexpr int kListClose = 9, kListCopyTextureRegion = 16, kListRSSetViewports = 21, kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetGraphicsRootSignature = 34, kListSetGraphicsRootDescriptorTable = 36;
constexpr int kListOMSetRenderTargets = 50, kListClearRenderTargetView = 52;
constexpr int kListDispatchMeshX = 100, kListDispatchMesh = 129;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kQueuePresentX = 32, kFenceSetEventOnCompletion = 9;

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
/* s_mov_b32 m0, s2 ; v_interp_p1/p2 v2..v4, attr0.x/y/z ; v_mov_b32 v5, 1.0 ;
 * exp mrt0, v2, v3, v4, v5 done vm ; s_endpgm */
const uint32_t kPs[] = {0xbefc0302, 0xc8080000, 0xc8090001, 0xc80c0100, 0xc80d0101, 0xc8100200,
                        0xc8110201, 0x7e0a02f2, 0xf800180f, 0x05040302, 0xbf810000};

/* s_mov_b32 s18, table; s_mov_b32 s19, 0; s_load_dwordx4 s[20:23], s[18:19], offset;
 * v_mov_b32 v20, 0; s_waitcnt lgkmcnt(0); buffer_load_format_x v21, v20, s[20:23], 0 idxen;
 * s_waitcnt vmcnt(0). Assembled with llvm-mc, like the stages above. */
std::vector<uint32_t> typed_stage(const uint32_t* program, size_t count, bool mesh) {
    std::vector<uint32_t> words = {mesh ? 0xbe920310u : 0xbe920308u, 0xbe930380, 0xf4080509,
                                   mesh ? 0xfa000020u : 0xfa000000u, 0x7e280280, 0xbf8cc07f,
                                   0xe0002000, 0x80051514, 0xbf8c3f70};
    words.insert(words.end(), program, program + count);
    // Read v21 as the green source of exp param0 (mesh) or alpha of exp mrt0 (pixel).
    words[words.size() - (mesh ? 3 : 2)] = mesh ? 0x08031502 : 0x15040302;
    return words;
}

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                        \
    do {                                                                                        \
        ++g_checks;                                                                             \
        if (!(cond)) {                                                                          \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "FAIL: test_d3d12_console_mesh_pipeline:%d: ", __LINE__);      \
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

struct PlaneParameters {
    UINT64 Token;
    UINT ResourceCount;
    void** ppResources;
    D3D12_RECT* pSrcViewRects;
    void* pDestPlacementBase;
    UINT ColorSpace;
    UINT ScaleFilter;
    UINT ExtendedDescCount;
    void* pExtendedDescs;
    UINT Flags;
};
static_assert(sizeof(PlaneParameters) == 72);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const PlaneParameters*, const void*);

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
using CreateRawSrvXFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, const void*, D3D12_CPU_DESCRIPTOR_HANDLE);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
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
using ClearFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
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

/* Compares a read-back R8G8B8A8 image with the expected one: the first `groups` columns drawn as
 * the file comment says, the rest the clear colour (0, 0, 0, 0). Every pixel is checked. Returns
 * how many are wrong and prints the first few. */
void write_typed_descriptors(void* dev, void* staging, void* heap, uint8_t* memory,
                             D3D12_RESOURCE_DESC view) {
    constexpr size_t bytes = 32, stride = 256;
    const float alpha = 0.75f;
    std::memcpy(memory, &alpha, sizeof(alpha));
    memory[stride] = 128;
    view.Width = stride;
    const auto from = slot<HeapStartFn>(staging, kHeapGetCpuStart)(staging);
    const auto to = slot<HeapStartFn>(heap, kHeapGetCpuStart)(heap);
    constexpr DXGI_FORMAT formats[] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM};
    for (size_t entry = 0; entry < 2; ++entry) {
        struct {
            D3D12_SHADER_RESOURCE_VIEW_DESC pc;
            uint64_t location;
        } raw{};
        static_assert(sizeof(raw) == 48);
        raw.pc.Format = formats[entry];
        raw.pc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw.pc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw.pc.Buffer.NumElements = 1;
        raw.location = reinterpret_cast<uint64_t>(memory + entry * stride);
        slot<CreateRawSrvXFn>(dev, kDevCreatePlacedRawSrvX)(dev, &view, &raw, from);
        std::memcpy(reinterpret_cast<void*>(to.ptr + entry * bytes), reinterpret_cast<const void*>(from.ptr), bytes);
    }
}

unsigned wrong_pixels(const uint8_t* pixels, UINT groups, const char* what, bool typed) {
    unsigned wrong = 0;
    for (UINT y = 0; y < kSize; ++y) {
        for (UINT x = 0; x < kSize; ++x) {
            const uint8_t* p = pixels + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
            const UINT g = x / kColumn;
            int want[4] = {0, 0, 0, 0};
            if (g < groups) {
                const float red = (static_cast<float>(x - g * kColumn) + 0.5f) / kColumn;
                const float green = static_cast<float>(g + 1) / 4.0f;
                const float blue = (static_cast<float>(y) + 0.5f) / kSize;
                want[0] = static_cast<int>(red * 255.0f + 0.5f);
                want[1] = typed ? 128 : static_cast<int>(green * 255.0f + 0.5f);
                want[2] = static_cast<int>(blue * 255.0f + 0.5f);
                want[3] = typed ? 191 : 255;
            }
            bool ok = true;
            for (int c = 0; c < 4; ++c) ok = ok && std::abs(p[c] - want[c]) <= 3;
            if (!ok) {
                if (wrong < 4) {
                    std::fprintf(stderr, "  %s: pixel (%u, %u) = %d %d %d %d, want %d %d %d %d\n", what, x, y, p[0], p[1], p[2],
                                 p[3], want[0], want[1], want[2], want[3]);
                }
                ++wrong;
            }
        }
    }
    return wrong;
}

LRESULT CALLBACK present_window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    return DefWindowProcW(window, message, w, l);
}

void check_presented_mesh(void* queue, void* target, const char* cache) {
    char folder[MAX_PATH] = {};
    const int written = std::snprintf(folder, sizeof(folder), "%s-present", cache);
    CHECK(written > 0 && written < static_cast<int>(sizeof(folder)) && CreateDirectoryA(folder, nullptr),
          "create mesh framebuffer dump directory");
    if (written <= 0 || written >= static_cast<int>(sizeof(folder))) return;
    SetEnvironmentVariableA("BX_PRESENT_DUMP", folder);
    SetEnvironmentVariableA("BX_PRESENT_DUMP_FROM", "1");
    SetEnvironmentVariableA("BX_PRESENT_DUMP_EVERY", "1");

    WNDCLASSW klass{};
    klass.lpfnWndProc = present_window_proc;
    klass.hInstance = GetModuleHandleW(nullptr);
    klass.lpszClassName = L"bx_console_mesh_pipeline";
    RegisterClassW(&klass);
    const HWND window = CreateWindowExW(0, klass.lpszClassName, L"BetterXen mesh conformance", WS_OVERLAPPEDWINDOW,
                                       0, 0, 200, 200, nullptr, nullptr, klass.hInstance, nullptr);
    CHECK(window, "create a window for the mesh conformance frame");
    if (!window) return;
    ShowWindow(window, SW_SHOWNOACTIVATE);
    PlaneParameters plane{};
    plane.ResourceCount = 1;
    plane.ppResources = &target;
    CHECK(slot<PresentFn>(queue, kQueuePresentX)(queue, 1, &plane, nullptr) == S_OK, "PresentX(mesh target)");

    char path[MAX_PATH + 32];
    std::snprintf(path, sizeof(path), "%s\\frame_000001.bmp", folder);
    // The diagnostic BMP samples one source pixel per 4x4 block. Its rows run bottom to top.
    constexpr UINT width = kSize / 4;
    constexpr size_t bmp_header = 54, row_bytes = width * 3;
    uint8_t image[bmp_header + width * row_bytes]{};
    size_t size = 0;
    if (FILE* file = std::fopen(path, "rb")) {
        size = std::fread(image, 1, sizeof(image), file);
        std::fclose(file);
    }
    const bool valid = size == sizeof(image) && image[0] == 'B' && image[1] == 'M' && image[10] == bmp_header &&
                       image[18] == width && image[22] == width && image[28] == 24;
    CHECK(valid, "read the %ux%u mesh framebuffer dump at %s", width, width, path);
    if (valid) {
        unsigned wrong = 0;
        for (UINT y = 0; y < width; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const uint8_t* p = &image[bmp_header + (width - 1 - y) * row_bytes + x * 3];
                const int red = static_cast<int>(((x * 4) % kColumn + 0.5f) * 255.0f / kColumn + 0.5f);
                const int blue = static_cast<int>((y * 4 + 0.5f) * 255.0f / kSize + 0.5f);
                wrong += std::abs(p[2] - red) > 3 || std::abs(p[1] - 128) > 3 || std::abs(p[0] - blue) > 3;
            }
        }
        CHECK(wrong == 0, "%u of %u presented pixels differ from the mesh output", wrong, width * width);
        if (wrong == 0) std::printf("Mesh framebuffer dump: %s\n", path);
    }
    DestroyWindow(window);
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

    const bool typed = GetEnvironmentVariableA("BX_TEST_MESH_TYPED_BUFFERS", nullptr, 0) != 0;
    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_console_mesh_pipeline: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: test_d3d12_console_mesh_pipeline: %s\n",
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

    // Typed input mode uses one table with two SRVs. The baseline shaders read no resources.
    const D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    if (typed) {
        root_desc.Desc_1_0.NumParameters = 1;
        root_desc.Desc_1_0.pParameters = &param;
    }
    ID3DBlob* root_blob = nullptr;
    hr = serialize(&root_desc, &root_blob, nullptr);
    void* root = nullptr;
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                              __uuidof(ID3D12RootSignature), &root);
        root_blob->Release();
    }
    CHECK(hr == S_OK && root, "CreateRootSignature hr=0x%08lx", static_cast<unsigned long>(hr));

    const auto typed_ms = typed ? typed_stage(kMs, sizeof(kMs) / 4, true) : std::vector<uint32_t>{};
    const auto typed_ps = typed ? typed_stage(kPs, sizeof(kPs) / 4, false) : std::vector<uint32_t>{};
    const auto ms = typed ? console_container(typed_ms.data(), typed_ms.size(), 8, true)
                          : console_container(kMs, sizeof(kMs) / 4, 8, true);
    const auto ps = typed ? console_container(typed_ps.data(), typed_ps.size(), 1, false)
                          : console_container(kPs, sizeof(kPs) / 4, 1, false);
    void* pipeline = nullptr;
    {
        Stream s;
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, static_cast<ID3D12RootSignature*>(root));
        s.add(kXboxSubobjectMS, D3D12_SHADER_BYTECODE{ms.data(), ms.size()});
        s.add(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE{ps.data(), ps.size()});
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
    }
    CHECK(hr == S_OK && pipeline, "CreatePipelineState(console MS + PS) hr=0x%08lx", static_cast<unsigned long>(hr));

    // Three targets: DispatchMeshX of four groups, DispatchMesh of two, DispatchMeshX indirect.
    D3D12_HEAP_PROPERTIES default_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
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
    buffer_desc.Width = static_cast<UINT64>(kRowPitch) * kSize;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    constexpr int kTargets = 3;
    void* targets[kTargets] = {};
    void* readbacks[kTargets] = {};
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    for (int i = 0; i < kTargets; ++i) {
        hr = committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                       __uuidof(ID3D12Resource), &targets[i]);
        CHECK(hr == S_OK && targets[i], "render target %d hr=0x%08lx", i, static_cast<unsigned long>(hr));
        hr = committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                       __uuidof(ID3D12Resource), &readbacks[i]);
        CHECK(hr == S_OK && readbacks[i], "readback buffer %d hr=0x%08lx", i, static_cast<unsigned long>(hr));
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
    heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_desc.NumDescriptors = kTargets;
    void* rtv_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &heap_desc, __uuidof(ID3D12DescriptorHeap), &rtv_heap);
    CHECK(hr == S_OK && rtv_heap, "RTV heap hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!queue || !allocator || !list || !fence || !root || !pipeline || !rtv_heap || !targets[0] || !targets[1] || !targets[2] ||
        !readbacks[0] || !readbacks[1] || !readbacks[2]) {
        std::fprintf(stderr, "FAIL: test_d3d12_console_mesh_pipeline: setup\n");
        return 1;
    }
    // Console descriptor handles are addresses; an RTV descriptor is 112 bytes there.
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[kTargets];
    rtvs[0] = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);
    for (int i = 1; i < kTargets; ++i) rtvs[i].ptr = rtvs[0].ptr + 112 * static_cast<SIZE_T>(i);
    for (int i = 0; i < kTargets; ++i) slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, targets[i], nullptr, rtvs[i]);

    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kSize), static_cast<float>(kSize), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kSize), static_cast<LONG>(kSize)};
    const FLOAT clear[4] = {0, 0, 0, 0};
    slot<SetObjectFn>(list, kListSetGraphicsRootSignature)(list, root);
    void* staging = nullptr;
    void* bindings = nullptr;
    uint8_t* memory = nullptr;
    if (typed) {
        const auto create_heap = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap);
        const D3D12_DESCRIPTOR_HEAP_DESC cpu{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        const D3D12_DESCRIPTOR_HEAP_DESC gpu{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        create_heap(dev, &cpu, __uuidof(ID3D12DescriptorHeap), &staging);
        create_heap(dev, &gpu, __uuidof(ID3D12DescriptorHeap), &bindings);
        memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        CHECK(staging && bindings && memory, "typed descriptor heaps and backing memory");
        if (!staging || !bindings || !memory) return 1;
        write_typed_descriptors(dev, staging, bindings, memory, buffer_desc);
        slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, &bindings);
        const auto table = slot<GpuStartFn>(bindings, kHeapGetGpuStart)(bindings);
        slot<SetTableFn>(list, kListSetGraphicsRootDescriptorTable)(list, 0, table);
    }
    slot<ViewportsFn>(list, kListRSSetViewports)(list, 1, &viewport);
    slot<ScissorsFn>(list, kListRSSetScissorRects)(list, 1, &scissor);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pipeline);
    for (int i = 0; i < kTargets; ++i) {
        slot<SetTargetsFn>(list, kListOMSetRenderTargets)(list, 1, &rtvs[i], FALSE, nullptr);
        slot<ClearFn>(list, kListClearRenderTargetView)(list, rtvs[i], clear, 0, nullptr);
        if (i == 0) slot<DispatchMeshXFn>(list, kListDispatchMeshX)(list, 4, 0, 0, 0);
        if (i == 1) slot<DispatchMeshFn>(list, kListDispatchMesh)(list, 2, 1, 1);
        // An indirect-arguments address: the group count would be read by the GPU from there.
        if (i == 2) slot<DispatchMeshXFn>(list, kListDispatchMeshX)(list, 4, 0, 0x10000, 0);
    }
    for (int i = 0; i < kTargets; ++i) {
        D3D12_RESOURCE_BARRIER to_copy{};
        to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_copy.Transition.pResource = static_cast<ID3D12Resource*>(targets[i]);
        to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &to_copy);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = static_cast<ID3D12Resource*>(readbacks[i]);
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kSize, kSize, 1, kRowPitch};
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = static_cast<ID3D12Resource*>(targets[i]);
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
        if (typed && i == 0) {
            to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
            slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &to_copy);
        }
    }
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 20000) == WAIT_OBJECT_0, "GPU work completes");
    CloseHandle(done);

    const UINT drawn_groups[kTargets] = {4, 2, 0};
    const char* what[kTargets] = {"DispatchMeshX(4)", "DispatchMesh(2, 1, 1)", "DispatchMeshX(indirect)"};
    for (int i = 0; i < kTargets; ++i) {
        void* result = nullptr;
        hr = slot<MapFn>(readbacks[i], kResMap)(readbacks[i], 0, nullptr, &result);
        CHECK(hr == S_OK && result, "readback %d Map hr=0x%08lx", i, static_cast<unsigned long>(hr));
        if (!result) continue;
        const unsigned wrong = wrong_pixels(static_cast<const uint8_t*>(result), drawn_groups[i], what[i], typed);
        CHECK(wrong == 0, "%s: %u of %u pixels differ from the expected image (%u columns drawn)", what[i], wrong, kSize * kSize,
              drawn_groups[i]);
    }

    if (typed && g_failed == 0) check_presented_mesh(queue, targets[0], cache);

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(count_of(mine, "kept for translation at first draw") == 1, "the MS + PS pipeline is kept for translation (%zu)",
              count_of(mine, "kept for translation at first draw"));
        CHECK(count_of(mine, "pipeline ms_") >= 1 && count_of(mine, "ms (compiled)") == 1,
              "the mesh pipeline is translated and compiled once (%zu)", count_of(mine, "ms (compiled)"));
        CHECK(count_of(mine, "is not drawn") == 0, "no console pipeline is refused at its first draw");
        CHECK(count_of(mine, "the host refused the translated pipeline") == 0, "the host accepts the translated mesh pipeline");
        CHECK(count_of(mine, "DispatchMeshX(indirect arguments)") >= 1, "the indirect DispatchMeshX is logged as not implemented");
        CHECK(count_of(mine, "XboxGraphicsCommandList[100]::DispatchMeshX") == 0, "slot 100 is no longer a logging stub");
        if (typed) {
            CHECK(count_of(mine, "frames presented=1 last hr=0x00000000") == 1, "host swapchain presented the mesh frame");
        }
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    if (typed) {
        slot<ReleaseFn>(bindings, kRelease)(bindings);
        slot<ReleaseFn>(staging, kRelease)(staging);
        VirtualFree(memory, 0, MEM_RELEASE);
    }
    for (void* object : {rtv_heap, readbacks[2], readbacks[1], readbacks[0], targets[2], targets[1], targets[0], pipeline, root,
                         fence, list, allocator, queue, dev}) {
        slot<ReleaseFn>(object, kRelease)(object);
    }
    std::printf("%s: test_d3d12_console_mesh_pipeline (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS",
                g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
