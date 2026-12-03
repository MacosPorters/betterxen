/*
 * Conformance test: console texture layouts and Xbox-only flag and state bits must not reach the
 * host Direct3D 12 implementation (#770).
 *
 * Contract (Xbox Series GDK d3d12_xs.h, against the PC <d3d12.h>):
 *   D3D12_TEXTURE_LAYOUT       0x100-0x11F D3D12XBOX_TEXTURE_LAYOUT_SWIZZLE_MODE_*, bank rotation in
 *                              bits 12-15; PC defines 0-3 only.
 *   D3D12_RESOURCE_FLAGS       0x10000 PREFER_INDEX_BUFFER, 0x20000 ALLOW_INDIRECT_BUFFER,
 *                              0x40000 PREFER_PREDICATION_BUFFER, 0x80000 PREFER_STREAM_OUTPUT,
 *                              0x400000 ALLOW_DCC, 0x100 FORCE_DCC_TEXTURE_COMPATIBILITY;
 *                              0x80 is RAYTRACING_ACCELERATION_STRUCTURE on the console but
 *                              VIDEO_ENCODE_REFERENCE_ONLY on PC.
 *   D3D12_HEAP_FLAGS           0x2 D3D12XBOX_HEAP_FLAG_ALLOW_INDIRECT_BUFFERS; PC has no 0x2.
 *   D3D12_RESOURCE_STATES      PRESENT is 0x100000 (PC: 0); D3D12XBOX_RESOURCE_STATE_PRESERVE_*
 *                              are 0x02000000, 0x04000000, 0x08000000, 0x10000000, 0x20000000,
 *                              0x40000000.
 *   D3D12_COMMAND_QUEUE_FLAGS  bits 24-27 D3D12XBOX_COMMAND_QUEUE_FLAG_PRIORITY_* (HIGH = 0x3 << 24).
 *
 * Each entry point below gets a description carrying those values. The host must accept it, and
 * what the host then reports (GetDesc) must hold the PC part only: the PC resource flags the title
 * asked for (0x1-0x20 mean the same on both), ROW_MAJOR for a buffer and no console layout for a
 * texture, and no queue priority bits. Without the translation the host either refuses the call
 * (the check on its HRESULT fails) or accepts it and reports the console bits back (the GetDesc
 * checks fail). Each removed value is logged once ("xbox_bits_for_host").
 *
 * Xbox-layout slots: 2 Release; device 25 GetResourceAllocationInfo, 27 CreateCommittedResource,
 * 28 CreateHeap, 29 CreatePlacedResource, 30 CreateReservedResource, 48 CreateCommandQueueX,
 * 92 CreateCommittedResource1; resource 10 GetDesc; command queue 28 GetDesc.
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
constexpr int kDevGetResourceAllocationInfo = 25, kDevCreateCommittedResource = 27, kDevCreateHeap = 28;
constexpr int kDevCreatePlacedResource = 29, kDevCreateReservedResource = 30, kDevCreateCommandQueueX = 48;
constexpr int kDevCreateCommittedResource1 = 92;
constexpr int kResGetDesc = 10, kQueueGetDesc = 28;

// Console values (GDK d3d12_xs.h), by number: the PC headers have no names for them.
constexpr UINT kLayoutSwizzleLinear = 0x100;                    // D3D12XBOX_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR
constexpr UINT kLayout64KbRBank3 = (3u << 12) | 0x10B;          // D3D12XBOX_BANK_ROTATED_SWIZZLE_MODE(64KB_R, 3)
constexpr UINT kResPreferIndexBuffer = 0x10000, kResAllowIndirectBuffer = 0x20000;
constexpr UINT kResPreferPredicationBuffer = 0x40000, kResPreferStreamOutput = 0x80000;
constexpr UINT kResAllowDcc = 0x400000, kResForceDccTextureCompatibility = 0x100;
constexpr UINT kResXboxRaytracingAccelerationStructure = 0x80;
constexpr UINT kHeapAllowIndirectBuffers = 0x2;
constexpr UINT kStateXboxPresent = 0x100000;
constexpr UINT kStatePreserveCompressedColor = 0x10000000, kStatePreserveScatteredColorFmask = 0x02000000;
constexpr UINT kStatePreserveDcc = 0x20000000, kStatePreserveIndirectColorClear = 0x40000000;
constexpr UINT kQueuePriorityHigh = 0x3u << 24;

// PC resource flags with the same meaning on both (PC <d3d12.h>).
constexpr UINT kSharedResourceFlags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
                                      D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                                      D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

int g_checks = 0;
int g_failed = 0;

#define CHECK(cond, ...)                                                                  \
    do {                                                                                  \
        ++g_checks;                                                                       \
        if (!(cond)) {                                                                    \
            ++g_failed;                                                                   \
            std::fprintf(stderr, "FAIL: test_d3d12_xbox_bits_for_host:%d: ", __LINE__);   \
            std::fprintf(stderr, __VA_ARGS__);                                            \
            std::fprintf(stderr, "\n");                                                   \
        }                                                                                 \
    } while (0)

template <typename Fn>
Fn slot(void* object, int index) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(object))[index]);
}

using ReleaseFn = ULONG(STDMETHODCALLTYPE*)(void*);
using AllocationInfoFn = D3D12_RESOURCE_ALLOCATION_INFO(STDMETHODCALLTYPE*)(void*, UINT, UINT, const D3D12_RESOURCE_DESC*);
using CreateCommittedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                      const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                      const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateCommitted1Fn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                       const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                       const D3D12_CLEAR_VALUE*, void*, REFIID, void**);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_HEAP_DESC*, REFIID, void**);
using CreatePlacedFn = HRESULT(STDMETHODCALLTYPE*)(void*, void*, UINT64, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                   const D3D12_CLEAR_VALUE*, REFIID, void**);
using CreateReservedFn = HRESULT(STDMETHODCALLTYPE*)(void*, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                     const D3D12_CLEAR_VALUE*, REFIID, void**);
struct QueueDescX {   // D3D12XBOX_COMMAND_QUEUE_DESC
    D3D12_COMMAND_LIST_TYPE Type;
    UINT Flags;
    UINT EngineOrPipeIndex;
    UINT QueueIndex;
};
using CreateQueueXFn = HRESULT(STDMETHODCALLTYPE*)(void*, const QueueDescX*, REFIID, void**);
using GetDescFn = void(STDMETHODCALLTYPE*)(void*, D3D12_RESOURCE_DESC*);
using QueueGetDescFn = void(STDMETHODCALLTYPE*)(void*, D3D12_COMMAND_QUEUE_DESC*);

D3D12_RESOURCE_DESC buffer(UINT64 size, UINT flags, UINT layout) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return desc;
}

D3D12_RESOURCE_DESC texture(UINT flags, UINT layout) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 256;
    desc.Height = 256;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(layout);
    desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(flags);
    return desc;
}

std::string read_log() {
    char path[MAX_PATH];
    const DWORD n = GetEnvironmentVariableA("BX_LOG_FILE", path, sizeof(path));
    if (n == 0 || n >= sizeof(path)) return {};
    std::string text;
    if (FILE* f = std::fopen(path, "rb")) {
        char chunk[4096];
        size_t got;
        while ((got = std::fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, got);
        std::fclose(f);
    }
    return text;
}

/* The host's description of a created resource, checked against the PC part of what was asked. */
void check_host_desc(void* resource, const char* what, UINT asked_flags, bool is_buffer, bool reserved) {
    D3D12_RESOURCE_DESC got{};
    slot<GetDescFn>(resource, kResGetDesc)(resource, &got);
    const UINT want_flags = asked_flags & kSharedResourceFlags;
    CHECK(static_cast<UINT>(got.Flags) == want_flags, "%s: host flags 0x%x, want 0x%x", what, static_cast<UINT>(got.Flags),
          want_flags);
    if (is_buffer) {
        CHECK(got.Layout == D3D12_TEXTURE_LAYOUT_ROW_MAJOR, "%s: host layout 0x%x, want ROW_MAJOR", what,
              static_cast<UINT>(got.Layout));
    } else if (reserved) {
        CHECK(got.Layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE, "%s: host layout 0x%x, want 64KB_UNDEFINED_SWIZZLE",
              what, static_cast<UINT>(got.Layout));
    } else {
        CHECK(static_cast<UINT>(got.Layout) <= D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE, "%s: host layout 0x%x is not a PC layout",
              what, static_cast<UINT>(got.Layout));
    }
}

} // namespace

