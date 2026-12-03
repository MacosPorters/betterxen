// Probe P9 (Stage 0): can a host D3D12 wrap a range of title-style memory by its address
// (ID3D12Device13::OpenExistingHeapFromAddress1), so that a buffer placed on it is the same bytes
// as the memory, in both directions? The memory is laid out the way xmem lays out a title's pages:
// a placeholder reservation, reserved sections, one view per 64 KiB page, pool pages in shuffled
// order. argv[1]: 0 = behaviour, 1 = read-only pages, 2 = costs. Standalone and synthetic.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// ID3D12Device13 (public DirectX headers; the cross-compiler's header stops at ID3D12Device10).
static const GUID kIidDevice13 = {0x14eecffc, 0x4df8, 0x40f7, {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
struct Device13 : ID3D12Device10 {
    virtual void STDMETHODCALLTYPE CreateSampler2(const void*, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;                      // ID3D12Device11
    virtual void* STDMETHODCALLTYPE GetResourceAllocationInfo3(void*, UINT, UINT, const void*, const UINT32*,
                                                               const DXGI_FORMAT* const*, void*) = 0;                   // ID3D12Device12
    virtual HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress1(const void* address, SIZE_T size, REFIID riid,
                                                                   void** heap) = 0;                                    // ID3D12Device13
};

using InitFn = LONG (*)(void);
using StatsFn = int (*)(uint64_t*);
using ReserveFn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapFn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapFn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

static constexpr SIZE_T kPage = 65536;
static StatsFn g_stats;
static ReserveFn g_reserve;
static MapFn g_map;
static UnmapFn g_unmap;
static ID3D12Device* g_dev;
static Device13* g_dev13;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;
static ID3D12Resource* g_upload;
static ID3D12Resource* g_readback;
static uint8_t* g_up;
static uint8_t* g_rb;
static constexpr UINT64 kStaging = 4u << 20;
static int g_failed;

static void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    g_failed += !ok;
    std::fflush(stdout);
}

struct Stats {
    double footprint, resident, wired;   // MiB; wired is the whole system's
};
static Stats stats() {
    uint64_t s[5] = {};
    g_stats(s);
    return {static_cast<double>(s[0]) / 1048576.0, static_cast<double>(s[1]) / 1048576.0,
            static_cast<double>(s[2]) * static_cast<double>(s[4] ? s[4] : 16384) / 1048576.0};
}
static double now_ms() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}

static bool submit() {
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    const bool done = WaitForSingleObject(g_event, 30000) == WAIT_OBJECT_0;
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    return done;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 size, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    return d;
}

static ID3D12Resource* committed(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    const D3D12_RESOURCE_DESC d = buffer_desc(size);
    ID3D12Resource* r = nullptr;
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

static uint8_t pattern(UINT64 i, unsigned seed) {
    return static_cast<uint8_t>(i * 131 + seed * 17 + (i >> 8) * 7 + 3);
}

// GPU writes `len` bytes of pattern `seed` into `res` at `offset`.
static bool gpu_write(ID3D12Resource* res, UINT64 offset, UINT64 len, unsigned seed) {
    for (UINT64 i = 0; i < len; ++i) g_up[i] = pattern(i, seed);
    g_list->CopyBufferRegion(res, offset, g_upload, 0, len);
    return submit();
}
// GPU reads `len` bytes of `res` at `offset` into g_rb.
static bool gpu_read(ID3D12Resource* res, UINT64 offset, UINT64 len) {
    std::memset(g_rb, 0xEE, len);
    g_list->CopyBufferRegion(g_readback, 0, res, offset, len);
    return submit();
}
static bool holds(const uint8_t* p, UINT64 len, unsigned seed) {
    for (UINT64 i = 0; i < len; ++i)
        if (p[i] != pattern(i, seed)) return false;
    return true;
}

// --- title-style memory ---
struct Pool {
    HANDLE section[2] = {};
    SIZE_T pages = 0;   // per section
};
static bool make_pool(Pool& pool, SIZE_T pages) {
    pool.pages = pages;
    for (HANDLE& s : pool.section) {
        const ULONG64 bytes = static_cast<ULONG64>(pages) * kPage;
        s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, static_cast<DWORD>(bytes >> 32),
                               static_cast<DWORD>(bytes), nullptr);
        if (!s) return false;
    }
    return true;
}
// A reservation of `slots` 64 KiB slots, each a placeholder of its own.
static uint8_t* reserve_slots(SIZE_T slots) {
    MEM_ADDRESS_REQUIREMENTS req{};
    req.Alignment = kPage;
    MEM_EXTENDED_PARAMETER param{};
    param.Type = MemExtendedParameterAddressRequirements;
    param.Pointer = &req;
    auto* base = static_cast<uint8_t*>(
        g_reserve(GetCurrentProcess(), nullptr, slots * kPage, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &param, 1));
    if (!base) return nullptr;
    for (SIZE_T i = 0; i + 1 < slots; ++i) VirtualFree(base + i * kPage, kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    return base;
}
// Maps pool page `page` of section `which` at `slot` (a placeholder) and commits it.
static bool map_slot(uint8_t* slot, const Pool& pool, int which, SIZE_T page, DWORD protect = PAGE_READWRITE) {
    if (!g_map(pool.section[which], GetCurrentProcess(), slot, static_cast<ULONG64>(page) * kPage, kPage, MEM_REPLACE_PLACEHOLDER,
               protect, nullptr, 0))
        return false;
    return VirtualAlloc(slot, kPage, MEM_COMMIT, protect) != nullptr;
}
static bool unmap_slot(uint8_t* slot) { return g_unmap(GetCurrentProcess(), slot, MEM_PRESERVE_PLACEHOLDER) != 0; }
// Another address of pool page `page`, as a pool view is on the console.
static uint8_t* pool_view(const Pool& pool, int which, SIZE_T page) {
    const ULONG64 at = static_cast<ULONG64>(page) * kPage;
    auto* v = static_cast<uint8_t*>(MapViewOfFile(pool.section[which], FILE_MAP_ALL_ACCESS, static_cast<DWORD>(at >> 32),
                                                  static_cast<DWORD>(at), kPage));
    if (v && !VirtualAlloc(v, kPage, MEM_COMMIT, PAGE_READWRITE)) return nullptr;
    return v;
}
static int section_of(SIZE_T slot) { return static_cast<int>(slot & 1); }
static SIZE_T page_of(SIZE_T slot, SIZE_T pool_pages) { return (slot * 37 + 11) % pool_pages; }   // shuffled order

struct Alias {
    ID3D12Heap* heap = nullptr;
    ID3D12Resource* buffer = nullptr;
    HRESULT heap_hr = E_FAIL, buffer_hr = E_FAIL;
    void release() {
        if (buffer) buffer->Release();
        if (heap) heap->Release();
        buffer = nullptr;
        heap = nullptr;
    }
};
// A host buffer over [address, address + size).
static Alias alias(const void* address, SIZE_T size, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    Alias a;
    a.heap_hr = g_dev13->OpenExistingHeapFromAddress1(address, size, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&a.heap));
    if (FAILED(a.heap_hr) || !a.heap) return a;
    const D3D12_RESOURCE_DESC d = buffer_desc(size, flags);
    a.buffer_hr = g_dev->CreatePlacedResource(a.heap, 0, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                              reinterpret_cast<void**>(&a.buffer));
    return a;
}

static void behaviour() {
    constexpr SIZE_T kSlots = 16, kPoolPages = 1024;
    Pool pool;
    check(make_pool(pool, kPoolPages), "two reserved sections of 64 MiB (the page pool)");
    uint8_t* base = reserve_slots(kSlots);
    bool mapped = base != nullptr;
    for (SIZE_T i = 0; mapped && i < kSlots; ++i) mapped = map_slot(base + i * kPage, pool, section_of(i), page_of(i, kPoolPages));
    check(mapped, "16 slots, one view each, pool pages in shuffled order from both sections");
    if (!mapped) return;
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(base, &mbi, sizeof(mbi));
    std::printf("INFO: first slot: region %llu KiB, state 0x%lx, type 0x%lx; range %p..%p\n",
                static_cast<unsigned long long>(mbi.RegionSize >> 10), mbi.State, mbi.Type, static_cast<void*>(base),
                static_cast<void*>(base + kSlots * kPage));

    // A size of zero must be refused: it also shows the call landed in the right method.
    ID3D12Heap* none = nullptr;
    const HRESULT zero_hr = g_dev13->OpenExistingHeapFromAddress1(base, 0, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&none));
    std::printf("INFO: OpenExistingHeapFromAddress1 with size 0: hr 0x%08lx\n", static_cast<unsigned long>(zero_hr));

    Alias all = alias(base, kSlots * kPage);
    std::printf("INFO: import of the 16 slots: heap hr 0x%08lx, placed buffer hr 0x%08lx\n", static_cast<unsigned long>(all.heap_hr),
                static_cast<unsigned long>(all.buffer_hr));
    check(all.buffer != nullptr, "the 16 slots opened as one heap with a buffer placed on it");
    if (!all.buffer) return;
    const D3D12_HEAP_DESC hd = all.heap->GetDesc();
    std::printf("INFO: heap: %llu KiB, type %d, flags 0x%x\n", static_cast<unsigned long long>(hd.SizeInBytes >> 10),
                static_cast<int>(hd.Properties.Type), static_cast<unsigned>(hd.Flags));

    // GPU -> CPU across page boundaries, at a 16-byte-aligned offset.
    constexpr UINT64 kAt = 3 * kPage - 0x1230, kLen = 5 * kPage + 0x770;
    bool ok = gpu_write(all.buffer, kAt, kLen, 1);
    check(ok && holds(base + kAt, kLen, 1), "the memory shows what the GPU wrote across five page boundaries");
    // The same pool page at another address.
    const SIZE_T probe_slot = 5;
    uint8_t* other = pool_view(pool, section_of(probe_slot), page_of(probe_slot, kPoolPages));
    check(other && std::memcmp(other, base + probe_slot * kPage, kPage) == 0, "another address of one of those pool pages shows the same bytes");
    // CPU -> GPU, with no Map.
    for (UINT64 i = 0; i < kLen; ++i) base[kAt + i] = pattern(i, 2);
    ok = gpu_read(all.buffer, kAt, kLen);
    check(ok && holds(g_rb, kLen, 2), "the GPU reads what was written to the memory, with no Map");
    // A write through the other address reaches the GPU too.
    if (other) {
        for (UINT64 i = 0; i < 4096; ++i) other[i] = pattern(i, 3);
        ok = gpu_read(all.buffer, probe_slot * kPage, 4096);
        check(ok && holds(g_rb, 4096, 3), "a write through the other address is what the GPU reads");
    }
    // A small buffer inside one page: its own alias of that one page, used at a bias.
    {
        constexpr UINT64 kBias = 0x2340, kSmall = 1040;
        Alias one = alias(base + 9 * kPage, kPage);
        check(one.buffer != nullptr, "one page opened on its own");
        if (one.buffer) {
            ok = gpu_write(one.buffer, kBias, kSmall, 4);
            const bool cpu = ok && holds(base + 9 * kPage + kBias, kSmall, 4);
            ok = gpu_read(all.buffer, 9 * kPage + kBias, kSmall);
            check(cpu && ok && holds(g_rb, kSmall, 4), "a 1040-byte range at a 16-byte-aligned bias: written through one alias, seen by the memory and by the other alias");
            one.release();
        }
    }
    // A buffer the GPU may write as unordered access.
    {
        Alias uav = alias(base + 10 * kPage, 2 * kPage, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        std::printf("INFO: alias with ALLOW_UNORDERED_ACCESS: heap hr 0x%08lx, buffer hr 0x%08lx\n", static_cast<unsigned long>(uav.heap_hr),
                    static_cast<unsigned long>(uav.buffer_hr));
        uav.release();
    }
    // A base that is 16 KiB aligned but not 64 KiB aligned.
    {
        Alias odd = alias(base + 12 * kPage + 16384, kPage);
        std::printf("INFO: alias starting 16 KiB into a slot: heap hr 0x%08lx, buffer hr 0x%08lx\n", static_cast<unsigned long>(odd.heap_hr),
                    static_cast<unsigned long>(odd.buffer_hr));
        if (odd.buffer) {
            ok = gpu_write(odd.buffer, 0, 4096, 5);
            std::printf("INFO:   its bytes are the memory's bytes there: %s\n", ok && holds(base + 12 * kPage + 16384, 4096, 5) ? "yes" : "no");
        }
        odd.release();
    }

    // Remap one slot to another pool page under the live alias.
    {
        const SIZE_T slot = 3, new_page = 900;
        uint8_t* at = base + slot * kPage;
        uint8_t* old_view = pool_view(pool, section_of(slot), page_of(slot, kPoolPages));
        uint8_t* new_view = pool_view(pool, 0, new_page);
        bool setup = old_view && new_view;
        if (setup) {
            for (UINT64 i = 0; i < kPage; ++i) old_view[i] = pattern(i, 6);
            for (UINT64 i = 0; i < kPage; ++i) new_view[i] = pattern(i, 7);
        }
        setup = setup && unmap_slot(at) && map_slot(at, pool, 0, new_page);
        check(setup && holds(at, kPage, 7), "one slot remapped to another pool page; the address shows the new page");
        if (setup) {
            ok = gpu_read(all.buffer, slot * kPage, kPage);
            const bool sees_new = ok && holds(g_rb, kPage, 7), sees_old = ok && holds(g_rb, kPage, 6);
            std::printf("INFO: the alias made before the remap reads %s at that slot\n",
                        sees_new ? "the NEW page" : sees_old ? "the OLD page (stale)" : "neither page");
            Alias fresh = alias(base, kSlots * kPage);
            ok = fresh.buffer && gpu_read(fresh.buffer, slot * kPage, kPage);
            check(ok && holds(g_rb, kPage, 7), "an alias made after the remap reads the new page");
            // A GPU write through the old alias after the remap: where does it land?
            ok = gpu_write(all.buffer, slot * kPage, 4096, 8);
            std::printf("INFO: a GPU write through the old alias after the remap landed in: %s%s%s\n",
                        holds(old_view, 4096, 8) ? "the old page " : "", holds(new_view, 4096, 8) ? "the new page " : "",
                        !holds(old_view, 4096, 8) && !holds(new_view, 4096, 8) ? "neither" : "");
            fresh.release();
        }
    }
    // Unmap slots under the live alias, then release it.
    {
        bool gone = true;
        for (SIZE_T i = 12; i < kSlots; ++i) gone = gone && unmap_slot(base + i * kPage);
        ok = gpu_read(all.buffer, 0, kPage);
        all.release();
        g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
        const bool alive = submit();
        check(gone && ok && alive, "four slots unmapped under the live alias, the alias used and released: no failure");
    }

    // Ordinary allocated memory (what XMemAlloc returns): whole, and with an uncommitted part.
    {
        auto* mem = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16 * kPage, MEM_RESERVE, PAGE_READWRITE));
        VirtualAlloc(mem, 8 * kPage, MEM_COMMIT, PAGE_READWRITE);
        Alias part = alias(mem, 16 * kPage);
        std::printf("INFO: allocated memory with its second half uncommitted: heap hr 0x%08lx\n", static_cast<unsigned long>(part.heap_hr));
        part.release();
        Alias half = alias(mem + 2 * kPage, 4 * kPage);
        check(half.buffer != nullptr, "a committed stretch inside an allocation opened as a heap");
        if (half.buffer) {
            ok = gpu_write(half.buffer, 100, 3 * kPage, 9);
            const bool cpu = ok && holds(mem + 2 * kPage + 100, 3 * kPage, 9);
            for (UINT64 i = 0; i < 3 * kPage; ++i) mem[2 * kPage + 100 + i] = pattern(i, 10);
            ok = gpu_read(half.buffer, 100, 3 * kPage);
            check(cpu && ok && holds(g_rb, 3 * kPage, 10), "allocated memory: both directions coherent");
        }
        half.release();
    }
}

