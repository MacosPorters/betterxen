/*
 * Descriptor heaps at title-visible addresses (ADR 0009).
 *
 * On the console a descriptor handle is an address: the runtime allocates a heap's storage as a
 * GPU allocation through XMemAlloc (object type Resource, allocator D3D), so a title's allocation
 * hooks can place it in the title's own memory, and handles are base + index * descriptor size,
 * with the console's sizes (32 bytes CBV/SRV/UAV, 16 sampler, 112 RTV, 128 DSV).
 *
 * Here each heap has that title-visible storage (allocated the same way, so the title's hooks
 * see the same request) and a host D3D12 heap. Title handles are translated to host handles by
 * index. The storage is not interpreted: descriptors a title writes there inline (titles built
 * with D3DCOMPILE_NO_DEBUG) are not translated, and ID3D12Device's m_OutOfLineFlags keeps the
 * other titles' descriptor writes on the out-of-line path, which reaches the host heap.
 */
#include "xbox_facade.h"

#include "console_pipelines.h"
#include "title_memory.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

extern "C" __declspec(dllimport) PVOID WINAPI XMemAlloc(SIZE_T size, ULONGLONG attributes);
extern "C" __declspec(dllimport) VOID WINAPI XMemFree(PVOID address, ULONGLONG attributes);

namespace {

constexpr ULONGLONG kObjectTypeResource = 4;     // D3D12 XMemAlloc object types: GPU "Resource"
constexpr ULONGLONG kAllocatorIdD3D = 128ull << 16;   // XALLOC_ATTRIBUTES.AllocatorId, bits 16-23

struct Heap {
    uintptr_t base;
    UINT count;       // descriptors the title sees
    UINT ring;        // host descriptors past them (console_descriptors.cpp array slices)
    UINT xbox_size;
    ID3D12DescriptorHeap* host;    // not owned: the Xbox object owns the reference
    SIZE_T host_cpu;
    UINT64 host_gpu;
    UINT host_increment;
    ULONGLONG attributes;
};

std::mutex g_lock;
Heap* g_heaps = nullptr;
size_t g_count = 0;
size_t g_capacity = 0;

bool add(const Heap& heap) {
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_count == g_capacity) {
        const size_t capacity = g_capacity ? g_capacity * 2 : 32;
        auto* grown = new (std::nothrow) Heap[capacity];
        if (!grown) return false;
        for (size_t i = 0; i < g_count; ++i) grown[i] = g_heaps[i];
        delete[] g_heaps;
        g_heaps = grown;
        g_capacity = capacity;
    }
    g_heaps[g_count++] = heap;
    return true;
}

// Per host command list: the descriptor counts of the CBV/SRV/UAV and sampler heaps it has bound
// (0 when none), for translated shaders that index the heaps directly (#715).
std::mutex g_bound_lock;
std::unordered_map<const void*, std::array<UINT, 2>> g_bound;

const Heap* find_locked(uintptr_t address) {
    for (size_t i = 0; i < g_count; ++i) {
        const Heap& h = g_heaps[i];
        if (address >= h.base && address < h.base + static_cast<uintptr_t>(h.count) * h.xbox_size) return &h;
    }
    return nullptr;
}

void log_untranslated(const char* what, uint64_t value) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) >= 8) return;   // the first few are enough to see the pattern
    char detail[96];
    std::snprintf(detail, sizeof(detail), "%s 0x%llx is in no title descriptor heap", what,
                  static_cast<unsigned long long>(value));
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "descriptor_untranslated", detail);
}

} // namespace

bool bx_xbox_descriptor_ring(uint64_t address, BxDescriptorRing* out) {
    std::lock_guard<std::mutex> guard(g_lock);
    const Heap* h = find_locked(static_cast<uintptr_t>(address));
    if (!h || !h->ring || !h->host_gpu) return false;
    *out = BxDescriptorRing{h->host, h->count, h->ring, h->host_cpu, h->host_gpu, h->host_increment};
    return true;
}

bool bx_xbox_title_descriptors(uint64_t address, UINT count, UINT stride) {
    std::lock_guard<std::mutex> guard(g_lock);
    const Heap* h = find_locked(static_cast<uintptr_t>(address));
    return h && h->xbox_size == stride && (address - h->base) % stride == 0 &&
           count <= h->count - (address - h->base) / stride;
}

