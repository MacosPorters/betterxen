/*
 * Conformance test: every translated draw of a large submission reads its own constant buffer
 * (console_descriptors.cpp). Built twice:
 *
 *   test_d3d12_console_constant_ring      BX_UNIFIED_MEMORY=0 (set here): constant buffers are
 *                                         copied into the shim's upload ring at submission;
 *   test_d3d12_console_constant_in_place  unified title memory on: constant buffers at 256-byte-
 *                                         aligned addresses are read in place, nothing is copied.
 *                                         Skips on a host that cannot wrap memory in a buffer.
 *
 * Contract (authorized GDK documentation of constant buffer views; the public D3D12 contract for
 * the host side): a draw reads the constant buffer its descriptor names when it runs. Draws of
 * one submission do not share their constants unless they share the buffer. A constant buffer
 * view's location is 256-byte aligned (public D3D12 documentation,
 * D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT).
 *
 * The draws: 300 translated draws in one list, one submission. Draw i has its own 64 KiB constant
 * buffer in title memory (18.75 MiB in all, more than the 16 MiB the ring once held, which it
 * wrapped without a fence) and its own descriptor-table entry. The vertex shader is the one of
 * test_d3d12_console_pipeline_first_draw case 6 (position = (c0 * x, c1 * y + c3, 0, 1), colour
 * (z, w, 0) of the vertex): draw i's constants (1, 1/300, 0, 1 - (2i + 1)/300) put a full-width quad
 * on row i alone of a 64 x 300 target, in orange (z = 1, w = 0.5). A draw that reads another
 * draw's constants paints that draw's row and leaves its own in the clear colour (green). The
 * expectation is from the program, the constants and the rasterization rules.
 *
 * Checked:
 *   1. every row is orange at three columns (each draw drew where its own constants say);
 *   2. the title_copy_bytes record of the first submission: constant_copy is 300 * 64 KiB through
 *      the ring, and 0 in place;
 *   3. the ring variant: no refused copy in the upload ring, the second submission copies again and
 *      reuses the ring (it never grows to 8 buffers); the in-place variant: the shim says it
 *      reads constant buffers in place.
 *   4. the same list submitted again after the title changed the constants (odd draws move their
 *      quad off the target): even rows orange, odd rows the clear colour, so every draw of the
 *      second submission read the second submission's constants.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 14 CreateDescriptorHeap, 16 CreateRootSignature, 17 CreateConstantBufferView, 20 CreateRenderTargetView,
 * 27 CreateCommittedResource, 36 CreateFence, 44 CreatePlacedResourceX, 48 CreateCommandQueueX,
 * 73 CreateCommandListX, 86 CreatePipelineState; resource 8 Map, 11 GetGPUVirtualAddress;
 * descriptor heap 9 GetCPUDescriptorHandleForHeapStart; command list 9 Close, 12 DrawInstanced,
 * 16 CopyTextureRegion, 20 IASetPrimitiveTopology, 21 RSSetViewports, 22 RSSetScissorRects,
 * 25 SetPipelineState, 26 ResourceBarrier, 32 SetDescriptorHeaps, 34 SetGraphicsRootSignature,
 * 36 SetGraphicsRootDescriptorTable, 48 IASetVertexBuffers, 50 OMSetRenderTargets,
 * 52 ClearRenderTargetView; queue 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef BX_IN_PLACE
#define TEST_NAME "test_d3d12_console_constant_in_place"
#else
#define TEST_NAME "test_d3d12_console_constant_ring"
#endif

extern "C" {
__declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid, void** ppv);
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemMapPhysicalPages(PVOID, ULONG_PTR, PULONG_PTR);
}

#ifdef BX_IN_PLACE
// ID3D12Device13 (public DirectX headers; the toolchain's header stops at ID3D12Device10), for the
// host's own answer. At file scope on purpose: see the note in unified_memory.cpp.
static const GUID kIidDevice13 = {0x14eecffc, 0x4df8, 0x40f7, {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
struct TestHostDevice13 : ID3D12Device10 {
    virtual void STDMETHODCALLTYPE CreateSampler2(const void*, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;
    virtual void* STDMETHODCALLTYPE GetResourceAllocationInfo3(void*, UINT, UINT, const void*, const UINT32*, const DXGI_FORMAT* const*,
                                                               void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress1(const void* address, SIZE_T size, REFIID riid, void** heap) = 0;
};
#endif

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateDescriptorHeap = 14, kDevCreateRootSignature = 16;
constexpr int kDevCreateConstantBufferView = 17, kDevCreateRenderTargetView = 20, kDevCreateCommittedResource = 27;
constexpr int kDevCreateFence = 36, kDevCreatePlacedResourceX = 44, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kDevCreatePipelineState = 86;
constexpr int kResMap = 8, kResGetGpuVirtualAddress = 11, kHeapGetCpuStart = 9;
constexpr int kListClose = 9, kListDrawInstanced = 12, kListCopyTextureRegion = 16;
constexpr int kListIASetPrimitiveTopology = 20, kListRSSetViewports = 21, kListRSSetScissorRects = 22;
constexpr int kListSetPipelineState = 25, kListResourceBarrier = 26, kListSetDescriptorHeaps = 32;
constexpr int kListSetGraphicsRootSignature = 34, kListSetGraphicsRootDescriptorTable = 36;
constexpr int kListIASetVertexBuffers = 48, kListOMSetRenderTargets = 50, kListClearRenderTargetView = 52;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;

constexpr UINT kDraws = 300;
constexpr UINT kWidth = 64, kHeight = kDraws;
constexpr UINT kRowPitch = kWidth * 4;
constexpr UINT64 kConstantBytes = 64 * 1024;
constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;

/* s_swappc_b64 s[4:5], s[4:5] ; s_load_dwordx4 s[12:15], s[8:9] ; s_buffer_load_dwordx4 s[16:19], s[12:15] ;
 * v_mul_f32 v0, s16, v4 ; v_fma_f32 v1, s17, v5, s19 ; v_mov_b32 v2, 0 ; v_mov_b32 v3, 1.0 ;
 * exp pos0, v0, v1, v2, v3 done ; exp param0, v6, v7, v2, v3 ; s_endpgm
 * (test_d3d12_console_pipeline_first_draw's kTableVs) */