static void read_only() {
    constexpr SIZE_T kSlots = 4, kPoolPages = 64;
    Pool pool;
    make_pool(pool, kPoolPages);
    uint8_t* base = reserve_slots(kSlots);
    // Fill through pool views, then map the slots read-only.
    for (SIZE_T i = 0; i < kSlots; ++i) {
        uint8_t* v = pool_view(pool, 0, i);
        for (UINT64 k = 0; v && k < kPage; ++k) v[k] = pattern(k, 20 + static_cast<unsigned>(i));
    }
    bool mapped = base != nullptr;
    for (SIZE_T i = 0; mapped && i < kSlots; ++i) mapped = map_slot(base + i * kPage, pool, 0, i, PAGE_READONLY);
    check(mapped, "four slots mapped read-only");
    if (!mapped) return;
    Alias ro = alias(base, kSlots * kPage);
    std::printf("INFO: read-only slots: heap hr 0x%08lx, placed buffer hr 0x%08lx\n", static_cast<unsigned long>(ro.heap_hr),
                static_cast<unsigned long>(ro.buffer_hr));
    if (ro.buffer) {
        const bool ok = gpu_read(ro.buffer, kPage, kPage);
        std::printf("INFO: the GPU reads the read-only memory correctly: %s\n", ok && holds(g_rb, kPage, 21) ? "yes" : "no");
    }
    ro.release();
}