UINT bx_xbox_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE type) {
    switch (type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: return 32;
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: return 16;
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: return 112;
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: return 128;
    default: return 32;
    }
}

D3D12_CPU_DESCRIPTOR_HANDLE bx_xbox_host_cpu_handle(D3D12_CPU_DESCRIPTOR_HANDLE title) {
    if (!title.ptr) return title;
    std::lock_guard<std::mutex> guard(g_lock);
    if (const Heap* h = find_locked(title.ptr)) {
        return {h->host_cpu + (title.ptr - h->base) / h->xbox_size * h->host_increment};
    }
    log_untranslated("CPU descriptor handle", title.ptr);
    return title;
}

D3D12_GPU_DESCRIPTOR_HANDLE bx_xbox_host_gpu_handle(D3D12_GPU_DESCRIPTOR_HANDLE title) {
    if (!title.ptr) return title;
    std::lock_guard<std::mutex> guard(g_lock);
    if (const Heap* h = find_locked(static_cast<uintptr_t>(title.ptr))) {
        if (h->host_gpu) return {h->host_gpu + (title.ptr - h->base) / h->xbox_size * h->host_increment};
    }
    log_untranslated("GPU descriptor handle", title.ptr);
    return title;
}

void bx_xbox_list_heap_counts(ID3D12GraphicsCommandList* list, UINT counts[2]) {
    std::lock_guard<std::mutex> guard(g_bound_lock);
    const auto it = g_bound.find(list);
    counts[0] = it == g_bound.end() ? 0 : it->second[0];
    counts[1] = it == g_bound.end() ? 0 : it->second[1];
}

void bx_xbox_list_heaps_forget(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> guard(g_bound_lock);
    g_bound.erase(list);
}

void bx_xbox_descriptor_heap_forget(IUnknown* host) {
    Heap gone{};
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            if (static_cast<IUnknown*>(g_heaps[i].host) == host) {
                gone = g_heaps[i];
                g_heaps[i] = g_heaps[--g_count];
                break;
            }
        }
    }
    if (gone.base && gone.xbox_size == bx_xbox_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
        bx_console_forget_sampler_slots(gone.base, UINT64{gone.count} * gone.xbox_size);
    }
    if (gone.ring) bx_console_forget_array_ring(gone.host);
    if (gone.base) XMemFree(reinterpret_cast<void*>(gone.base), gone.attributes);
}

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_descriptor_heap(void* self, const D3D12_DESCRIPTOR_HEAP_DESC* desc,
                                                                REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateDescriptorHeap");
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    ID3D12DescriptorHeap* host = nullptr;
    // A shader-visible CBV/SRV/UAV heap gets a ring of host descriptors past the title's, for the
    // array slices of translated draws that index their tables (console_descriptors.cpp).
    UINT ring = desc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
                        (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
                    ? bx_console_array_ring_size()
                    : 0;
    D3D12_DESCRIPTOR_HEAP_DESC host_desc = *desc;
    host_desc.NumDescriptors += ring;
    HRESULT hr = device->CreateDescriptorHeap(&host_desc, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&host));
    if (ring && (FAILED(hr) || !host)) {
        // The host may not hold that many shader-visible descriptors: the title's heap without a ring,
        // whose tables translated work then cannot index (logged when bound, console_array_slice).
        char why[160];
        std::snprintf(why, sizeof(why), "the host refused %u + %u descriptors (hr=0x%08lx); the heap is made without an array-slice ring",
                      desc->NumDescriptors, ring, static_cast<unsigned long>(hr));
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "descriptor_heap_ring", why);
        if (host) host->Release();
        host = nullptr;
        ring = 0;
        hr = device->CreateDescriptorHeap(desc, __uuidof(ID3D12DescriptorHeap), reinterpret_cast<void**>(&host));
    }
    if (FAILED(hr) || !host) return FAILED(hr) ? hr : E_FAIL;

    const UINT size = bx_xbox_descriptor_size(desc->Type);
    const ULONGLONG attributes = kObjectTypeResource | kAllocatorIdD3D;
    void* storage = XMemAlloc(static_cast<SIZE_T>(desc->NumDescriptors) * size, attributes);
    char detail[200];
    std::snprintf(detail, sizeof(detail), "type=%d count=%u xbox_size=%u flags=0x%x title_base=%p ring=%u",
                  static_cast<int>(desc->Type), desc->NumDescriptors, size, static_cast<unsigned>(desc->Flags), storage, ring);
    bx_log_emit(storage ? BX_LOG_INFO : BX_LOG_WARN, "d3d12_xs", "descriptor_heap", detail);
    if (!storage) {
        host->Release();
        return E_OUTOFMEMORY;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    host->GetCPUDescriptorHandleForHeapStart(&cpu);
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    if (desc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) host->GetGPUDescriptorHandleForHeapStart(&gpu);
    const Heap heap{reinterpret_cast<uintptr_t>(storage), desc->NumDescriptors, ring, size, host, cpu.ptr, gpu.ptr,
                    device->GetDescriptorHandleIncrementSize(desc->Type), attributes};
    if (!add(heap)) {
        XMemFree(storage, attributes);
        host->Release();
        return E_OUTOFMEMORY;
    }
    *ppv = host;
    return bx_xbox_wrap_result(S_OK, riid, ppv);
}