const uint32_t kTableVs[] = {0xbe842104, 0xf4080304, 0xfa000000, 0xbf8cc07f, 0xf4280406, 0xfa000000, 0xbf8cc07f, 0x10000810, 0xd54b0001,
                             0x004e0a11, 0x7e040280, 0x7e0602f2, 0xf80008cf, 0x03020100, 0xf800020f, 0x03020706, 0xbf810000};
/* s_mov_b32 m0, s2 ; v_interp_p1/p2 v2..v4, attr0.x/y/z ; v_mov_b32 v5, 1.0 ;
 * exp mrt0, v2, v3, v4, v5 done vm ; s_endpgm (the same test's kPs) */
const uint32_t kPs[] = {0xbefc0302, 0xc8080000, 0xc8090001, 0xc80c0100, 0xc80d0101, 0xc8100200,
                        0xc8110201, 0x7e0a02f2, 0xf800180f, 0x05040302, 0xbf810000};

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                              \
    do {                                                              \
        ++g_checks;                                                   \
        if (!(cond)) {                                                \
            ++g_failed;                                               \
            std::fprintf(stderr, "FAIL: " TEST_NAME ":%d: ", __LINE__); \
            std::fprintf(stderr, __VA_ARGS__);                        \
            std::fprintf(stderr, "\n");                               \
        }                                                             \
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
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using HeapStartFn = D3D12_CPU_DESCRIPTOR_HANDLE(STDMETHODCALLTYPE*)(void*);
using CreateRootFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
using CreateRtvFn = void(STDMETHODCALLTYPE*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateCbvFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using DrawFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, UINT, UINT);
using CopyTextureFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using TopologyFn = void(STDMETHODCALLTYPE*)(void*, D3D12_PRIMITIVE_TOPOLOGY);
using ViewportsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_VIEWPORT*);
using ScissorsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RECT*);
using SetObjectFn = void(STDMETHODCALLTYPE*)(void*, void*);
using BarrierFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using SetVbFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using SetTargetsFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                              const D3D12_CPU_DESCRIPTOR_HANDLE*);
using ClearFn = void(STDMETHODCALLTYPE*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*);
using SetHeapsFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using SetTableFn = void(STDMETHODCALLTYPE*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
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

/* A console-style container of one stage's code, as test_d3d12_console_pipeline_first_draw makes
 * it. `fspx_stage` is the FSPX stage number (1 pixel, 2 vertex). */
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

// The value of `key=` in the title_copy_bytes record for `submissions`, or -1 when there is none.
long long counter(const std::string& log, unsigned submissions, const char* key) {
    char needle[64];
    std::snprintf(needle, sizeof(needle), "submissions=%u ", submissions);
    size_t start = 0;
    while (start < log.size()) {
        size_t end = log.find('\n', start);
        if (end == std::string::npos) end = log.size();
        const std::string line = log.substr(start, end - start);
        if (line.find("\"event\":\"title_copy_bytes\"") != std::string::npos && line.find(needle) != std::string::npos) {
            const std::string k = std::string(" ") + key + "=";
            const size_t at = line.find(k);
            if (at == std::string::npos) return -1;
            return std::strtoll(line.c_str() + at + k.size(), nullptr, 10);
        }
        start = end + 1;
    }
    return -1;
}

#ifdef BX_IN_PLACE
// The host's own answer: a heap over a block of memory, a buffer on it, and that buffer mapped is
// that memory. No shim is involved.
bool host_wraps_memory() {
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = d3d12 ? reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")))
                        : nullptr;
    ID3D12Device* device = nullptr;
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        return false;
    }
    bool same = false;
    TestHostDevice13* device13 = nullptr;
    if (SUCCEEDED(device->QueryInterface(kIidDevice13, reinterpret_cast<void**>(&device13))) && device13) {
        void* memory = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ID3D12Heap* heap = nullptr;
        if (memory && SUCCEEDED(device13->OpenExistingHeapFromAddress1(memory, kPage, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap))) &&
            heap) {
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = kPage;
            desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            ID3D12Resource* buffer = nullptr;
            if (SUCCEEDED(device->CreatePlacedResource(heap, 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                       reinterpret_cast<void**>(&buffer))) &&
                buffer) {
                void* mapped = nullptr;
                same = SUCCEEDED(buffer->Map(0, nullptr, &mapped)) && mapped == memory;
                buffer->Release();
            }
            heap->Release();
        }
        if (memory) VirtualFree(memory, 0, MEM_RELEASE);
        device13->Release();
    }
    device->Release();
    return same;
}
#endif

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    char temp[MAX_PATH] = {};
    char cache[MAX_PATH + 64] = {};
    GetTempPathA(sizeof(temp), temp);
    std::snprintf(cache, sizeof(cache), "%sbx-shader-cache-%lu-%lu", temp, static_cast<unsigned long>(GetCurrentProcessId()),
                  static_cast<unsigned long>(GetTickCount()));
    SetEnvironmentVariableA("BX_CONSOLE_SHADERS", "1");
    SetEnvironmentVariableA("BX_SHADER_CACHE", cache);
