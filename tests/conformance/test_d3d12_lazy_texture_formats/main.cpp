/*
 * Conformance test: placed textures whose format the host cannot tile are not made reserved.
 *
 * d3d12_xs makes a placed 2D texture of 64 KiB or more a reserved host texture and maps its memory
 * at first use (#782), which asks the host for the texture's tiling. On Mullion (Apple M5, macOS
 * 27.2) that query, for B8G8R8X8_UNORM and B4G4R4A4_UNORM (which Mullion reports as tiled), and the
 * creation of a reserved 2D array of B8G8R8X8_UNORM, reach the driver's sparse tile-size query,
 * which divides by zero: the process ends with exit status 148, or spins in an exception loop.
 * A title's B8G8R8X8 texture did that 44 s into gameplay.
 *
 * The test places, in its own memory, a 512x512 B8G8R8X8_UNORM texture, a 512x512 B4G4R4A4_UNORM
 * texture and a 512x512x2 B8G8R8X8_UNORM array, each in a child process; the child uploads a
 * pattern into subresource 0, copies it to a readback buffer and checks every byte. The parent
 * gives each child 30 s and expects exit code 0 (a child still running is stopped and fails), and
 * that the shim logs the format as not tiled (committed). Expected values come from the program.
 *
 * Slots as test_d3d12_lazy_texture_memory.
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
constexpr int kDevCreateCommandAllocator = 9, kDevCreateCommittedResource = 27, kDevCreateFence = 36;
constexpr int kDevCreatePlacedResourceX = 44, kDevCreateCommandQueueX = 48, kDevCreateCommandListX = 73;
constexpr int kResMap = 8;
constexpr int kListClose = 9, kListCopyTextureRegion = 16, kListCopyResource = 17, kListResourceBarrier = 26;
constexpr int kQueueExecuteCommandLists = 10, kQueueSignal = 16, kFenceSetEventOnCompletion = 9;
constexpr UINT kSize = 512, kPitch = kSize * 4;
constexpr UINT64 kBytes = UINT64(kPitch) * kSize;
constexpr UINT64 kApart = 1 << 20;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::fprintf(stderr, "FAIL: test_d3d12_lazy_texture_formats:%d: ", __LINE__);    \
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
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreatePlacedXFn = HRESULT(STDMETHODCALLTYPE*)(void*, D3D12_GPU_VIRTUAL_ADDRESS, const D3D12_RESOURCE_DESC*,
                                                    D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateFenceFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RANGE*, void**);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(void*);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                              const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
using CopyResourceFn = void(STDMETHODCALLTYPE*)(void*, void*, void*);
using BarrierFn = UINT(STDMETHODCALLTYPE*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
using ExecuteFn = void(STDMETHODCALLTYPE*)(void*, UINT, void* const*);
using QueueSignalFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64);
using FenceEventFn = HRESULT(STDMETHODCALLTYPE*)(void*, UINT64, HANDLE);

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

D3D12_RESOURCE_DESC texture(UINT size, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = size;
    d.Height = size;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100);   // the console's linear layout
    d.Flags = flags;
    return d;
}

D3D12_RESOURCE_BARRIER transition(void* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = static_cast<ID3D12Resource*>(resource);
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

uint8_t pattern(UINT64 i) {
    return static_cast<uint8_t>(i * 7 + (i >> 11) * 3 + 1);
}


struct Case { DXGI_FORMAT format; UINT bytes_per_texel; UINT slices; const char* name; };
const Case kCases[] = {
    {DXGI_FORMAT_B8G8R8X8_UNORM, 4, 1, "B8G8R8X8_UNORM 2D"},
    {DXGI_FORMAT_B4G4R4A4_UNORM, 2, 1, "B4G4R4A4_UNORM 2D"},
    {DXGI_FORMAT_B8G8R8X8_UNORM, 4, 2, "B8G8R8X8_UNORM 2D array"},
};

int child(const Case& c) {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    if (D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev) != S_OK || !dev) return 77;
    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    const ListDescX ldesc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0};
    void *queue = nullptr, *allocator = nullptr, *list = nullptr, *fence = nullptr;
    slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    slot<CreateAllocatorFn>(dev, kDevCreateCommandAllocator)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &allocator);
    if (allocator) slot<CreateListXFn>(dev, kDevCreateCommandListX)(dev, &ldesc, allocator, nullptr, __uuidof(ID3D12GraphicsCommandList), &list);
    slot<CreateFenceFn>(dev, kDevCreateFence)(dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence);
    const UINT pitch = kSize * c.bytes_per_texel;
    const UINT64 bytes = UINT64(pitch) * kSize;
    D3D12_HEAP_PROPERTIES upload_heap{}, readback_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Width = bytes;
    buf.Height = buf.DepthOrArraySize = buf.MipLevels = 1;
    buf.SampleDesc.Count = 1;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto committed = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource);
    void *upload = nullptr, *readback = nullptr, *tex = nullptr;
    committed(dev, &upload_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, __uuidof(ID3D12Resource), &upload);
    committed(dev, &readback_heap, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), &readback);
    auto* memory = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4 * kApart, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!queue || !list || !fence || !upload || !readback || !memory) return 2;
    D3D12_RESOURCE_DESC d = texture(kSize, D3D12_RESOURCE_FLAG_NONE);
    d.Format = c.format;
    d.DepthOrArraySize = static_cast<UINT16>(c.slices);
    if (slot<CreatePlacedXFn>(dev, kDevCreatePlacedResourceX)(dev, reinterpret_cast<uint64_t>(memory), &d, D3D12_RESOURCE_STATE_COMMON,
                                                              nullptr, __uuidof(ID3D12Resource), &tex) != S_OK || !tex) return 3;
    void* mapped = nullptr;
    if (slot<MapFn>(upload, kResMap)(upload, 0, nullptr, &mapped) != S_OK || !mapped) return 4;
    for (UINT64 i = 0; i < bytes; ++i) static_cast<uint8_t*>(mapped)[i] = pattern(i);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    fp.Footprint = {c.format, kSize, kSize, 1, pitch};
    D3D12_TEXTURE_COPY_LOCATION t0{static_cast<ID3D12Resource*>(tex), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    D3D12_TEXTURE_COPY_LOCATION up{static_cast<ID3D12Resource*>(upload), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    up.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION rb{static_cast<ID3D12Resource*>(readback), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rb.PlacedFootprint = fp;
    auto barrier = slot<BarrierFn>(list, kListResourceBarrier);
    auto copy_region = slot<CopyRegionFn>(list, kListCopyTextureRegion);
    D3D12_RESOURCE_BARRIER b = transition(tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    barrier(list, 1, &b);
    copy_region(list, &t0, 0, 0, 0, &up, nullptr);
    b = transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(list, 1, &b);
    copy_region(list, &rb, 0, 0, 0, &t0, nullptr);
    slot<CloseFn>(list, kListClose)(list);
    void* lists[] = {list};
    slot<ExecuteFn>(queue, kQueueExecuteCommandLists)(queue, 1, lists);
    slot<QueueSignalFn>(queue, kQueueSignal)(queue, fence, 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    slot<FenceEventFn>(fence, kFenceSetEventOnCompletion)(fence, 1, done);
    if (WaitForSingleObject(done, 10000) != WAIT_OBJECT_0) return 5;
    void* data = nullptr;
    const D3D12_RANGE all{0, static_cast<SIZE_T>(bytes)};
    if (slot<MapFn>(readback, kResMap)(readback, 0, &all, &data) != S_OK || !data) return 6;
    UINT64 wrong = 0;
    // B8G8R8X8's X byte and nothing else is undefined on readback; compare the colour bytes.
    for (UINT64 i = 0; i < bytes; ++i) {
        if (c.format == DXGI_FORMAT_B8G8R8X8_UNORM && i % 4 == 3) continue;
        if (static_cast<const uint8_t*>(data)[i] != pattern(i)) ++wrong;
    }
    std::printf("child %s: %llu wrong bytes\n", c.name, static_cast<unsigned long long>(wrong));
    return wrong ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && std::strcmp(argv[1], "child") == 0) return child(kCases[std::atoi(argv[2])]);
    const std::string before = read_log();
    char self[MAX_PATH];
    GetModuleFileNameA(nullptr, self, sizeof(self));
    for (int i = 0; i < static_cast<int>(sizeof(kCases) / sizeof(kCases[0])); ++i) {
        std::string command = std::string("\"") + self + "\" child " + std::to_string(i);
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessA(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CHECK(false, "cannot start the child for %s", kCases[i].name);
            continue;
        }
        const bool ended = WaitForSingleObject(pi.hProcess, 30000) == WAIT_OBJECT_0;
        if (!ended) TerminateProcess(pi.hProcess, 0xDEAD);   // a host spinning in its exception loop
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        if (code == 77) {
            std::printf("SKIP: test_d3d12_lazy_texture_formats: host lacks the Xbox-layout device interface\n");
            return 77;
        }
        CHECK(ended, "the %s child ends within 30 s (it hung in the host)", kCases[i].name);
        CHECK(code == 0, "the %s child copies the pattern through the texture (exit 0x%08lx)", kCases[i].name,
              static_cast<unsigned long>(code));
    }
    const std::string log = read_log();
    if (!log.empty()) {
        const std::string mine = log.substr(before.size() <= log.size() ? before.size() : 0);
        CHECK(mine.find("format 88 is not tiled on the host") != std::string::npos, "B8G8R8X8_UNORM is kept committed (logged)");
        CHECK(mine.find("format 115 is not tiled on the host") != std::string::npos, "B4G4R4A4_UNORM is kept committed (logged)");
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }
    if (g_failed) {
        std::fprintf(stderr, "FAIL: test_d3d12_lazy_texture_formats (%d of %d checks failed)\n", g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_d3d12_lazy_texture_formats (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