void STDMETHODCALLTYPE bx_xbox_list_set_descriptor_heaps(void* self, UINT count, ID3D12DescriptorHeap* const* heaps) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetDescriptorHeaps");
    BxXboxUnwrapArray<ID3D12DescriptorHeap> hosts(heaps, count);
    if (!hosts.ok()) return;
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    // A heap type left out of the call is no longer bound: its count is 0.
    std::array<UINT, 2> counts{};
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (UINT i = 0; i < count && hosts.data(); ++i) {
            for (size_t j = 0; j < g_count; ++j) {
                if (g_heaps[j].host != hosts.data()[i]) continue;
                if (g_heaps[j].xbox_size == bx_xbox_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
                    counts[0] = g_heaps[j].count;
                } else if (g_heaps[j].xbox_size == bx_xbox_descriptor_size(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
                    counts[1] = g_heaps[j].count;
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> guard(g_bound_lock);
        g_bound[list] = counts;
    }
    list->SetDescriptorHeaps(count, hosts.data());
}

UINT STDMETHODCALLTYPE bx_xbox_device_get_descriptor_handle_increment_size(void*, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    return bx_xbox_descriptor_size(type);
}

D3D12_CPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE bx_xbox_heap_cpu_start(void* self) {
    auto* host = bx_xbox_host<ID3D12DescriptorHeap>(self);
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        if (g_heaps[i].host == host) return {g_heaps[i].base};
    }
    return {0};
}

D3D12_DESCRIPTOR_HEAP_DESC* STDMETHODCALLTYPE bx_xbox_heap_get_desc(void* self, D3D12_DESCRIPTOR_HEAP_DESC* out) {
    BX_D3D_TRACE("XboxDescriptorHeap", "GetDesc");
    auto* host = bx_xbox_host<ID3D12DescriptorHeap>(self);
    *out = host->GetDesc();
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        if (g_heaps[i].host == host) out->NumDescriptors = g_heaps[i].count;
    }
    return out;
}

D3D12_GPU_DESCRIPTOR_HANDLE STDMETHODCALLTYPE bx_xbox_heap_gpu_start(void* self) {
    // On the console the GPU handle of a heap is the same address as its CPU handle.
    return {bx_xbox_heap_cpu_start(self).ptr};
}

void STDMETHODCALLTYPE bx_xbox_device_create_constant_buffer_view(void* self, const D3D12_CONSTANT_BUFFER_VIEW_DESC* desc,
                                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateConstantBufferView");
    D3D12_CONSTANT_BUFFER_VIEW_DESC host_desc{};
    if (desc) {
        host_desc = *desc;
        host_desc.BufferLocation = bx_xbox_host_gpu_va(desc->BufferLocation);
    }
    bx_xbox_host<ID3D12Device>(self)->CreateConstantBufferView(desc ? &host_desc : nullptr, bx_xbox_host_cpu_handle(dest));
    if (desc) bx_console_mark_cbv(dest.ptr, desc->BufferLocation, host_desc);
    if (desc && desc->BufferLocation) bx_xbox_survey_cbv(desc->BufferLocation, false);   // diagnostic
}

