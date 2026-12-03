/*
 * Conformance test: a committed buffer is its XMemAlloc memory where the host can wrap it (#782).
 *
 * Contract (the console's memory model; authorized GDK documentation, "Direct3D 12 XMemAlloc
 * object types"): the console runtime allocates a committed resource's memory through XMemAlloc,
 * and CPU and GPU share it. Map returns that memory, which is also the resource's GPU virtual
 * address; what the CPU writes there at any time is what later GPU work reads, and what the GPU
 * writes there is what the CPU reads, with no Map or Unmap in between.
 *
 * d3d12_xs gives each committed resource that memory (committed.cpp) but, before this change,
 * also a separate host buffer, kept in step by copies: a buffer the title kept mapped was copied
 * before every submission up to 16 MiB and never above, and GPU writes reached title memory only
 * through a Map's read range. With BX_UNIFIED_MEMORY=1 on a host that can wrap memory in a buffer
 * (found here independently of the shim, by asking the host itself), the buffer must be that
 * memory.
 *
 * The program makes three committed buffers: W (UPLOAD, 32 MiB, mapped once and kept mapped),
 * D (DEFAULT, 1 MiB, mapped once and kept mapped) and R (READBACK, 64 KiB). Expected, from the
 * program alone:
 *   1. W's Map returns W's GPU virtual address;
 *   2. bytes written at W + 20 MiB, and later bytes written at W + 200 after a submission, are what
 *      GPU copies out of W read;
 *   3. a GPU copy into D at 512 KiB shows in D's memory with no further Map;
 *   4. a fourth buffer X (UPLOAD, 64 KiB) released by the title: its memory is not freed while its
 *      host buffer may still be in use, and is freed (once) after kFlush = 70 later submissions,
 *      more than the shim's 64-submission margin (`committed_unified_freed`, naming X's address);
 *      a fifth buffer Y made after that, written and copied by the GPU, reads back exactly;
 *   5. the shim logs each of the five buffers as shared (`committed_unified ... total=5`), none as
 *      copied, and no mapped-buffer sync (there is nothing to copy).
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 27 CreateCommittedResource, 36 CreateFence, 48 CreateCommandQueueX, 73 CreateCommandListX;
 * resource 8 Map, 9 Unmap, 11 GetGPUVirtualAddress; command list 9 Close, 10 Reset,
 * 15 CopyBufferRegion; queue 10 ExecuteCommandLists, 16 Signal; fence 9 SetEventOnCompletion.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

// ID3D12Device13 (public DirectX headers; the toolchain's header stops at ID3D12Device10), for the
// host's own answer. At file scope on purpose: see the note in unified_memory.cpp.
static const GUID kIidDevice13 = {0x14eecffc, 0x4df8, 0x40f7, {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
struct TestHostDevice13 : ID3D12Device10 {
    virtual void STDMETHODCALLTYPE CreateSampler2(const void*, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;
    virtual void* STDMETHODCALLTYPE GetResourceAllocationInfo3(void*, UINT, UINT, const void*, const UINT32*, const DXGI_FORMAT* const*,
                                                               void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress1(const void* address, SIZE_T size, REFIID riid, void** heap) = 0;
};

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8, kResUnmap = 9, kResGetGpuVirtualAddress = 11;
constexpr int kListClose = 9, kListReset = 10, kListCopyBufferRegion = 15;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT64 kBig = 32ull << 20, kDefault = 1ull << 20, kSmall = 64 * 1024, kPage = 4096;
constexpr UINT64 kAt20 = 20ull << 20, kAt512 = 512 * 1024;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::fprintf(stderr, "FAIL: test_d3d12_committed_unified:%d: ", __LINE__);      \
            std::fprintf(stderr, __VA_ARGS__);                                              \
            std::fprintf(stderr, "\n");                                                     \
        }                                                                                   \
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
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                                      D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using UnmapFn = void(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*);
using GetVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, void*, UINT64, void*, UINT64, UINT64);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

D3D12_RESOURCE_DESC buffer_desc(UINT64 width) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = width;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

uint8_t pattern(UINT64 i, unsigned seed) { return static_cast<uint8_t>(i * 37 + seed * 11 + (i >> 9) * 7 + 5); }
void fill(uint8_t* at, UINT64 n, unsigned seed) {
    for (UINT64 i = 0; i < n; ++i) at[i] = pattern(i, seed);
}
UINT64 wrong(const uint8_t* at, UINT64 n, unsigned seed) {
    UINT64 count = 0;
    for (UINT64 i = 0; i < n; ++i) count += at[i] != pattern(i, seed);
    return count;
}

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
        void* memory = VirtualAlloc(nullptr, kSmall, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ID3D12Heap* heap = nullptr;
        if (memory && SUCCEEDED(device13->OpenExistingHeapFromAddress1(memory, kSmall, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap))) &&
            heap) {
            ID3D12Resource* buffer = nullptr;
            const D3D12_RESOURCE_DESC desc = buffer_desc(kSmall);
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

struct Gpu {
    void* dev = nullptr;
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    void* fence = nullptr;
    UINT64 value = 0;

    void copy(void* dst, UINT64 dst_offset, void* src, UINT64 src_offset, UINT64 bytes) {
        slot<CopyRegionFn>(list, kListCopyBufferRegion)(list, dst, dst_offset, src, src_offset, bytes);
    }
    bool run() {
        if (slot<CloseFn>(list, kListClose)(list) != S_OK) return false;
        void* lists[] = {list};
        slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
        if (slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, ++value) != S_OK) return false;
        HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const bool waited = slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, value, done) == S_OK &&
                            WaitForSingleObject(done, 10000) == WAIT_OBJECT_0;
        CloseHandle(done);
        return waited && slot<ResetFn>(list, kListReset)(list, allocator, nullptr) == S_OK;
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

// The highest value after `key` on lines of `event`, or -1.
long long highest(const std::string& text, const char* event, const char* key) {
    long long best = -1;
    const std::string quoted = std::string("\"") + event + "\"";
    for (size_t pos = text.find(quoted); pos != std::string::npos; pos = text.find(quoted, pos + 1)) {
        const size_t eol = text.find('\n', pos);
        const std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        const size_t k = line.find(key);
        if (k == std::string::npos) continue;
        const long long v = std::strtoll(line.c_str() + k + std::strlen(key), nullptr, 10);
        if (v > best) best = v;
    }
    return best;
}

} // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "1");
    SetEnvironmentVariableA("BX_PLACED_LOG_EVERY", "1");   // every shared buffer and sync is logged
    const std::string before = read_log();
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    Gpu g;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &g.dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_committed_unified: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && g.dev, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!g.dev) return 1;
    if (!host_wraps_memory()) {
        std::printf("SKIP: test_d3d12_committed_unified: this host cannot wrap memory in a buffer "
                    "(ID3D12Device13::OpenExistingHeapFromAddress1 with a size); committed buffers stay copies\n");
        return 77;
    }

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    slot<CreateQueueXFn>(g.dev, kDevCreateCommandQueueX)(g.dev, &qdesc, __uuidof(ID3D12CommandQueue), &g.queue);
    slot<CreateAllocatorFn>(g.dev, kDevCreateCommandAllocator)(g.dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                               &g.allocator);
    if (g.allocator) {
        slot<CreateListXFn>(g.dev, kDevCreateCommandListX)(g.dev, &ldesc, g.allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &g.list);
    }
    slot<CreateFenceFn>(g.dev, kDevCreateFence)(g.dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &g.fence);
    D3D12_HEAP_PROPERTIES upload_heap{}, default_heap{}, readback_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    auto committed = slot<CreateCommittedFn>(g.dev, kDevCreateCommittedResource);
    const D3D12_RESOURCE_DESC big = buffer_desc(kBig), def = buffer_desc(kDefault), small = buffer_desc(kSmall);
    void* w = nullptr;
    void* d = nullptr;
    void* r = nullptr;
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &big, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &w);
    committed(g.dev, &default_heap, D3D12_HEAP_FLAG_NONE, &def, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &d);
    committed(g.dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &small, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &r);
    if (!g.queue || !g.allocator || !g.list || !g.fence || !w || !d || !r) {
        std::fprintf(stderr, "FAIL: test_d3d12_committed_unified: setup\n");
        return 1;
    }
    const D3D12_RANGE nothing{0, 0};
    void* wp = nullptr;
    void* dp = nullptr;
    void* rp = nullptr;
    CHECK(slot<MapFn>(w, kResMap)(w, 0, &nothing, &wp) == S_OK && wp, "W Map");
    CHECK(slot<MapFn>(d, kResMap)(d, 0, &nothing, &dp) == S_OK && dp, "D Map");
    CHECK(slot<MapFn>(r, kResMap)(r, 0, &nothing, &rp) == S_OK && rp, "R Map");
    if (!wp || !dp || !rp) return 1;
    auto* const W = static_cast<uint8_t*>(wp);
    auto* const D = static_cast<uint8_t*>(dp);
    auto* const R = static_cast<uint8_t*>(rp);

    // 1. Map is the GPU virtual address.
    CHECK(slot<GetVaFn>(w, kResGetGpuVirtualAddress)(w) == reinterpret_cast<uintptr_t>(W), "W's Map returns its GPU virtual address");

    // 2. Written at 20 MiB, read by the GPU; then written at 200 after a submission, read again.
    fill(W + kAt20, kPage, 1);
    g.copy(r, 0, w, kAt20, kPage);
    CHECK(g.run(), "submission 1 completes");
    CHECK(wrong(R, kPage, 1) == 0, "the GPU reads what the title wrote at W + 20 MiB (%llu of 4096 bytes differ)",
          static_cast<unsigned long long>(wrong(R, kPage, 1)));
    fill(W + 200, 512, 2);
    g.copy(r, kPage, w, 200, 512);
    CHECK(g.run(), "submission 2 completes");
    CHECK(wrong(R + kPage, 512, 2) == 0, "the GPU reads what the title wrote at W + 200 after a submission (%llu of 512 bytes differ)",
          static_cast<unsigned long long>(wrong(R + kPage, 512, 2)));

    // 3. A GPU write into D shows in D's memory with no further Map.
    g.copy(d, kAt512, w, kAt20, kPage);
    CHECK(g.run(), "submission 3 completes");
    CHECK(wrong(D + kAt512, kPage, 1) == 0, "the GPU's write shows in D's memory at 512 KiB (%llu of 4096 bytes differ)",
          static_cast<unsigned long long>(wrong(D + kAt512, kPage, 1)));

    // 4. A shared committed buffer released, its memory freed later, and a new one made after that.
    const D3D12_RESOURCE_DESC small_desc = buffer_desc(kSmall);
    void* x = nullptr;
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &small_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource),
              &x);
    CHECK(x != nullptr, "X created");
    const unsigned long long x_va = x ? static_cast<unsigned long long>(slot<GetVaFn>(x, kResGetGpuVirtualAddress)(x)) : 0ull;
    char x_needle[64];
    std::snprintf(x_needle, sizeof(x_needle), "title_va=0x%llx)", x_va);
    if (x) slot<ReleaseFn>(x, kRelease)(x);
    CHECK(g.run(), "a submission after X's release completes");
    const std::string soon = read_log();
    CHECK(soon.find("\"committed_unified_freed\"") == std::string::npos, "X's memory is not freed right after its release");
    constexpr int kFlush = 70;
    bool flushed = true;
    for (int i = 0; i < kFlush; ++i) flushed = g.run() && flushed;
    CHECK(flushed, "%d further submissions complete", kFlush);
    const std::string later = read_log();
    const std::string tail = later.substr(soon.size() <= later.size() ? soon.size() : 0);
    size_t freed_lines = 0;
    for (size_t pos = tail.find("\"committed_unified_freed\""); pos != std::string::npos;
         pos = tail.find("\"committed_unified_freed\"", pos + 1)) {
        ++freed_lines;
    }
    CHECK(freed_lines == 1 && tail.find(x_needle) != std::string::npos,
          "X's memory is freed once, after its host buffer (%zu lines; looked for %s)", freed_lines, x_needle);
    void* y = nullptr;
    committed(g.dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &small_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource),
              &y);
    void* yp = nullptr;
    CHECK(y && slot<MapFn>(y, kResMap)(y, 0, &nothing, &yp) == S_OK && yp, "Y created and mapped after X's memory was freed");
    if (yp) {
        fill(static_cast<uint8_t*>(yp), kPage, 3);
        g.copy(r, 2 * kPage, y, 0, kPage);
        CHECK(g.run(), "the copy out of Y completes");
        CHECK(wrong(R + 2 * kPage, kPage, 3) == 0, "the GPU reads what the title wrote into Y (%llu of 4096 bytes differ)",
              static_cast<unsigned long long>(wrong(R + 2 * kPage, kPage, 3)));
        slot<UnmapFn>(y, kResUnmap)(y, 0, &nothing);
    }
    if (y) slot<ReleaseFn>(y, kRelease)(y);

    // 5. What the shim says it did.
    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(mine.find("the host can wrap title memory in a buffer") != std::string::npos, "the shim found the host able to wrap memory");
        const long long shared = highest(mine, "committed_unified", "total=");
        CHECK(shared == 5, "the five committed buffers are shared with the title (committed_unified total=%lld)", shared);
        CHECK(mine.find("is copied, not shared") == std::string::npos, "none of them fell back to a copy");
        CHECK(mine.find("\"title_memory_sync\"") == std::string::npos, "no mapped buffer copy is synced (nothing to copy)");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    for (void* object : {w, d, r}) slot<UnmapFn>(object, kResUnmap)(object, 0, &nothing);
    for (void* object : {w, d, r, g.fence, g.list, g.allocator, g.queue, g.dev}) slot<ReleaseFn>(object, kRelease)(object);
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_committed_unified (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_committed_unified (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
