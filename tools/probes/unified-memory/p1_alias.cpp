// Probe P1 (Milestone 0): can pages of a D3D12 heap be mapped a second time at an address inside a
// Wine section view, so that CPU code using that address and the GPU share one memory?
// Standalone and synthetic: no title, no GDK material. Prints one line per check.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

static int g_fail = 0;
#define CHECK(ok, ...)                                  \
    do {                                                \
        std::printf("%s: ", (ok) ? "PASS" : "FAIL");    \
        std::printf(__VA_ARGS__);                       \
        std::printf("\n");                              \
        if (!(ok)) ++g_fail;                            \
        std::fflush(stdout);                            \
    } while (0)

using InitFn = LONG (*)(void);
using AliasFn = int (*)(void*, void*, uint64_t, int*, int*);
using StatsFn = int (*)(uint64_t*);
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

static ID3D12Device* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;

static bool submit() {
    g_list->Close();
    ID3D12CommandList* lists[] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_queue->Signal(g_fence, ++g_value);
    g_fence->SetEventOnCompletion(g_value, g_event);
    const bool done = WaitForSingleObject(g_event, 20000) == WAIT_OBJECT_0;
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    return done;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 size) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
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

static bool readable(const void* p) {
    uint8_t byte = 0;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), p, &byte, 1, &got) && got == 1;
}