void STDMETHODCALLTYPE bx_xbox_device_copy_descriptors(void* self, UINT dest_ranges, const D3D12_CPU_DESCRIPTOR_HANDLE* dest_starts,
                                                       const UINT* dest_sizes, UINT src_ranges,
                                                       const D3D12_CPU_DESCRIPTOR_HANDLE* src_starts, const UINT* src_sizes,
                                                       D3D12_DESCRIPTOR_HEAP_TYPE type) {
    BX_D3D_TRACE("XboxDevice", "CopyDescriptors");
    auto* dst = new (std::nothrow) D3D12_CPU_DESCRIPTOR_HANDLE[dest_ranges + src_ranges + 1];
    if (!dst) return;
    D3D12_CPU_DESCRIPTOR_HANDLE* src = dst + dest_ranges;
    for (UINT i = 0; i < dest_ranges; ++i) dst[i] = bx_xbox_host_cpu_handle(dest_starts[i]);
    for (UINT i = 0; i < src_ranges; ++i) src[i] = bx_xbox_host_cpu_handle(src_starts[i]);
    bx_xbox_host<ID3D12Device>(self)->CopyDescriptors(dest_ranges, dst, dest_sizes, src_ranges, src, src_sizes, type);
    delete[] dst;
    if ((type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) &&
        dest_starts && src_starts) {
        const UINT stride = bx_xbox_descriptor_size(type);
        // Descriptor by descriptor across the two range lists; a missing size array means 1 each.
        UINT di = 0, dn = 0, si = 0, sn = 0;
        while (di < dest_ranges && si < src_ranges) {
            bx_console_copy_title(dest_starts[di].ptr + UINT64{stride} * dn, src_starts[si].ptr + UINT64{stride} * sn, 1, stride);
            if (++dn >= (dest_sizes ? dest_sizes[di] : 1u)) {
                ++di;
                dn = 0;
            }
            if (++sn >= (src_sizes ? src_sizes[si] : 1u)) {
                ++si;
                sn = 0;
            }
        }
    }
}

void STDMETHODCALLTYPE bx_xbox_device_copy_descriptors_simple(void* self, UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest,
                                                             D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type) {
    BX_D3D_TRACE("XboxDevice", "CopyDescriptorsSimple");
    bx_xbox_host<ID3D12Device>(self)->CopyDescriptorsSimple(count, bx_xbox_host_cpu_handle(dest), bx_xbox_host_cpu_handle(src), type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) {
        bx_console_copy_title(dest.ptr, src.ptr, count, bx_xbox_descriptor_size(type));
    }
}

void STDMETHODCALLTYPE bx_xbox_list_om_set_render_targets(void* self, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
                                                          BOOL single_range, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "OMSetRenderTargets");
    D3D12_CPU_DESCRIPTOR_HANDLE host_rtvs[8] = {};
    const UINT n = count > 8 ? 8 : count;
    for (UINT i = 0; rtvs && i < (single_range ? 1u : n); ++i) host_rtvs[i] = bx_xbox_host_cpu_handle(rtvs[i]);
    const D3D12_CPU_DESCRIPTOR_HANDLE host_dsv = dsv ? bx_xbox_host_cpu_handle(*dsv) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    // Diagnostic: with a single range only the first view is known here; the others are not marked.
    for (UINT i = 0; rtvs && i < (single_range ? 1u : n); ++i) bx_xbox_note_target_bound(host_rtvs[i].ptr);
    if (dsv) bx_xbox_note_target_bound(host_dsv.ptr);
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->OMSetRenderTargets(n, rtvs ? host_rtvs : nullptr, single_range,
                                                                       dsv ? &host_dsv : nullptr);
    bx_console_list_targets(bx_xbox_host<ID3D12GraphicsCommandList>(self), n, rtvs ? host_rtvs : nullptr, single_range,
                            dsv ? &host_dsv : nullptr);
}

