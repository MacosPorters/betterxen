/*
 * Conformance test: host buffers made for title memory bound by address are released once the
 * title frees that memory (#782).
 *
 * On the console a vertex or index buffer view names a GPU virtual address, the title's own
 * memory; a title binds memory it keeps with no Direct3D resource. Where the host cannot share
 * that memory (unified memory off, or a range the host refuses), d3d12_xs gives each bound range a
 * host buffer of its own and refreshes it at every submission. Before #782 those buffers were kept
 * for the life of the process, so a title that streams geometry through memory it allocates and
 * frees grew host memory without bound.
 *
 * The program turns unified memory off (BX_UNIFIED_MEMORY=0) so every binding is such a copy, then
 * allocates kBlocks + 1 blocks of 64 KiB with XMemAlloc (64 KiB pages: each block is a separate
 * mapping that is gone once freed), binds each one as a vertex buffer on a list and submits it.
 * It frees kBlocks of them with XMemFree and keeps the last, then submits kFlush more times (the
 * shim releases retired host buffers a number of submissions after they are retired). Expected,
 * from the program alone:
 *   - kBlocks + 1 host buffers are made for bound title memory (BX_PLACED_LOG_EVERY=1 logs each);
 *   - kBlocks of them are retired because their memory was freed (`title_memory_freed ... total=N`),
 *     and at least kBlocks are released (`implicit_shadows ... released=N`) with one left live
 *     (`live=1`: the kept block's);
 *   - binding the kept block again makes no new host buffer.
 * Without the release no `title_memory_freed` or `implicit_shadows` line is logged and all
 * kBlocks + 1 host buffers stay live.
 *
 * Slots (Xbox-layout tables, ADR 0009): 2 Release; device 9 CreateCommandAllocator,
 * 48 CreateCommandQueueX, 73 CreateCommandListX; command list 9 Close, 48 IASetVertexBuffers;
 * queue 10 ExecuteCommandLists.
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
extern "C" __declspec(dllimport) PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes);
extern "C" __declspec(dllimport) VOID WINAPI XMemFree(PVOID address, ULONGLONG attributes);

namespace {

constexpr int kRelease = 2;
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kListClose = 9, kListIASetVertexBuffers = 48, kQueueExecuteCommandLists = 10;

constexpr int kBlocks = 16;
constexpr int kFlush = 80;                       // submissions after the frees
constexpr SIZE_T kBlockBytes = 64 * 1024;
constexpr ULONGLONG kAttributes = 1ull << 14;    // XALLOC_ATTRIBUTES.PageSize = 64 KiB (bits 14-15)

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                        \
    do {                                                                                        \
        ++g_checks;                                                                             \
        if (!(cond)) {                                                                          \
            ++g_failed;                                                                         \
            std::fprintf(stderr, "FAIL: test_d3d12_bound_memory_release:%d: ", __LINE__);       \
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

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using CreateAllocatorFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
using CreateListXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const ListDescX*, void*, void*, REFIID, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using SetVbFn = void(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);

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

/* The highest value after `key` on lines of `event`, and (when `other` is given) the value after
   `other` on that line. False when no such line is logged. */
bool highest(const std::string& text, const char* event, const char* key, unsigned long long* value, const char* other = nullptr,
             unsigned long long* other_value = nullptr) {
    bool found = false;
    *value = 0;
    const std::string quoted = std::string("\"") + event + "\"";
    for (size_t pos = text.find(quoted); pos != std::string::npos; pos = text.find(quoted, pos + 1)) {
        const size_t eol = text.find('\n', pos);
        const std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        const size_t k = line.find(key);
        if (k == std::string::npos) continue;
        const unsigned long long v = std::strtoull(line.c_str() + k + std::strlen(key), nullptr, 10);
        if (found && v < *value) continue;
        *value = v;
        found = true;
        if (other && other_value) {
            const size_t o = line.find(other);
            *other_value = o == std::string::npos ? ~0ull : std::strtoull(line.c_str() + o + std::strlen(other), nullptr, 10);
        }
    }
    return found;
}

} // namespace