static void costs() {
    constexpr SIZE_T kSlots = 4096, kPoolPages = 2048;   // 256 MiB of slots over two 128 MiB sections
    Pool pool;
    make_pool(pool, kPoolPages);
    uint8_t* base = reserve_slots(kSlots);
    bool mapped = base != nullptr;
    const double t_map = now_ms();
    for (SIZE_T i = 0; mapped && i < kSlots; ++i) mapped = map_slot(base + i * kPage, pool, section_of(i), page_of(i / 2, kPoolPages));
    std::printf("INFO: %zu slots mapped and committed in %.0f ms (%s)\n", kSlots, now_ms() - t_map, mapped ? "ok" : "FAILED");
    if (!mapped) return;
    g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
    submit();
    const Stats s0 = stats();
    auto report = [&](const char* what) {
        const Stats s = stats();
        std::printf("INFO: %s: footprint %+.0f MiB, resident %+.0f MiB, system wired %+.0f MiB\n", what, s.footprint - s0.footprint,
                    s.resident - s0.resident, s.wired - s0.wired);
        std::fflush(stdout);
    };

    // One alias per page, none of the memory touched by the CPU.
    std::vector<Alias> each(kSlots);
    double t = now_ms();
    SIZE_T made = 0;
    for (SIZE_T i = 0; i < kSlots; ++i) {
        each[i] = alias(base + i * kPage, kPage);
        made += each[i].buffer != nullptr;
    }
    const double per = (now_ms() - t) * 1000.0 / static_cast<double>(kSlots);
    std::printf("INFO: %zu of %zu single-page aliases made, %.0f microseconds each\n", made, kSlots, per);
    report("4096 single-page aliases over untouched memory, before any GPU use");
    if (made) {
        g_list->CopyBufferRegion(g_readback, 0, each[7].buffer, 0, 16);
        submit();
        Sleep(500);
        report("after the GPU read 16 bytes of one of them");
    }
    // More aliases of the same pages (a title makes many views of one page).
    std::vector<Alias> extra(6000);
    t = now_ms();
    SIZE_T extra_made = 0;
    for (SIZE_T i = 0; i < extra.size(); ++i) {
        extra[i] = alias(base + (i % kSlots) * kPage, kPage);
        extra_made += extra[i].buffer != nullptr;
    }
    std::printf("INFO: %zu more aliases of the same pages, %.0f microseconds each; %zu live in all\n", extra_made,
                (now_ms() - t) * 1000.0 / static_cast<double>(extra.size()), made + extra_made);
    report("with about 10,000 aliases live");
    t = now_ms();
    for (Alias& a : extra) a.release();
    for (Alias& a : each) a.release();
    std::printf("INFO: all released in %.0f ms\n", now_ms() - t);
    g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
    submit();
    Sleep(1500);
    report("after releasing every alias and one more GPU submission");

    // Larger aliases.
    for (SIZE_T pages : {SIZE_T(16), SIZE_T(256), SIZE_T(2048)}) {
        t = now_ms();
        Alias a = alias(base, pages * kPage);
        const double made_ms = now_ms() - t;
        bool ok = false;
        if (a.buffer) {
            g_list->CopyBufferRegion(g_readback, 0, a.buffer, (pages - 1) * kPage, 16);
            ok = submit();
        }
        char what[96];
        std::snprintf(what, sizeof(what), "one alias of %zu pages (%s, %.2f ms to make, GPU read of its last page %s)", pages,
                      a.buffer ? "made" : "NOT made", made_ms, ok ? "done" : "not done");
        report(what);
        a.release();
    }
    g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
    submit();
    Sleep(1500);
    report("after releasing them");
}

