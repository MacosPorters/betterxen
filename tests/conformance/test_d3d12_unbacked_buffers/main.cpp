/*
 * Conformance test: index and vertex bindings at a title address this layer cannot give a host
 * buffer must not reach the host Direct3D 12 implementation.
 *
 * Contract: on the console a GPU virtual address is the title's own address, so a title binds
 * index and vertex data that lives in plain title memory, with no Direct3D resource created for
 * it. BetterXen gives such memory a host buffer when it is bound (drawing from it is covered by
 * test_d3d12_title_memory_geometry). When it cannot, because the address is not readable memory,
 * the address must still not be passed through: it is not a host address, and D3DMetal
 * dereferences the buffer it fails to find (a null read inside IASetIndexBuffer). The binding is
 * then left empty (Direct3D 12 defines a null binding) and the call is logged as unimplemented.
 *
 * Checked here, recording into an Xbox-layout command list:
 *   - bindings inside a buffer BetterXen created, and in plain committed title memory: accepted,
 *     not logged;
 *   - bindings in reserved but uncommitted address space: left empty, each logged exactly once;
 *   - null bindings: unchanged, not logged;
 *   - the list still closes.
 * Before either fix the failure mode was the null read.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 27 CreateCommittedResource, 48 CreateCommandQueueX, 73 CreateCommandListX; resource 11
 * GetGPUVirtualAddress; graphics command list 9 Close, 47 IASetIndexBuffer, 48 IASetVertexBuffers.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(PVOID adapter, const void* params, REFIID riid,
                                                                      void** ppv);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommittedResource = 27, kDevCreateCommandQueueX = 48;
constexpr int kDevCreateCommandListX = 73;
constexpr int kResGetGpuVirtualAddress = 11;
constexpr int kListClose = 9, kListIASetIndexBuffer = 47, kListIASetVertexBuffers = 48;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            ++g_failed;                                                                   \
            std::fprintf(stderr, "FAIL: test_d3d12_unbacked_buffers:%d: ", __LINE__);     \
            std::fprintf(stderr, __VA_ARGS__);                                            \
            std::fprintf(stderr, "\n");                                                   \
        }                                                                                 \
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
using GetGpuVaFn = D3D12_GPU_VIRTUAL_ADDRESS(STDMETHODCALLTYPE*)(void*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using SetIndexFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_INDEX_BUFFER_VIEW*);
using SetVertexFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);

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

// bx_log_emit writes one object per line, with the event immediately before the detail:
// "event":"unimpl_api","detail":"<dll>!<symbol>". A stub_caller line repeats the symbol and must not count.
size_t count_of(const std::string& text, const char* stub) {
    const std::string needle = std::string("\"event\":\"unimpl_api\",\"detail\":\"d3d12_xs.dll!") + stub + "\"";
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size())) ++n;
    return n;
}

constexpr const char* kIndexStub = "IASetIndexBuffer(title memory without a host buffer)";
constexpr const char* kVertexStub = "IASetVertexBuffers(title memory without a host buffer)";

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_unbacked_buffers: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocator = nullptr;
    void* list = nullptr;
    CHECK(slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue) == S_OK,
          "CreateCommandQueueX");
    CHECK(slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                    __uuidof(ID3D12CommandAllocator), &allocator) == S_OK,
          "CreateCommandAllocator");
    hr = slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                                          &list);
    CHECK(hr == S_OK && list, "CreateCommandListX hr=0x%08lx", static_cast<unsigned long>(hr));

    // A buffer BetterXen created: its GPU address is a title address with a host buffer behind it.
    D3D12_HEAP_PROPERTIES upload{};
    upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 64 * 1024;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* backed = nullptr;
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(dev, &upload, D3D12_HEAP_FLAG_NONE, &desc,
                                                                   D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                   __uuidof(ID3D12Resource), &backed);
    CHECK(hr == S_OK && backed, "CreateCommittedResource(64 KiB upload buffer) hr=0x%08lx", static_cast<unsigned long>(hr));

    // Plain title memory: no Direct3D resource was created for it.
    auto* plain = static_cast<unsigned char*>(VirtualAlloc(nullptr, 64 * 1024, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    CHECK(plain != nullptr, "VirtualAlloc(64 KiB)");
    // Address space that is reserved but not committed: there is nothing to copy from.
    auto* unreadable = static_cast<unsigned char*>(VirtualAlloc(nullptr, 64 * 1024, MEM_RESERVE, PAGE_NOACCESS));
    CHECK(unreadable != nullptr, "VirtualAlloc(64 KiB, reserve only)");
    if (!queue || !allocator || !list || !backed || !plain || !unreadable) {
        std::fprintf(stderr, "FAIL: test_d3d12_unbacked_buffers: setup\n");
        return 1;
    }
    const D3D12_GPU_VIRTUAL_ADDRESS backed_va = slot<GetGpuVaFn>(backed, kResGetGpuVirtualAddress)(backed);
    const auto plain_va = reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(plain);
    const auto unreadable_va = reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(unreadable);
    CHECK(backed_va != 0, "the committed buffer reports a GPU address");

    const std::string before = read_log();
    const size_t index_before = count_of(before, kIndexStub);
    const size_t vertex_before = count_of(before, kVertexStub);

    // 1. Bindings inside the buffer BetterXen created: translated, not logged.
    const D3D12_INDEX_BUFFER_VIEW backed_index{backed_va + 256, 4096, DXGI_FORMAT_R16_UINT};
    slot<SetIndexFn>(list, kListIASetIndexBuffer)(list, &backed_index);
    const D3D12_VERTEX_BUFFER_VIEW backed_vertex{backed_va + 8192, 4096, 16};
    slot<SetVertexFn>(list, kListIASetVertexBuffers)(list, 0, 1, &backed_vertex);
    CHECK(true, "bindings inside a created buffer returned");

    // 2. Bindings in plain committed title memory: given a host buffer, not logged.
    const D3D12_INDEX_BUFFER_VIEW plain_index{plain_va, 4096, DXGI_FORMAT_R16_UINT};
    slot<SetIndexFn>(list, kListIASetIndexBuffer)(list, &plain_index);
    const D3D12_VERTEX_BUFFER_VIEW plain_vertex{plain_va + 4096, 4096, 16};
    slot<SetVertexFn>(list, kListIASetVertexBuffers)(list, 0, 1, &plain_vertex);
    CHECK(true, "bindings in plain title memory returned");
    {
        const std::string now = read_log();
        if (!now.empty()) {
            CHECK(count_of(now, kIndexStub) == index_before && count_of(now, kVertexStub) == vertex_before,
                  "bindings in plain title memory are not logged as unimplemented");
        }
    }

    // 3. Bindings in address space with no memory behind it: the process must survive them.
    const D3D12_INDEX_BUFFER_VIEW unreadable_index{unreadable_va, 4096, DXGI_FORMAT_R16_UINT};
    slot<SetIndexFn>(list, kListIASetIndexBuffer)(list, &unreadable_index);
    CHECK(true, "IASetIndexBuffer at an unreadable title address returned");
    // Two vertex streams: the first backed, the second not. Only the second is emptied.
    const D3D12_VERTEX_BUFFER_VIEW streams[2] = {backed_vertex, {unreadable_va + 4096, 4096, 16}};
    slot<SetVertexFn>(list, kListIASetVertexBuffers)(list, 0, 2, streams);
    CHECK(true, "IASetVertexBuffers with one stream at an unreadable address returned");

    // 4. Null bindings stay null bindings and are not logged.
    slot<SetIndexFn>(list, kListIASetIndexBuffer)(list, nullptr);
    const D3D12_INDEX_BUFFER_VIEW zero_index{0, 0, DXGI_FORMAT_R16_UINT};
    slot<SetIndexFn>(list, kListIASetIndexBuffer)(list, &zero_index);
    const D3D12_VERTEX_BUFFER_VIEW zero_vertex{0, 0, 0};
    slot<SetVertexFn>(list, kListIASetVertexBuffers)(list, 0, 1, &zero_vertex);

    CHECK(slot<CloseFn>(list, kListClose)(list) == S_OK, "the list still closes");

    const std::string after = read_log();
    if (!after.empty()) {
        CHECK(count_of(after, kIndexStub) - index_before == 1,
              "exactly the unreadable index binding is logged as unimplemented (logged %zu time(s))",
              count_of(after, kIndexStub) - index_before);
        CHECK(count_of(after, kVertexStub) - vertex_before == 1,
              "exactly the unreadable vertex stream is logged as unimplemented (logged %zu time(s))",
              count_of(after, kVertexStub) - vertex_before);
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    VirtualFree(unreadable, 0, MEM_RELEASE);
    VirtualFree(plain, 0, MEM_RELEASE);
    for (void* object : {backed, list, allocator, queue, dev}) slot<ReleaseFn>(object, kRelease)(object);
    std::printf("%s: test_d3d12_unbacked_buffers (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed,
                g_checks);
    return g_failed ? 1 : 0;
}