namespace {

/* On the console a GPU virtual address is the title's own address, so a title can bind index and
 * vertex data that lives in plain title memory, with no Direct3D resource created for it.
 * bx_xbox_bind_title_memory (placed_x.cpp) gives such a range a host buffer and has it refreshed
 * when the list is submitted. When that is not possible (the memory is not readable, or no
 * buffer could be made) the address must still not reach the host: it is not a host address,
 * and a host can dereference the buffer it fails to find (a null read under IASetIndexBuffer
 * was observed).
 * The binding is then left empty and logged as unimplemented; the first few are logged with
 * their details. */
void note_unbacked(const char* what, D3D12_GPU_VIRTUAL_ADDRESS address, UINT size, const char* stub) {
    static std::atomic<uint32_t> noted{0};
    if (noted.fetch_add(1) < 8) {
        char detail[128];
        std::snprintf(detail, sizeof(detail), "%s at 0x%llx (%u bytes) cannot get a host buffer; the binding is left empty", what,
                      static_cast<unsigned long long>(address), size);
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "unbacked_buffer", detail);
    }
    BX_STUB_LOG("d3d12_xs.dll", stub);
}

} // namespace

namespace {

/* How much of the title memory at `address` is readable, up to `limit` bytes. */
UINT64 readable_extent(D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 limit) {
    return bx_title_memory_readable_extent(address, limit);
}

/* A root CBV or SRV. A root buffer has no size (a console shader reads it unchecked), so plain
 * title memory behind one gets a host buffer of what is readable there, up to `limit`, copied
 * when the list is submitted: a shader that reads further sees zeros. Only with translated
 * console shaders enabled, the only ones that read such buffers; otherwise the address is
 * translated as before. Returns false when the binding must be left empty. */
bool root_buffer_address(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS address, UINT64 limit, const char* what,
                         const char* stub, D3D12_GPU_VIRTUAL_ADDRESS* host) {
    *host = address;
    if (!address || bx_xbox_try_host_gpu_va(address, host)) return true;
    if (!bx_console_shaders_enabled()) {
        *host = bx_xbox_host_gpu_va(address);
        return true;
    }
    const UINT64 size = readable_extent(address, limit);
    if (size && bx_xbox_bind_title_memory(list, address, size, host)) {
        static std::atomic<uint64_t> bound{0};
        const uint64_t n = ++bound;
        if ((n & (n - 1)) == 0) {
            char detail[128];
            std::snprintf(detail, sizeof(detail), "%s at 0x%llx: %llu bytes of title memory get a host buffer; total=%llu", what,
                          static_cast<unsigned long long>(address), static_cast<unsigned long long>(size),
                          static_cast<unsigned long long>(n));
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "root_buffer", detail);
        }
        return true;
    }
    note_unbacked(what, address, static_cast<UINT>(size), stub);
    return false;
}

constexpr UINT64 kRootSrvBytes = 256 * 1024;   // copied per submission: a prefix of the buffer
constexpr UINT64 kRootCbvBytes = 64 * 1024;    // the largest constant buffer

} // namespace

void STDMETHODCALLTYPE bx_xbox_list_set_graphics_root_shader_resource_view(void* self, UINT param,
                                                                           D3D12_GPU_VIRTUAL_ADDRESS address) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetGraphicsRootShaderResourceView");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    if (root_buffer_address(list, address, kRootSrvBytes, "root SRV", "SetGraphicsRootShaderResourceView(title memory without a host buffer)",
                            &host)) {
        list->SetGraphicsRootShaderResourceView(param, host);
    }
}

void STDMETHODCALLTYPE bx_xbox_list_set_graphics_root_constant_buffer_view(void* self, UINT param,
                                                                           D3D12_GPU_VIRTUAL_ADDRESS address) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetGraphicsRootConstantBufferView");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    if (root_buffer_address(list, address, kRootCbvBytes, "root CBV", "SetGraphicsRootConstantBufferView(title memory without a host buffer)",
                            &host)) {
        list->SetGraphicsRootConstantBufferView(param, host);
    }
}

void STDMETHODCALLTYPE bx_xbox_list_set_compute_root_shader_resource_view(void* self, UINT param,
                                                                          D3D12_GPU_VIRTUAL_ADDRESS address) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetComputeRootShaderResourceView");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    if (root_buffer_address(list, address, kRootSrvBytes, "compute root SRV",
                            "SetComputeRootShaderResourceView(title memory without a host buffer)", &host)) {
        list->SetComputeRootShaderResourceView(param, host);
    }
}