#ifdef BX_IN_PLACE
    {
        char v[4] = {};
        if ((GetEnvironmentVariableA("BX_UNIFIED_MEMORY", v, sizeof(v)) == 1 && v[0] == '0') ||
            (GetEnvironmentVariableA("BX_UNIFIED_CONSTANTS", v, sizeof(v)) == 1 && v[0] == '0')) {
            std::printf("SKIP: " TEST_NAME ": BX_UNIFIED_MEMORY=0 or BX_UNIFIED_CONSTANTS=0 asks for copied constant buffers\n");
            return 77;
        }
    }
#else
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "0");   // the ring is what is tested here
#endif
    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: " TEST_NAME ": host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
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
        std::printf("SKIP: " TEST_NAME ": %s\n",
                    dxc ? "no root-signature serializer in this bottle" : "no dxcompiler.dll beside the shims (run with bx-cli run --gdk-libraries)");
        return 77;
    }
#ifdef BX_IN_PLACE
    if (!host_wraps_memory()) {
        std::printf("SKIP: " TEST_NAME ": this host cannot wrap memory in a buffer; constant buffers are copied\n");
        return 77;
    }
#endif

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                             &allocator);
    if (allocator) {
        slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    }
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);

    // A root signature with one descriptor table of one CBV, and the console pair that reads it.
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {1, &range};
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    root_desc.Desc_1_0.NumParameters = 1;
    root_desc.Desc_1_0.pParameters = &param;
    root_desc.Desc_1_0.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* root_blob = nullptr;
    hr = serialize(&root_desc, &root_blob, nullptr);
    void* root = nullptr;
    if (SUCCEEDED(hr) && root_blob) {
        hr = slot<CreateRootFn>(dev, kDevCreateRootSignature)(dev, 0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                                              __uuidof(ID3D12RootSignature), &root);
    }
    CHECK(hr == S_OK && root, "CreateRootSignature(one table) hr=0x%08lx", static_cast<unsigned long>(hr));
    const std::vector<uint8_t> vs = console_container(kTableVs, sizeof(kTableVs) / 4, 2);
    const std::vector<uint8_t> ps = console_container(kPs, sizeof(kPs) / 4, 1);
    const D3D12_INPUT_ELEMENT_DESC elements[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    void* pipeline = nullptr;
    {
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
    }
    CHECK(hr == S_OK && pipeline, "CreatePipelineState(console pair reading a table) hr=0x%08lx", static_cast<unsigned long>(hr));

    // The target, its readback buffer, the vertex buffer, the heaps.
    D3D12_HEAP_PROPERTIES default_heap{}, upload_heap{}, readback_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC target_desc{};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = kWidth;
    target_desc.Height = kHeight;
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
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    void* target = nullptr;
    void* readback = nullptr;
    void* vertices = nullptr;
    hr = committed(dev, &default_heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                   __uuidof(ID3D12Resource), &target);
    CHECK(hr == S_OK && target, "render target hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Width = static_cast<UINT64>(kRowPitch) * kHeight;
    hr = committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                   __uuidof(ID3D12Resource), &readback);
    CHECK(hr == S_OK && readback, "readback buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    buffer_desc.Width = 64 * 1024;
    hr = committed(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                   __uuidof(ID3D12Resource), &vertices);
    CHECK(hr == S_OK && vertices, "vertex buffer hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{};
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_heap_desc.NumDescriptors = 1;
    void* rtv_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &rtv_heap_desc, __uuidof(ID3D12DescriptorHeap), &rtv_heap);
    CHECK(hr == S_OK && rtv_heap, "RTV heap hr=0x%08lx", static_cast<unsigned long>(hr));
    D3D12_DESCRIPTOR_HEAP_DESC view_heap_desc{};
    view_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_heap_desc.NumDescriptors = kDraws;
    view_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    void* view_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateDescriptorHeap)(dev, &view_heap_desc, __uuidof(ID3D12DescriptorHeap), &view_heap);
    CHECK(hr == S_OK && view_heap, "CBV/SRV heap hr=0x%08lx", static_cast<unsigned long>(hr));

    // The constant buffers: kDraws physical 64 KiB pages mapped into one reservation, as a title
    // makes its memory, and a buffer placed over all of them (the title's resource).
    std::vector<ULONG_PTR> pages(kDraws);
    ULONG_PTR count = kDraws;
    const bool allocated = XMemAllocatePhysicalPages(0, &count, pages.data()) && count == kDraws;
    auto* base = static_cast<uint8_t*>(
        XMemVirtualAlloc(nullptr, kDraws * kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    const bool mapped_pages = allocated && base && XMemMapPhysicalPages(base, kDraws, pages.data()) == base;
    CHECK(mapped_pages, "%u physical pages mapped into a reservation", kDraws);
    void* constants = nullptr;
    if (mapped_pages) {
        buffer_desc.Width = kDraws * kConstantBytes;
        hr = slot<CreatePlacedXFn>(dev, kDevCreatePlacedResourceX)(dev, reinterpret_cast<uintptr_t>(base), &buffer_desc,
                                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource),
                                                                   &constants);
        CHECK(hr == S_OK && constants, "CreatePlacedResourceX over the constant buffers hr=0x%08lx", static_cast<unsigned long>(hr));
    }
    if (!queue || !allocator || !list || !fence || !root || !pipeline || !target || !readback || !vertices || !rtv_heap || !view_heap ||
        !constants) {
        std::fprintf(stderr, "FAIL: " TEST_NAME ": setup\n");
        return 1;
    }

    // A full-target quad of (x, y, z, w) vertices with z = 1, w = 0.5: orange.
    const float quad[] = {-1, 1, 1, 0.5f, 1, 1, 1, 0.5f, -1, -1, 1, 0.5f, -1, -1, 1, 0.5f, 1, 1, 1, 0.5f, 1, -1, 1, 0.5f};
    void* vb_mapped = nullptr;
    hr = slot<MapFn>(vertices, kResMap)(vertices, 0, nullptr, &vb_mapped);
    CHECK(hr == S_OK && vb_mapped, "vertex buffer Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!vb_mapped) return 1;
    std::memcpy(vb_mapped, quad, sizeof(quad));
    const D3D12_VERTEX_BUFFER_VIEW vbv{slot<GetGpuVaFn>(vertices, kResGetGpuVirtualAddress)(vertices), sizeof(quad), 16};

    // Draw i's constants at the start of its 64 KiB (the rest is filler), and its view in entry i.
    const D3D12_GPU_VIRTUAL_ADDRESS constants_va = slot<GetGpuVaFn>(constants, kResGetGpuVirtualAddress)(constants);
    CHECK(constants_va == reinterpret_cast<uintptr_t>(base), "the placed buffer reports the title's address");
    const D3D12_CPU_DESCRIPTOR_HANDLE view_start = slot<HeapStartFn>(view_heap, kHeapGetCpuStart)(view_heap);
    for (UINT i = 0; i < kDraws; ++i) {
        uint8_t* at = base + static_cast<size_t>(i) * kConstantBytes;
        std::memset(at, 0x3F, kConstantBytes);
        const float c[4] = {1.0f, 1.0f / kHeight, 0.0f, 1.0f - (2.0f * static_cast<float>(i) + 1.0f) / kHeight};
        std::memcpy(at, c, sizeof(c));
        const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{constants_va + i * kConstantBytes, static_cast<UINT>(kConstantBytes)};
        slot<CreateCbvFn>(dev, kDevCreateConstantBufferView)(dev, &cbv, {view_start.ptr + 32 * static_cast<SIZE_T>(i)});
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = slot<HeapStartFn>(rtv_heap, kHeapGetCpuStart)(rtv_heap);
    slot<CreateRtvFn>(dev, kDevCreateRenderTargetView)(dev, target, nullptr, rtv);

    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(kWidth), static_cast<float>(kHeight), 0, 1};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(kWidth), static_cast<LONG>(kHeight)};
    const FLOAT green[4] = {0, 1, 0, 1};
    void* heaps[] = {view_heap};
    slot<SetHeapsFn>(list, kListSetDescriptorHeaps)(list, 1, heaps);
    slot<SetObjectFn>(list, kListSetGraphicsRootSignature)(list, root);
    slot<ViewportsFn>(list, kListRSSetViewports)(list, 1, &viewport);
    slot<ScissorsFn>(list, kListRSSetScissorRects)(list, 1, &scissor);
    slot<SetVbFn>(list, kListIASetVertexBuffers)(list, 0, 1, &vbv);
    slot<TopologyFn>(list, kListIASetPrimitiveTopology)(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    slot<SetTargetsFn>(list, kListOMSetRenderTargets)(list, 1, &rtv, FALSE, nullptr);
    slot<ClearFn>(list, kListClearRenderTargetView)(list, rtv, green, 0, nullptr);
    slot<SetObjectFn>(list, kListSetPipelineState)(list, pipeline);
    for (UINT i = 0; i < kDraws; ++i) {
        slot<SetTableFn>(list, kListSetGraphicsRootDescriptorTable)(list, 0, {view_start.ptr + 32 * static_cast<UINT64>(i)});
        slot<DrawFn>(list, kListDrawInstanced)(list, 6, 1, 0, 0);
    }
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
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, kWidth, kHeight, 1, kRowPitch};
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = static_cast<ID3D12Resource*>(target);
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    slot<CopyTextureFn>(list, kListCopyTextureRegion)(list, &dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_BARRIER back = to_copy;   // the state the list starts from, so it can run again (case 4)
    back.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    back.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    slot<BarrierFn>(list, kListResourceBarrier)(list, 1, &back);
    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "list Close");

    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1) == S_OK, "queue Signal");
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done) == S_OK, "fence event");
    CHECK(WaitForSingleObject(done, 30000) == WAIT_OBJECT_0, "GPU work completes");
    CloseHandle(done);

    // 1. Every row orange, at three columns.
    void* result = nullptr;
    hr = slot<MapFn>(readback, kResMap)(readback, 0, nullptr, &result);
    CHECK(hr == S_OK && result, "readback Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!result) return 1;
    const uint8_t* pixels = static_cast<const uint8_t*>(result);
    unsigned wrong_rows = 0, first_wrong = kDraws, last_wrong = 0;
    for (UINT y = 0; y < kHeight; ++y) {
        bool row_ok = true;
        for (UINT x : {1u, kWidth / 2, kWidth - 2}) {
            const uint8_t* q = pixels + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(x) * 4;
            row_ok = row_ok && q[0] > 250 && std::abs(q[1] - 128) <= 3 && q[2] < 5;
        }
        if (!row_ok) {
            if (wrong_rows < 3) {
                const uint8_t* q = pixels + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(kWidth / 2) * 4;
                std::fprintf(stderr, "  row %u: r=%d g=%d b=%d at its centre, want 255 128 0\n", y, q[0], q[1], q[2]);
            }
            ++wrong_rows;
            if (y < first_wrong) first_wrong = y;
            last_wrong = y;
        }
    }
    CHECK(wrong_rows == 0, "each of %u draws paints the row its own constants name: %u row(s) are not orange (rows %u..%u)", kDraws,
          wrong_rows, first_wrong, last_wrong);

    // 4. The same list again, after the title changed the constants: odd draws now put their quad
    // below the target. Even rows orange, odd rows the clear colour; a draw that read the first
    // submission's constants (a ring buffer reused too early, or a stale copy) paints an odd row.
    for (UINT i = 1; i < kDraws; i += 2) {
        float* c = reinterpret_cast<float*>(base + static_cast<size_t>(i) * kConstantBytes);
        c[3] = -4.0f;
    }
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    CHECK(slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 2) == S_OK, "second queue Signal");
    done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 2, done) == S_OK, "second fence event");
    CHECK(WaitForSingleObject(done, 30000) == WAIT_OBJECT_0, "the second submission completes");
    CloseHandle(done);
    // Map again: with BX_UNIFIED_MEMORY=0 the readback buffer's title memory is filled at Map.
    hr = slot<MapFn>(readback, kResMap)(readback, 0, nullptr, &result);
    CHECK(hr == S_OK && result, "second readback Map hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!result) return 1;
    pixels = static_cast<const uint8_t*>(result);
    unsigned wrong_second = 0;
    for (UINT y = 0; y < kHeight; ++y) {
        const uint8_t* q = pixels + static_cast<size_t>(y) * kRowPitch + static_cast<size_t>(kWidth / 2) * 4;
        const bool orange = q[0] > 250 && std::abs(q[1] - 128) <= 3 && q[2] < 5;
        const bool clear = q[0] < 5 && q[1] > 250 && q[2] < 5;
        if ((y % 2 == 0) ? !orange : !clear) {
            if (wrong_second < 3) std::fprintf(stderr, "  second submission, row %u: r=%d g=%d b=%d\n", y, q[0], q[1], q[2]);
            ++wrong_second;
        }
    }
    CHECK(wrong_second == 0, "the second submission reads its own constants: %u row(s) wrong", wrong_second);

    // 2, 3. The log.
    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        const long long copied = counter(mine, 1, "constant_copy");
#ifdef BX_IN_PLACE
        CHECK(copied == 0, "constant buffers at aligned addresses in unified memory are not copied (constant_copy=%lld)", copied);
        CHECK(mine.find("are read in place") != std::string::npos, "the shim says it reads constant buffers in place");
#else
        CHECK(copied == static_cast<long long>(kDraws * kConstantBytes), "the ring copied every constant buffer (constant_copy=%lld, want %llu)",
              copied, static_cast<unsigned long long>(kDraws * kConstantBytes));
        CHECK(mine.find("a copy of") == std::string::npos || mine.find("is not made") == std::string::npos, "the upload ring never refused a copy");
        const long long copied2 = counter(mine, 2, "constant_copy");
        CHECK(copied2 == 2 * static_cast<long long>(kDraws * kConstantBytes), "the second submission copied every constant buffer again (%lld)",
              copied2);
        // 300 x 64 KiB is five 4 MiB buffers; the second submission reuses them once the first
        // has finished, so the ring never reaches eight.
        CHECK(mine.find("grew to 8 buffers") == std::string::npos, "the second submission reuses the ring's buffers");
#endif
        CHECK(mine.find("the host refused the translated pipeline") == std::string::npos, "the host accepts the translated pipeline");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {constants, view_heap, rtv_heap, vertices, readback, target, pipeline, root, fence, list, allocator, queue, dev}) {
        slot<ReleaseFn>(object, kRelease)(object);
    }
    std::printf("%s: " TEST_NAME " (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed, g_checks);
    return g_failed ? 1 : 0;
}