int main() {
    constexpr UINT64 kHeap = 64ull << 20, kPage = 64 * 1024;
    // --- the native helper ---
    HMODULE host = LoadLibraryA("bx_host.dll");
    CHECK(host != nullptr, "bx_host.dll loaded (error %lu)", host ? 0ul : GetLastError());
    if (!host) return 1;
    auto init = reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_init")));
    auto alias = reinterpret_cast<AliasFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_alias")));
    auto stats = reinterpret_cast<StatsFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_stats")));
    const LONG st = init ? init() : -1;
    CHECK(st == 0, "native half reached through Wine's unix call (status 0x%08lx)", static_cast<unsigned long>(st));
    if (st != 0) return 1;
    uint64_t s0[5] = {}, s1[5] = {}, s2[5] = {};
    stats(s0);
    std::printf("INFO: process page size %llu, host page size %llu, footprint %llu MiB\n", (unsigned long long)s0[3],
                (unsigned long long)s0[4], (unsigned long long)(s0[0] >> 20));

    // --- a CPU-visible D3D12 heap with one buffer over all of it ---
    HMODULE d3d12 = LoadLibraryA("d3d12.dll");
    auto create = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12CreateDevice")));
    if (!create || FAILED(create(nullptr, D3D_FEATURE_LEVEL_12_0, __uuidof(ID3D12Device), reinterpret_cast<void**>(&g_dev)))) {
        CHECK(false, "D3D12 device");
        return 1;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g_dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_queue));
    g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&g_alloc));
    g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                             reinterpret_cast<void**>(&g_list));
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_fence));
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = kHeap;
    hd.Properties.Type = D3D12_HEAP_TYPE_CUSTOM;
    hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    ID3D12Heap* heap = nullptr;
    HRESULT hr = g_dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    CHECK(SUCCEEDED(hr) && heap, "CPU-visible heap of 64 MiB (hr 0x%08lx)", static_cast<unsigned long>(hr));
    ID3D12Resource* whole = nullptr;
    const D3D12_RESOURCE_DESC wd = buffer_desc(kHeap);
    hr = heap ? g_dev->CreatePlacedResource(heap, 0, &wd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                            reinterpret_cast<void**>(&whole))
              : E_FAIL;
    uint8_t* H = nullptr;
    if (whole) whole->Map(0, nullptr, reinterpret_cast<void**>(&H));
    CHECK(H != nullptr, "heap-wide buffer mapped at %p (hr 0x%08lx)", static_cast<void*>(H), static_cast<unsigned long>(hr));
    if (!H) return 1;
    CHECK((reinterpret_cast<uintptr_t>(H) & 0x3FFF) == 0, "heap base is 16 KiB aligned (low bits 0x%llx)",
          (unsigned long long)(reinterpret_cast<uintptr_t>(H) & 0xFFFF));
    stats(s1);

    // --- a title-style slot: placeholder, section view (reserved, then committed), as xmem makes them ---
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    auto va2 = reinterpret_cast<VirtualAlloc2Fn>(reinterpret_cast<void*>(GetProcAddress(kb, "VirtualAlloc2")));
    auto mv3 = reinterpret_cast<MapViewOfFile3Fn>(reinterpret_cast<void*>(GetProcAddress(kb, "MapViewOfFile3")));
    auto um2 = reinterpret_cast<UnmapViewOfFile2Fn>(reinterpret_cast<void*>(GetProcAddress(kb, "UnmapViewOfFile2")));
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, 0, 1 << 20, nullptr);
    auto* base = static_cast<uint8_t*>(va2(GetCurrentProcess(), nullptr, 1 << 20, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    CHECK(section && base, "section and 1 MiB placeholder at %p", static_cast<void*>(base));
    uint8_t* V0 = base;
    uint8_t* V1 = base + kPage;
    VirtualFree(V0, kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    VirtualFree(V1, kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    bool ok = mv3(section, GetCurrentProcess(), V0, 0, kPage, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == V0 &&
              VirtualAlloc(V0, kPage, MEM_COMMIT, PAGE_READWRITE) == V0;
    ok = ok && mv3(section, GetCurrentProcess(), V1, kPage, kPage, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == V1 &&
         VirtualAlloc(V1, kPage, MEM_COMMIT, PAGE_READWRITE) == V1;
    CHECK(ok, "two 64 KiB section views mapped over the placeholder");
    if (!ok) return 1;
    std::memcpy(V0, "SECTION0", 8);

    // --- the overlay ---
    uint8_t* P = H + 3 * kPage;   // heap page 3
    std::memcpy(P, "HEAPPAGE", 8);
    int cur = 0, max = 0;
    int kr = alias(V0, P, kPage, &cur, &max);
    CHECK(kr == 0, "mach_vm_remap of a heap page over the view (kr %d, cur prot %d, max prot %d)", kr, cur, max);
    if (kr != 0) return 1;
    CHECK(std::memcmp(V0, "HEAPPAGE", 8) == 0, "the view now shows the heap page's bytes");
    std::memcpy(V0 + 16, "VIAVIEW!", 8);
    CHECK(std::memcmp(P + 16, "VIAVIEW!", 8) == 0, "a CPU write through the view lands in the heap page");

    // --- the GPU sees CPU writes made through the view, and the view sees GPU writes ---
    ID3D12Resource* readback = committed(D3D12_HEAP_TYPE_READBACK, 4096, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource* upload = committed(D3D12_HEAP_TYPE_UPLOAD, 4096, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint32_t* rb = nullptr;
    uint32_t* up = nullptr;
    readback->Map(0, nullptr, reinterpret_cast<void**>(&rb));
    upload->Map(0, nullptr, reinterpret_cast<void**>(&up));
    bool gpu_reads = true, gpu_writes = true;
    for (uint32_t round = 0; round < 8; ++round) {
        const uint32_t v = 0xC0DE0000u + round;
        std::memcpy(V0 + 256, &v, 4);
        g_list->CopyBufferRegion(readback, 0, whole, 3 * kPage + 256, 4);
        gpu_reads = submit() && rb[0] == v && gpu_reads;
        up[0] = 0xFEED0000u + round;
        g_list->CopyBufferRegion(whole, 3 * kPage + 512, upload, 0, 4);
        uint32_t got = 0;
        const bool done = submit();
        std::memcpy(&got, V0 + 512, 4);
        gpu_writes = done && got == 0xFEED0000u + round && gpu_writes;
    }
    CHECK(gpu_reads, "GPU reads what the CPU wrote through the view (8 rounds, no Map/Unmap)");
    CHECK(gpu_writes, "the view shows what the GPU wrote (8 rounds)");

    // --- Windows calls on the overlaid view ---
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    GetTempFileNameW(dir, L"bxp", 0, path);
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    char pattern[4096];
    for (int i = 0; i < 4096; ++i) pattern[i] = static_cast<char>(i * 7 + 1);
    DWORD n = 0;
    WriteFile(f, pattern, sizeof(pattern), &n, nullptr);
    SetFilePointer(f, 0, nullptr, FILE_BEGIN);
    const BOOL rd = ReadFile(f, V0 + 8192, sizeof(pattern), &n, nullptr);
    CHECK(rd && n == sizeof(pattern) && std::memcmp(P + 8192, pattern, sizeof(pattern)) == 0,
          "ReadFile into the view succeeds and the bytes are in the heap page (ok %d, %lu bytes, error %lu)", rd, n, rd ? 0ul : GetLastError());
    CloseHandle(f);
    DWORD old = 0;
    const BOOL p1 = VirtualProtect(V0, kPage, PAGE_NOACCESS, &old);
    const bool blocked = !readable(V0);
    const BOOL p2 = VirtualProtect(V0, kPage, PAGE_READWRITE, &old);
    CHECK(p1 && blocked && p2 && std::memcmp(V0, "HEAPPAGE", 8) == 0, "VirtualProtect: no access, then read-write again with the heap bytes intact");
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(V0, &mbi, sizeof(mbi));
    CHECK(mbi.State == MEM_COMMIT && mbi.Type == MEM_MAPPED, "VirtualQuery still reports a committed mapped view (state 0x%lx type 0x%lx)", mbi.State, mbi.Type);

    // --- one heap page at two addresses ---
    kr = alias(V1, P, kPage, &cur, &max);
    std::memcpy(V0 + 1024, "TWOVIEWS", 8);
    CHECK(kr == 0 && std::memcmp(V1 + 1024, "TWOVIEWS", 8) == 0, "a second view of the same heap page shows writes made through the first");

    // --- many overlays ---
    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    int bad = 0;
    for (int i = 0; i < 10000; ++i) bad += alias(V1, H + (static_cast<UINT64>(i) % 1000) * kPage, kPage, nullptr, nullptr) != 0;
    QueryPerformanceCounter(&t1);
    const double us = 1e6 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart) / 10000.0;
    CHECK(bad == 0, "10,000 overlays of one slot onto different heap pages: %.1f microseconds each", us);

    // --- unmapping gives the slot back and leaves the heap alone ---
    const BOOL un = um2(GetCurrentProcess(), V0, MEM_PRESERVE_PLACEHOLDER);
    CHECK(un && !readable(V0) && std::memcmp(P, "HEAPPAGE", 8) == 0, "unmapping the view restores the placeholder; the heap page keeps its bytes");
    ok = mv3(section, GetCurrentProcess(), V0, 0, kPage, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == V0 &&
         VirtualAlloc(V0, kPage, MEM_COMMIT, PAGE_READWRITE) == V0;
    CHECK(ok && std::memcmp(V0, "SECTION0", 8) == 0, "mapping the section there again shows the section's own bytes");

    // --- what it costs ---
    for (UINT64 i = 0; i < kHeap; i += 4096) H[i] = 1;   // touch the whole heap
    g_list->CopyBufferRegion(readback, 0, whole, 0, 4);
    submit();
    stats(s2);
    std::printf("INFO: footprint MiB: start %llu, heap created %llu, heap touched and used %llu; system wired pages: %llu -> %llu -> %llu\n",
                (unsigned long long)(s0[0] >> 20), (unsigned long long)(s1[0] >> 20), (unsigned long long)(s2[0] >> 20),
                (unsigned long long)s0[2], (unsigned long long)s1[2], (unsigned long long)s2[2]);
    std::printf("RESULT: %d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