int main() {
    alignas(8) unsigned char title_params[80] = {};
    const UINT version = 0x20004;   // a non-zero version selects the Xbox-layout device
    std::memcpy(title_params, &version, sizeof(version));
    void* dev = nullptr;
    HRESULT hr = D3D12XboxCreateDevice(nullptr, title_params, __uuidof(ID3D12Device), &dev);
    if (hr == E_NOINTERFACE) {
        std::printf("SKIP: test_d3d12_xbox_bits_for_host: host lacks the Xbox-layout device interface (E_NOINTERFACE)\n");
        return 77;
    }
    CHECK(hr == S_OK && dev != nullptr, "Xbox-layout device creation hr=0x%08lx", static_cast<unsigned long>(hr));
    if (!dev) return 1;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const auto heap_flags = static_cast<D3D12_HEAP_FLAGS>(kHeapAllowIndirectBuffers);

    // 1. Committed buffer: Xbox resource flags, the linear console layout, the indirect-buffer
    //    heap flag and an initial state of console PRESENT with a preserve bit.
    const UINT buffer_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResPreferIndexBuffer | kResAllowIndirectBuffer |
                              kResPreferPredicationBuffer | kResPreferStreamOutput;
    const D3D12_RESOURCE_DESC committed_buffer = buffer(64 * 1024, buffer_flags, kLayoutSwizzleLinear);
    void* resource = nullptr;
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
        dev, &heap, heap_flags, &committed_buffer,
        static_cast<D3D12_RESOURCE_STATES>(kStateXboxPresent | kStatePreserveIndirectColorClear), nullptr,
        __uuidof(ID3D12Resource), &resource);
    CHECK(hr == S_OK && resource, "CreateCommittedResource(buffer, Xbox bits) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (resource) {
        check_host_desc(resource, "CreateCommittedResource(buffer)", buffer_flags, true, false);
        slot<ReleaseFn>(resource, kRelease)(resource);
    }

    // 2. Committed render-target texture: a bank-rotated 64 KB console swizzle, DCC flags and a
    //    preserve bit on the initial state.
    const UINT target_flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | kResAllowDcc | kResForceDccTextureCompatibility;
    const D3D12_RESOURCE_DESC target = texture(target_flags, kLayout64KbRBank3);
    resource = nullptr;
    hr = slot<CreateCommittedFn>(dev, kDevCreateCommittedResource)(
        dev, &heap, D3D12_HEAP_FLAG_NONE, &target,
        static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_RENDER_TARGET | kStatePreserveCompressedColor), nullptr,
        __uuidof(ID3D12Resource), &resource);
    CHECK(hr == S_OK && resource, "CreateCommittedResource(texture, layout 0x%x) hr=0x%08lx", kLayout64KbRBank3,
          static_cast<unsigned long>(hr));
    if (resource) {
        check_host_desc(resource, "CreateCommittedResource(texture)", target_flags, false, false);
        slot<ReleaseFn>(resource, kRelease)(resource);
    }

    // 3. Committed buffer with the console acceleration-structure flag (0x80), through
    //    CreateCommittedResource1: PC 0x80 is VIDEO_ENCODE_REFERENCE_ONLY and must not be set.
    const UINT as_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResXboxRaytracingAccelerationStructure;
    const D3D12_RESOURCE_DESC as_buffer = buffer(64 * 1024, as_flags, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    resource = nullptr;
    hr = slot<CreateCommitted1Fn>(dev, kDevCreateCommittedResource1)(dev, &heap, D3D12_HEAP_FLAG_NONE, &as_buffer,
                                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, nullptr,
                                                                     __uuidof(ID3D12Resource), &resource);
    CHECK(hr == S_OK && resource, "CreateCommittedResource1(buffer, console flag 0x80) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (resource) {
        check_host_desc(resource, "CreateCommittedResource1(acceleration structure buffer)", as_flags, true, false);
        slot<ReleaseFn>(resource, kRelease)(resource);
    }

    // 4. Allocation info of a buffer with Xbox flags and a console layout: the host's answer for
    //    the PC description, asked for directly so the expectation does not pass through the
    //    translation under test. Buffers are not sized by the GDK XG, so this holds with or
    //    without it.
    const D3D12_RESOURCE_DESC pc_buffer = buffer(64 * 1024, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_TEXTURE_LAYOUT_ROW_MAJOR);
    const D3D12_RESOURCE_ALLOCATION_INFO want = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &pc_buffer);
    const D3D12_RESOURCE_ALLOCATION_INFO got = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &committed_buffer);
    CHECK(want.SizeInBytes != 0 && want.SizeInBytes != UINT64_MAX, "control: host sizes a PC buffer (size=%llu)",
          static_cast<unsigned long long>(want.SizeInBytes));
    CHECK(got.SizeInBytes == want.SizeInBytes && got.Alignment == want.Alignment,
          "GetResourceAllocationInfo(buffer, Xbox bits): size=%llu alignment=%llu, want %llu/%llu",
          static_cast<unsigned long long>(got.SizeInBytes), static_cast<unsigned long long>(got.Alignment),
          static_cast<unsigned long long>(want.SizeInBytes), static_cast<unsigned long long>(want.Alignment));
    const D3D12_RESOURCE_ALLOCATION_INFO tex = slot<AllocationInfoFn>(dev, kDevGetResourceAllocationInfo)(dev, 0, 1, &target);
    CHECK(tex.SizeInBytes != 0 && tex.SizeInBytes != UINT64_MAX, "GetResourceAllocationInfo(texture, layout 0x%x): size=%llu",
          kLayout64KbRBank3, static_cast<unsigned long long>(tex.SizeInBytes));

    // 5. Placed buffer on a PC heap: Xbox flags, the linear console layout and a preserve bit.
    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = 64 * 1024;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    void* placed_heap = nullptr;
    hr = slot<CreateHeapFn>(dev, kDevCreateHeap)(dev, &heap_desc, __uuidof(ID3D12Heap), &placed_heap);
    CHECK(hr == S_OK && placed_heap, "control: CreateHeap(64 KiB, buffers) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (placed_heap) {
        const UINT placed_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResAllowIndirectBuffer;
        const D3D12_RESOURCE_DESC placed = buffer(64 * 1024, placed_flags, kLayoutSwizzleLinear);
        resource = nullptr;
        hr = slot<CreatePlacedFn>(dev, kDevCreatePlacedResource)(
            dev, placed_heap, 0, &placed, static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COMMON | kStatePreserveDcc),
            nullptr, __uuidof(ID3D12Resource), &resource);
        CHECK(hr == S_OK && resource, "CreatePlacedResource(buffer, Xbox bits) hr=0x%08lx", static_cast<unsigned long>(hr));
        if (resource) {
            check_host_desc(resource, "CreatePlacedResource(buffer)", placed_flags, true, false);
            slot<ReleaseFn>(resource, kRelease)(resource);
        }
        slot<ReleaseFn>(placed_heap, kRelease)(placed_heap);
    }

    // 6. Reserved buffer and reserved texture with console layouts and Xbox flags. A reserved
    //    texture on PC needs a 64 KB swizzle, so the console layout becomes 64KB_UNDEFINED_SWIZZLE.
    const UINT reserved_buffer_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResPreferIndexBuffer;
    const D3D12_RESOURCE_DESC reserved_buffer = buffer(64 * 1024, reserved_buffer_flags, kLayoutSwizzleLinear);
    resource = nullptr;
    hr = slot<CreateReservedFn>(dev, kDevCreateReservedResource)(
        dev, &reserved_buffer, static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COMMON | kStatePreserveScatteredColorFmask),
        nullptr, __uuidof(ID3D12Resource), &resource);
    CHECK(hr == S_OK && resource, "CreateReservedResource(buffer, Xbox bits) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (resource) {
        check_host_desc(resource, "CreateReservedResource(buffer)", reserved_buffer_flags, true, false);
        slot<ReleaseFn>(resource, kRelease)(resource);
    }
    const UINT reserved_texture_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | kResAllowDcc;
    const D3D12_RESOURCE_DESC reserved_texture = texture(reserved_texture_flags, kLayout64KbRBank3);
    resource = nullptr;
    hr = slot<CreateReservedFn>(dev, kDevCreateReservedResource)(dev, &reserved_texture, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                                 __uuidof(ID3D12Resource), &resource);
    CHECK(hr == S_OK && resource, "CreateReservedResource(texture, layout 0x%x) hr=0x%08lx", kLayout64KbRBank3,
          static_cast<unsigned long>(hr));
    if (resource) {
        check_host_desc(resource, "CreateReservedResource(texture)", reserved_texture_flags, false, true);
        slot<ReleaseFn>(resource, kRelease)(resource);
    }

    // 7. A command queue with a console priority in its flags.
    const QueueDescX qdesc{D3D12_COMMAND_LIST_TYPE_DIRECT, kQueuePriorityHigh, 0, 0};
    void* queue = nullptr;
    hr = slot<CreateQueueXFn>(dev, kDevCreateCommandQueueX)(dev, &qdesc, __uuidof(ID3D12CommandQueue), &queue);
    CHECK(hr == S_OK && queue, "CreateCommandQueueX(priority HIGH) hr=0x%08lx", static_cast<unsigned long>(hr));
    if (queue) {
        D3D12_COMMAND_QUEUE_DESC host{};
        slot<QueueGetDescFn>(queue, kQueueGetDesc)(queue, &host);
        CHECK(host.Flags == D3D12_COMMAND_QUEUE_FLAG_NONE, "CreateCommandQueueX: host queue flags 0x%x, want 0",
              static_cast<UINT>(host.Flags));
        slot<ReleaseFn>(queue, kRelease)(queue);
    }

    // 8. Every kind of removed value is logged.
    const std::string log = read_log();
    if (!log.empty()) {
        for (const char* kind : {"layout", "resource flag", "heap flag", "resource state", "command queue flag"}) {
            const std::string needle = std::string("Xbox-only ") + kind + " value";
            CHECK(log.find(needle) != std::string::npos, "the removal of an Xbox-only %s is logged", kind);
        }
    } else {
        std::printf("note: no BX_LOG_FILE; the log checks did not run\n");
    }

    slot<ReleaseFn>(dev, kRelease)(dev);
    std::printf("%s: test_d3d12_xbox_bits_for_host (%d of %d checks passed)\n", g_failed ? "FAIL" : "PASS", g_checks - g_failed,
                g_checks);
    return g_failed ? 1 : 0;
}