int main(int argc, char** argv) {
    HMODULE host = LoadLibraryA("bx_host.dll");
    auto init = host ? reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_init"))) : nullptr;
    g_stats = host ? reinterpret_cast<StatsFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_stats"))) : nullptr;
    if (!init || init() != 0 || !g_stats) {
        std::printf("FAIL: bx_host\n");
        return 1;
    }
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    g_reserve = reinterpret_cast<ReserveFn>(reinterpret_cast<void*>(GetProcAddress(kb, "VirtualAlloc2")));
    g_map = reinterpret_cast<MapFn>(reinterpret_cast<void*>(GetProcAddress(kb, "MapViewOfFile3")));
    g_unmap = reinterpret_cast<UnmapFn>(reinterpret_cast<void*>(GetProcAddress(kb, "UnmapViewOfFile2")));
    if (!g_reserve || !g_map || !g_unmap) {
        std::printf("FAIL: placeholder calls unavailable\n");
        return 1;
    }
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_dev)))) {
        std::printf("FAIL: D3D12 device\n");
        return 1;
    }
    const HRESULT qi = g_dev->QueryInterface(kIidDevice13, reinterpret_cast<void**>(&g_dev13));
    std::printf("INFO: ID3D12Device13: hr 0x%08lx\n", static_cast<unsigned long>(qi));
    if (FAILED(qi) || !g_dev13) {
        std::printf("RESULT: the host has no ID3D12Device13; import by address and size is not available\n");
        return 2;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_queue));
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&g_alloc));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                             reinterpret_cast<void**>(&g_list));
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_upload = committed(D3D12_HEAP_TYPE_UPLOAD, kStaging, D3D12_RESOURCE_STATE_GENERIC_READ);
    g_readback = committed(D3D12_HEAP_TYPE_READBACK, kStaging, D3D12_RESOURCE_STATE_COPY_DEST);
    g_upload->Map(0, nullptr, reinterpret_cast<void**>(&g_up));
    g_readback->Map(0, nullptr, reinterpret_cast<void**>(&g_rb));
    g_list->CopyBufferRegion(g_readback, 0, g_upload, 0, 16);
    submit();

    const int which = argc > 1 ? std::atoi(argv[1]) : 0;
    if (which == 0) behaviour();
    else if (which == 1) read_only();
    else costs();
    std::printf("RESULT: %d failed\n", g_failed);
    return g_failed ? 1 : 0;
}
