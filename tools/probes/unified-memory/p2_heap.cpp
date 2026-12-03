// Probe P2 (Milestone 0): how the host layer's heaps behave and what they cost.
// Standalone and synthetic. Footprint figures are the process's phys_footprint, read through bx_host.
#include <windows.h>
#include <d3d12.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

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
using StatsFn = int (*)(uint64_t*);
static StatsFn g_stats;
static ID3D12Device* g_dev;
static ID3D12CommandQueue* g_queue;
static ID3D12CommandAllocator* g_alloc;
static ID3D12GraphicsCommandList* g_list;
static ID3D12Fence* g_fence;
static UINT64 g_value;
static HANDLE g_event;

static double footprint_mib() {
    uint64_t s[5] = {};
    g_stats(s);
    return static_cast<double>(s[0]) / (1024.0 * 1024.0);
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

static D3D12_HEAP_PROPERTIES cpu_visible() {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_CUSTOM;
    hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    return hp;
}

static ID3D12Heap* heap_of(UINT64 size) {
    D3D12_HEAP_DESC hd{};
    hd.SizeInBytes = size;
    hd.Properties = cpu_visible();
    ID3D12Heap* heap = nullptr;
    g_dev->CreateHeap(&hd, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    return heap;
}

static ID3D12Resource* placed(ID3D12Heap* heap, UINT64 offset, UINT64 size, HRESULT* hr) {
    const D3D12_RESOURCE_DESC d = buffer_desc(size);
    ID3D12Resource* r = nullptr;
    *hr = g_dev->CreatePlacedResource(heap, offset, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r));
    return r;
}

int main() {
    HMODULE host = LoadLibraryA("bx_host.dll");
    auto init = host ? reinterpret_cast<InitFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_init"))) : nullptr;
    g_stats = host ? reinterpret_cast<StatsFn>(reinterpret_cast<void*>(GetProcAddress(host, "bx_host_stats"))) : nullptr;
    if (!init || init() != 0 || !g_stats) {
        CHECK(false, "bx_host");
        return 1;
    }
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

    // A readback buffer placed in a small CPU-visible heap of its own, so the cost figures below are
    // not mixed with the host's pools for committed resources.
    ID3D12Heap* rb_heap = heap_of(1 << 20);
    HRESULT hr = S_OK;
    ID3D12Resource* readback = placed(rb_heap, 0, 1 << 20, &hr);
    uint8_t* rb = nullptr;
    if (readback) readback->Map(0, nullptr, reinterpret_cast<void**>(&rb));
    CHECK(rb != nullptr, "readback buffer placed in its own CPU-visible heap (hr 0x%08lx)", static_cast<unsigned long>(hr));
    if (!rb) return 1;
    g_list->CopyBufferRegion(readback, 4096, readback, 0, 16);   // first GPU use of the device
    submit();
    const double f_base = footprint_mib();

    // --- A. residency of a heap ---
    constexpr UINT64 kHeap = 64ull << 20, kPage = 64 * 1024;
    ID3D12Heap* heap = heap_of(kHeap);
    const double f_created = footprint_mib();
    ID3D12Resource* whole = heap ? placed(heap, 0, kHeap, &hr) : nullptr;
    uint8_t* H = nullptr;
    if (whole) whole->Map(0, nullptr, reinterpret_cast<void**>(&H));
    CHECK(H != nullptr, "64 MiB heap with a heap-wide buffer");
    if (!H) return 1;
    const double f_mapped = footprint_mib();
    std::memcpy(H + 5 * kPage, "ONEPAGE!", 8);
    g_list->CopyBufferRegion(readback, 0, whole, 5 * kPage, 8);
    const bool used = submit() && std::memcmp(rb, "ONEPAGE!", 8) == 0;
    const double f_used = footprint_mib();
    CHECK(used, "one page of the heap written and read by the GPU");
    std::printf("INFO: footprint MiB: baseline %.0f; heap created %+.0f; buffer mapped %+.0f; one page used by the GPU %+.0f\n", f_base,
                f_created - f_base, f_mapped - f_base, f_used - f_base);
    for (UINT64 i = 0; i < kHeap; i += 4096) H[i] = 1;
    g_list->CopyBufferRegion(readback, 0, whole, 7 * kPage, 8);
    submit();
    const double f_touched = footprint_mib();
    std::printf("INFO: after touching every page of the heap: %+.0f MiB over baseline\n", f_touched - f_base);

    // --- B. buffers placed at fine offsets, overlapping the heap-wide buffer ---
    const UINT64 offsets[] = {kPage * 9, kPage * 9 + 4096, kPage * 9 + 256, kPage * 9 + 16, kPage * 9 + 4};
    for (UINT64 off : offsets) {
        char text[8];
        std::snprintf(text, sizeof(text), "o%05x", static_cast<unsigned>(off & 0xFFFFF));
        std::memcpy(H + off, text, 8);
        ID3D12Resource* small = placed(heap, off, 4096, &hr);
        bool same = false;
        if (small) {
            std::memset(rb, 0, 16);
            g_list->CopyBufferRegion(readback, 0, small, 0, 8);
            same = submit() && std::memcmp(rb, text, 8) == 0;
            small->Release();
        }
        std::printf("%s: buffer placed at heap offset 64 KiB*9 + %llu: hr 0x%08lx, its first bytes are the heap's bytes there: %s\n",
                    small && same ? "PASS" : "INFO", (unsigned long long)(off - kPage * 9), static_cast<unsigned long>(hr),
                    small ? (same ? "yes" : "NO") : "not created");
    }
    std::fflush(stdout);

    // --- C. releasing the heap ---
    whole->Unmap(0, nullptr);
    whole->Release();
    heap->Release();
    g_list->CopyBufferRegion(readback, 4096, readback, 0, 16);
    submit();
    Sleep(1500);
    const double f_released = footprint_mib();
    std::printf("INFO: after releasing the heap: %+.0f MiB over baseline\n", f_released - f_base);

    // --- C2. how the footprint moves as more heaps are made and used ---
    {
        std::vector<ID3D12Heap*> heaps;
        std::vector<ID3D12Resource*> buffers;
        const double f0 = footprint_mib();
        std::printf("INFO: footprint over this point as 64 MiB heaps are made, each touched in full and used once by the GPU:");
        for (int i = 0; i < 10; ++i) {
            ID3D12Heap* h = heap_of(kHeap);
            ID3D12Resource* b = h ? placed(h, 0, kHeap, &hr) : nullptr;
            uint8_t* p = nullptr;
            if (b) b->Map(0, nullptr, reinterpret_cast<void**>(&p));
            if (!p) break;
            for (UINT64 k = 0; k < kHeap; k += 4096) p[k] = 1;
            g_list->CopyBufferRegion(readback, 0, b, 0, 8);
            submit();
            heaps.push_back(h);
            buffers.push_back(b);
            std::printf(" %+.0f", footprint_mib() - f0);
        }
        std::printf(" MiB\n");
        for (size_t i = 0; i < heaps.size(); ++i) {
            buffers[i]->Release();
            heaps[i]->Release();
        }
        g_list->CopyBufferRegion(readback, 4096, readback, 0, 16);
        submit();
        Sleep(1500);
        std::printf("INFO: after releasing those heaps: %+.0f MiB\n", footprint_mib() - f0);
    }

    // --- D. what many small committed buffers cost ---
    constexpr int kCount = 50000;
    std::vector<ID3D12Resource*> small(kCount, nullptr);
    const D3D12_HEAP_PROPERTIES hp = cpu_visible();
    const D3D12_RESOURCE_DESC sd = buffer_desc(240);
    int made = 0;
    const double f_before = footprint_mib();
    for (int i = 0; i < kCount; ++i) {
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                  reinterpret_cast<void**>(&small[i])))) break;
        void* p = nullptr;
        if (SUCCEEDED(small[i]->Map(0, nullptr, &p)) && p) std::memset(p, 0x5A, 240);
        ++made;
    }
    if (made) {
        g_list->CopyBufferRegion(readback, 0, small[made - 1], 0, 16);
        submit();
    }
    const double f_small = footprint_mib();
    std::printf("INFO: %d committed 240-byte buffers (mapped and written): %+.0f MiB, %.1f KiB each\n", made, f_small - f_before,
                made ? (f_small - f_before) * 1024.0 / made : 0.0);
    for (int i = 0; i < made; ++i) small[i]->Release();
    g_list->CopyBufferRegion(readback, 4096, readback, 0, 16);
    submit();
    Sleep(1500);
    std::printf("INFO: after releasing them: %+.0f MiB over the figure before they were made\n", footprint_mib() - f_before);
    std::printf("RESULT: %d failed\n", g_fail);
    return g_fail ? 1 : 0;
}