void STDMETHODCALLTYPE bx_xbox_list_set_compute_root_constant_buffer_view(void* self, UINT param,
                                                                          D3D12_GPU_VIRTUAL_ADDRESS address) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SetComputeRootConstantBufferView");
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    if (root_buffer_address(list, address, kRootCbvBytes, "compute root CBV",
                            "SetComputeRootConstantBufferView(title memory without a host buffer)", &host)) {
        list->SetComputeRootConstantBufferView(param, host);
    }
}

void STDMETHODCALLTYPE bx_xbox_list_ia_set_vertex_buffers(void* self, UINT start, UINT count,
                                                          const D3D12_VERTEX_BUFFER_VIEW* views) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "IASetVertexBuffers");
    D3D12_VERTEX_BUFFER_VIEW host[32] = {};
    const UINT n = count > 32 ? 32 : count;
    for (UINT i = 0; views && i < n; ++i) {
        host[i] = views[i];
        if (views[i].BufferLocation &&
            !bx_xbox_bind_title_memory(bx_xbox_host<ID3D12GraphicsCommandList>(self), views[i].BufferLocation, views[i].SizeInBytes,
                                       &host[i].BufferLocation)) {
            note_unbacked("vertex buffer", views[i].BufferLocation, views[i].SizeInBytes,
                          "IASetVertexBuffers(title memory without a host buffer)");
            host[i] = D3D12_VERTEX_BUFFER_VIEW{};
        }
    }
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->IASetVertexBuffers(start, n, views ? host : nullptr);
    bx_xbox_rect_note_vertex_buffers(bx_xbox_host<ID3D12GraphicsCommandList>(self), start, n, views);
}

void STDMETHODCALLTYPE bx_xbox_list_ia_set_index_buffer(void* self, const D3D12_INDEX_BUFFER_VIEW* view) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "IASetIndexBuffer");
    D3D12_INDEX_BUFFER_VIEW host{};
    if (view) {
        host = *view;
        if (view->BufferLocation &&
            !bx_xbox_bind_title_memory(bx_xbox_host<ID3D12GraphicsCommandList>(self), view->BufferLocation, view->SizeInBytes,
                                       &host.BufferLocation)) {
            note_unbacked("index buffer", view->BufferLocation, view->SizeInBytes,
                          "IASetIndexBuffer(title memory without a host buffer)");
            view = nullptr;
        }
    }
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->IASetIndexBuffer(view ? &host : nullptr);
}

} // extern "C"

namespace {

/* The leading fields of D3D12XBOX_SAMPLER_DESC (authorized GDK header; every field is 4 bytes). */
struct XboxSamplerPrefix {
    UINT flags;
    UINT filter_mag;      // D3D12XBOX_TEXTURE_XY_FILTER: 0 point, 1 bilinear, 2 aniso point, 3 aniso bilinear
    UINT filter_min;
    UINT filter_mip;      // D3D12XBOX_TEXTURE_MIP_FILTER: 0 none, 1 point, 2 linear
    UINT filter_z;
    UINT filter_mode;     // D3D12XBOX_TEXTURE_FILTER_MODE: 0 lerp, 1 min, 2 max
    D3D12_TEXTURE_ADDRESS_MODE address_u, address_v, address_w;
    FLOAT min_lod, max_lod, mip_lod_bias, mip_lod_bias_secondary;
    UINT max_anisotropy;
    FLOAT anisotropy_bias;
    UINT anisotropy_threshold;
    D3D12_COMPARISON_FUNC comparison;
    FLOAT border_color[4];
};
static_assert(sizeof(XboxSamplerPrefix) == 21 * 4, "D3D12XBOX_SAMPLER_DESC prefix layout");

/* D3D12XBOX_SAMPLER_FLAGS (authorized GDK header). None has a D3D12_SAMPLER_DESC counterpart (#750):
 * they set GFX10 sampler bits (coordinate truncation, degamma, LOD preclamp, cube wrap, the min-mip
 * filter, the anisotropy override) that PC samplers do not expose. UNNORMALIZED_COORDINATES changes
 * which texel a sample reads; a translated shader could divide its coordinates by the texture size,
 * but a sampler taken from a descriptor table is only known at the draw, after the shader is
 * compiled, so it stays a known limit. Each flag is logged the first time it is met. */
struct SamplerFlagName {
    UINT bit;
    const char* name;
};
constexpr SamplerFlagName kSamplerFlags[] = {
    {0x0001, "ENABLE_UNNORMALIZED_COORDINATES (texel coordinates are sampled as normalized ones)"},
    {0x0002, "TRUNCATE_COORDINATES"},
    {0x0004, "TRUNCATE_COORDINATES_MC"},
    {0x0008, "ENABLE_DEGAMMA_OVERRIDE"},
    {0x0010, "DISABLE_PRECLAMP_BIAS"},
    {0x0020, "DISABLE_CUBEMAP_WRAP"},
    {0x0100, "ENABLE_MINMIP_FILTER"},
    {0x0200, "ENABLE_ANISO_OVERRIDE"},
};

void note_sampler_flags(UINT flags) {
    static std::atomic<UINT> seen{0};
    const UINT fresh = flags & ~seen.fetch_or(flags);
    if (!fresh) return;
    UINT known = 0;
    for (const SamplerFlagName& f : kSamplerFlags) {
        known |= f.bit;
        if (!(fresh & f.bit)) continue;
        char detail[160];
        std::snprintf(detail, sizeof(detail), "CreateSamplerX: Xbox sampler flag %s has no PC sampler form and is ignored", f.name);
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "console_sampler_flags", detail);
    }
    if (fresh & ~known) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "CreateSamplerX ignores unknown Xbox sampler flags 0x%x", fresh & ~known);
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "console_sampler_flags", detail);
    }
}