int main() {
    SetEnvironmentVariableA("BX_UNIFIED_MEMORY", "0");     // every binding is a copy (read at device creation)
    SetEnvironmentVariableA("BX_PLACED_LOG_EVERY", "1");   // every host buffer made is logged, not a sample
    const std::string before = read_log();

    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_bound_memory_release: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void* queue = nullptr;
    void* allocators[2] = {};
    void* lists[2] = {};
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    for (int i = 0; i < 2; ++i) {
        slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                                 __uuidof(ID3D12CommandAllocator), &allocators[i]);
        slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocators[i], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                                         &lists[i]);
    }
    void* blocks[kBlocks + 1] = {};
    bool allocated = true;
    for (void*& b : blocks) {
        b = XMemAlloc(kBlockBytes, kAttributes);
        if (b) std::memset(b, 0x5A, kBlockBytes);
        allocated = allocated && b;
    }
    if (!queue || !allocators[0] || !allocators[1] || !lists[0] || !lists[1] || !allocated) {
        std::fprintf(stderr, "FAIL: test_d3d12_bound_memory_release: setup\n");
        return 1;
    }
    auto bind = [&](void* list, void* memory) {
        const D3D12_VERTEX_BUFFER_VIEW view{reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(memory), static_cast<UINT>(kBlockBytes), 16};
        slot<SetVbFn>(list, kListIASetVertexBuffers)(list, 0, 1, &view);
    };
    auto execute = slot<ExecuteFn>(queue, kQueueExecuteCommandLists);

    // Every block bound on one list, which is submitted (its ranges are copied to their host buffers).
    for (void* b : blocks) bind(lists[0], b);
    CHECK(slot<CloseFn>(lists[0], kListClose)(lists[0]) == S_OK, "list Close");
    void* first[] = {lists[0]};
    execute(queue, 1, first);
    const std::string bound = read_log();

    // The title frees all but the last block; later submissions retire and then release their copies.
    for (int i = 0; i < kBlocks; ++i) XMemFree(blocks[i], kAttributes);
    for (int i = 0; i < kFlush; ++i) execute(queue, 1, first);

    // The kept block bound again: its host buffer is still there.
    const std::string mid = read_log();
    bind(lists[1], blocks[kBlocks]);
    CHECK(slot<CloseFn>(lists[1], kListClose)(lists[1]) == S_OK, "second list Close");
    void* second[] = {lists[1]};
    execute(queue, 1, second);

    const std::string log = read_log();
    if (!log.empty()) {
        const std::string made_part = bound.substr(before.size() <= bound.size() ? before.size() : 0);
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        const std::string after_mid = log.substr(mid.size() <= log.size() ? mid.size() : 0);
        const size_t made = count_of(made_part, "host buffer for bound title memory");
        CHECK(made == kBlocks + 1, "every bound block got a host buffer of its own (%zu of %d)", made, kBlocks + 1);
        unsigned long long retired = 0;
        CHECK(highest(mine, "title_memory_freed", "total=", &retired), "copies of freed memory are retired (a title_memory_freed line)");
        CHECK(retired == kBlocks, "exactly the %d freed blocks' host buffers are retired (%llu)", kBlocks, retired);
        unsigned long long released = 0, live = 0;
        CHECK(highest(mine, "implicit_shadows", "released=", &released, "live=", &live),
              "retired host buffers are released (an implicit_shadows line)");
        CHECK(released >= kBlocks, "at least %d host buffers are released (%llu)", kBlocks, released);
        CHECK(live == 1, "only the kept block's host buffer is live (%llu)", live);
        CHECK(count_of(after_mid, "host buffer for bound title memory") == 0,
              "binding the kept block again makes no new host buffer (%zu new)", count_of(after_mid, "host buffer for bound title memory"));
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    XMemFree(blocks[kBlocks], kAttributes);
    for (void* object : {lists[1], lists[0], allocators[1], allocators[0], queue, dev}) slot<ReleaseFn>(object, kRelease)(object);
    std::printf("%s: test_d3d12_bound_memory_release (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed,
                g_checks);
    return g_failed ? 1 : 0;
}