D3D12_FILTER_TYPE xy_type(UINT filter) { return (filter & 1) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT; }

} // namespace

extern "C" void STDMETHODCALLTYPE bx_xbox_device_create_sampler(void* self, const D3D12_SAMPLER_DESC* desc,
                                                    D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateSampler");
    bx_xbox_host<ID3D12Device>(self)->CreateSampler(desc, bx_xbox_host_cpu_handle(dest));
    if (desc) bx_console_mark_sampler(dest.ptr, *desc);
}

extern "C" void STDMETHODCALLTYPE bx_xbox_device_create_sampler_x(void* self, const void* xbox_desc,
                                                                  D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreateSamplerX");
    if (!xbox_desc) return;
    XboxSamplerPrefix x{};
    std::memcpy(&x, xbox_desc, sizeof(x));
    if (x.flags && bx_console_shaders_enabled()) note_sampler_flags(x.flags);
    // A comparison function other than NEVER selects comparison filtering (inference: the console
    // description has no separate comparison filter, so the function is the only signal).
    const bool compare = x.comparison > D3D12_COMPARISON_FUNC_NEVER;
    const D3D12_FILTER_REDUCTION_TYPE reduction = compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON
                                                  : x.filter_mode == 1 ? D3D12_FILTER_REDUCTION_TYPE_MINIMUM
                                                  : x.filter_mode == 2 ? D3D12_FILTER_REDUCTION_TYPE_MAXIMUM
                                                                       : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    D3D12_SAMPLER_DESC pc{};
    const bool aniso = x.filter_mag >= 2 || x.filter_min >= 2;
    pc.Filter = aniso ? D3D12_ENCODE_ANISOTROPIC_FILTER(reduction)
                      : D3D12_ENCODE_BASIC_FILTER(xy_type(x.filter_min), xy_type(x.filter_mag),
                                                  x.filter_mip == 2 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                                  reduction);
    pc.AddressU = x.address_u;
    pc.AddressV = x.address_v;
    pc.AddressW = x.address_w;
    pc.MipLODBias = x.mip_lod_bias;
    pc.MaxAnisotropy = aniso ? (x.max_anisotropy < 1 ? 1 : x.max_anisotropy > 16 ? 16 : x.max_anisotropy) : 1;
    pc.ComparisonFunc = compare ? x.comparison : D3D12_COMPARISON_FUNC_NEVER;
    for (int i = 0; i < 4; ++i) pc.BorderColor[i] = x.border_color[i];
    pc.MinLOD = x.min_lod;
    pc.MaxLOD = x.filter_mip == 0 ? x.min_lod : x.max_lod;   // no mip filter: the base level only
    bx_xbox_host<ID3D12Device>(self)->CreateSampler(&pc, bx_xbox_host_cpu_handle(dest));
    bx_console_mark_sampler(dest.ptr, pc);
}
