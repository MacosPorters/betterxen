/*
 * Resources placed at a title-chosen GPU virtual address (ADR 0009, "translation by copy").
 *
 * On the console a title maps its own physical pages at an address and places resources there
 * with ID3D12Device::CreatePlacedResourceX / CreatePlacedResourceX1; CPU and GPU see the same
 * memory. D3DMetal cannot create a resource over existing memory (the existing-memory imports
 * measured for #473 return E_NOTIMPL), so each such resource gets a shadow resource on the host:
 *
 *  - a buffer gets a committed buffer in a CPU-visible write-back heap, filled from the title's
 *    memory when it is created;
 *  - a texture gets a committed texture whose contents are not filled (logged); texture
 *    contents need the console tiling translation (xg_xs) first.
 *
 * The title's address and the shadow are recorded, and the resource reports the title's address
 * from GetGPUVirtualAddress. Keeping the shadow in step with later CPU writes, and translating
 * title addresses in GPU calls, are not done yet; both are logged when reached.
 */
#include "console_formats.h"
#include "xbox_facade.h"
#include "console_translate.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#include <unordered_map>

extern "C" __declspec(dllimport) VOID WINAPI XMemFree(PVOID address, ULONGLONG attributes);

namespace {

struct Shadow {
    ID3D12Resource* host;          // owned by the Xbox object, or (implicit shadows) by this table
    uint64_t title_va;
    uint64_t size;
    bool buffer;
    D3D12_RESOURCE_DESC desc;
    ULONGLONG title_attributes;    // non-zero: title_va came from XMemAlloc and is freed with the resource
    int mapped = 0;                // outstanding Map calls on title memory (buffers)
};

// Copies between a buffer's title memory and its host resource, when the host is CPU-mappable.
bool copy_buffer(const Shadow& s, bool to_host, uint64_t begin, uint64_t end) {
    if (!s.buffer || end <= begin || end > s.size) return false;
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};
    if (FAILED(s.host->Map(0, to_host ? &none : nullptr, &mapped)) || !mapped) return false;
    auto* host = static_cast<uint8_t*>(mapped) + begin;
    auto* title = reinterpret_cast<uint8_t*>(s.title_va) + begin;
    if (to_host) std::memcpy(host, title, static_cast<size_t>(end - begin));
    else std::memcpy(title, host, static_cast<size_t>(end - begin));
    const D3D12_RANGE written{static_cast<SIZE_T>(begin), static_cast<SIZE_T>(end)};
    s.host->Unmap(0, to_host ? &written : &none);
    return true;
}

std::mutex g_lock;
Shadow* g_shadows = nullptr;
size_t g_count = 0;
size_t g_capacity = 0;

bool remember(const Shadow& shadow) {
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_count == g_capacity) {
        const size_t capacity = g_capacity ? g_capacity * 2 : 64;
        auto* grown = new (std::nothrow) Shadow[capacity];
        if (!grown) return false;
        if (g_count) std::memcpy(grown, g_shadows, g_count * sizeof(Shadow));
        delete[] g_shadows;
        g_shadows = grown;
        g_capacity = capacity;
    }
    g_shadows[g_count++] = shadow;
    return true;
}

bool readable(const void* p, uint64_t size) {
    auto cursor = reinterpret_cast<uintptr_t>(p);
    const uintptr_t end = cursor + size;
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &region, sizeof(region)) || region.State != MEM_COMMIT
            || (region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            return false;
        }
        cursor = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    }
    return true;
}

HRESULT make_shadow(ID3D12Device* device, uint64_t title_va, const D3D12_RESOURCE_DESC& desc, const char* method,
                    ID3D12Resource** out) {
    *out = nullptr;
    const bool buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
    D3D12_HEAP_PROPERTIES heap{};
    if (buffer) {
        heap.Type = D3D12_HEAP_TYPE_CUSTOM;
        heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
        heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    } else {
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    }
    D3D12_RESOURCE_DESC host_desc = desc;
    // Console tiling layouts and D3D12XBOX_RESOURCE_FLAG_* bits have no PC meaning.
    constexpr UINT kPcResourceFlags = 0x1FF;
    host_desc.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    host_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(desc.Flags & kPcResourceFlags);
    if (bx_is_console_only_format(desc.Format)) {
        bx_note_console_format(desc.Format, "CreatePlacedResourceX");
        host_desc.Format = bx_host_resource_format(desc.Format);
    }
    ID3D12Resource* resource = nullptr;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &host_desc, D3D12_RESOURCE_STATE_COMMON,
                                                 nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resource));
    char detail[224];
    std::snprintf(detail, sizeof(detail), "%s title_va=0x%llx dim=%d width=%llu height=%u format=%d hr=0x%08lx",
                  method, static_cast<unsigned long long>(title_va), static_cast<int>(desc.Dimension),
                  static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<int>(desc.Format),
                  static_cast<unsigned long>(hr));
    bx_log_emit(SUCCEEDED(hr) ? BX_LOG_INFO : BX_LOG_WARN, "d3d12_xs", "placed_x_shadow", detail);
    if (FAILED(hr) || !resource) return FAILED(hr) ? hr : E_FAIL;

    const auto* title = reinterpret_cast<const void*>(title_va);
    if (buffer) {
        void* mapped = nullptr;
        if (SUCCEEDED(resource->Map(0, nullptr, &mapped)) && mapped) {
            if (readable(title, desc.Width)) {
                std::memcpy(mapped, title, static_cast<size_t>(desc.Width));
            } else {
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "placed_x_shadow", "title memory not readable; shadow left zeroed");
            }
            resource->Unmap(0, nullptr);
        }
    } else {
        BX_STUB_LOG("d3d12_xs.dll", "CreatePlacedResourceX(texture contents)");
    }
    if (!remember({resource, title_va, desc.Width, buffer, desc, 0})) {
        resource->Release();
        return E_OUTOFMEMORY;
    }
    *out = resource;
    return S_OK;
}

HRESULT create_shadow(void* self, uint64_t title_va, const D3D12_RESOURCE_DESC& desc, REFIID riid, void** ppv,
                      const char* method) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    ID3D12Resource* resource = nullptr;
    const HRESULT hr = make_shadow(bx_xbox_host<ID3D12Device>(self), title_va, desc, method, &resource);
    if (FAILED(hr)) return hr;
    *ppv = resource;
    return bx_xbox_wrap_result(S_OK, riid, ppv);
}

bool same_shape(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format;
}

// A view of placed memory with no resource object: reuse the shadow made for the same address
// and shape, or make one. These shadows live for the rest of the process (logged).
ID3D12Resource* implicit_shadow(ID3D12Device* device, uint64_t title_va, const D3D12_RESOURCE_DESC& desc) {
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            if (g_shadows[i].title_va == title_va && same_shape(g_shadows[i].desc, desc)) return g_shadows[i].host;
        }
    }
    ID3D12Resource* resource = nullptr;
    return SUCCEEDED(make_shadow(device, title_va, desc, "implicit shadow for a placed view", &resource)) ? resource : nullptr;
}

// The Xbox view descriptions start with the PC description's 40 bytes; ResourceLocation follows.
constexpr size_t kPcViewDescBytes = 40;
static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) == kPcViewDescBytes, "PC SRV description size");
static_assert(sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) == kPcViewDescBytes, "PC UAV description size");

uint64_t view_location(const void* xbox_desc) {
    uint64_t va = 0;
    std::memcpy(&va, static_cast<const char*>(xbox_desc) + kPcViewDescBytes, sizeof(va));
    return va;
}

} // namespace

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource_x(void* self, D3D12_GPU_VIRTUAL_ADDRESS location,
                                                                  const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES,
                                                                  const D3D12_CLEAR_VALUE*, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedResourceX");
    if (!desc || !location) return E_INVALIDARG;
    return create_shadow(self, location, *desc, riid, ppv, "CreatePlacedResourceX");
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_placed_resource_x1(void* self, D3D12_GPU_VIRTUAL_ADDRESS location,
                                                                   const D3D12_RESOURCE_DESC1* desc1, UINT,
                                                                   const D3D12_CLEAR_VALUE*, REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedResourceX1");
    if (!desc1 || !location) return E_INVALIDARG;
    // D3D12_RESOURCE_DESC1 is D3D12_RESOURCE_DESC followed by SamplerFeedbackMipRegion.
    D3D12_RESOURCE_DESC desc{};
    std::memcpy(&desc, desc1, sizeof(desc));
    return create_shadow(self, location, desc, riid, ppv, "CreatePlacedResourceX1");
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_raw_srv_x(void* self, const D3D12_RESOURCE_DESC* resource_desc,
                                                               const void* xbox_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedRawShaderResourceViewX");
    if (!resource_desc || !xbox_desc) return;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    ID3D12Resource* resource = implicit_shadow(device, view_location(xbox_desc), *resource_desc);
    if (!resource) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC pc{};
    std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    BxHostFormat<D3D12_SHADER_RESOURCE_VIEW_DESC> host;
    device->CreateShaderResourceView(resource, host.of(&pc, "CreatePlacedRawShaderResourceViewX"), bx_xbox_host_cpu_handle(dest));
    bx_console_mark_srv(dest.ptr, resource, &pc, view_location(xbox_desc), resource_desc->Width);
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_raw_uav_x(void* self, const D3D12_RESOURCE_DESC* resource_desc,
                                                               const void* xbox_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedRawUnorderedAccessViewX");
    if (!resource_desc || !xbox_desc) return;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    ID3D12Resource* resource = implicit_shadow(device, view_location(xbox_desc), *resource_desc);
    if (!resource) return;
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc{};
    std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    bx_xbox_create_host_uav(device, resource, nullptr, &pc, bx_xbox_host_cpu_handle(dest), "CreatePlacedRawUnorderedAccessViewX");
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_srv_x(void* self, ID3D12Resource* resource, const void* xbox_desc,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedShaderResourceViewX");
    D3D12_SHADER_RESOURCE_VIEW_DESC pc{};
    if (xbox_desc) std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    BxHostFormat<D3D12_SHADER_RESOURCE_VIEW_DESC> host;
    bx_xbox_host<ID3D12Device>(self)->CreateShaderResourceView(
        bx_xbox_unwrap_as(resource), xbox_desc ? host.of(&pc, "CreatePlacedShaderResourceViewX") : nullptr,
        bx_xbox_host_cpu_handle(dest));
    bx_console_mark_srv(dest.ptr, bx_xbox_unwrap_as(resource), xbox_desc ? &pc : nullptr);
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_uav_x(void* self, ID3D12Resource* resource, const void* xbox_desc,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedUnorderedAccessViewX");
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc{};
    if (xbox_desc) std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    bx_xbox_create_host_uav(bx_xbox_host<ID3D12Device>(self), bx_xbox_unwrap_as(resource), nullptr, xbox_desc ? &pc : nullptr,
                            bx_xbox_host_cpu_handle(dest), "CreatePlacedUnorderedAccessViewX");
}

bool bx_xbox_try_host_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title, D3D12_GPU_VIRTUAL_ADDRESS* host) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        const Shadow& s = g_shadows[i];
        if (title >= s.title_va && title < s.title_va + s.size) {
            *host = s.host->GetGPUVirtualAddress() + (title - s.title_va);
            return true;
        }
    }
    return false;
}

/*
 * Title memory bound as index or vertex data.
 *
 * On the console a GPU virtual address is the title's own address and the GPU reads the memory
 * when the commands execute. A title therefore binds index and vertex data that it keeps in
 * plain memory, with no Direct3D resource, and may still be writing it after it has recorded the
 * draw. Here such a range gets a CPU-writable host buffer of its own (once: later ranges inside
 * it reuse it; like the other implicit shadows it lives for the rest of the process), and every
 * range bound on a list is copied from the title memory to its host buffer when that list is
 * submitted. A range inside a buffer this layer already has is refreshed the same way.
 */
namespace {

constexpr UINT64 kMaxBoundBytes = 256ull << 20;   // refuse absurd sizes instead of allocating them

struct BoundRange {
    uint64_t va, size;
};
std::mutex g_bound_lock;
std::unordered_map<const void*, std::vector<BoundRange>> g_bound;   // host list -> ranges bound since its reset

// The index of a buffer shadow that holds the whole range, or SIZE_MAX. g_lock must be held.
size_t buffer_holding_locked(uint64_t va, uint64_t size) {
    for (size_t i = 0; i < g_count; ++i) {
        const Shadow& s = g_shadows[i];
        if (s.buffer && va >= s.title_va && va + size <= s.title_va + s.size) return i;
    }
    return SIZE_MAX;
}

} // namespace

bool bx_xbox_bind_title_memory(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size,
                               D3D12_GPU_VIRTUAL_ADDRESS* host) {
    if (!list || !title || !size || size > kMaxBoundBytes) return false;
    bool found = false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = buffer_holding_locked(title, size);
        if (i != SIZE_MAX) {
            *host = g_shadows[i].host->GetGPUVirtualAddress() + (title - g_shadows[i].title_va);
            found = true;
        }
    }
    if (!found) {
        if (!readable(reinterpret_cast<const void*>(title), size)) return false;
        ID3D12Device* device = nullptr;
        if (FAILED(list->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) return false;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* resource = nullptr;
        const HRESULT hr = make_shadow(device, title, desc, "host buffer for bound title memory", &resource);
        device->Release();
        if (FAILED(hr) || !resource) return false;
        *host = resource->GetGPUVirtualAddress();
    }
    std::lock_guard<std::mutex> guard(g_bound_lock);
    std::vector<BoundRange>& ranges = g_bound[list];
    for (const BoundRange& r : ranges) {
        if (title >= r.va && title + size <= r.va + r.size) return true;   // already recorded
    }
    ranges.push_back({title, size});
    return true;
}

void bx_xbox_bound_memory_reset(IUnknown* host_list) {
    std::lock_guard<std::mutex> guard(g_bound_lock);
    g_bound.erase(host_list);
}

void bx_xbox_refresh_bound_memory(ID3D12CommandList* const* host_lists, UINT count) {
    std::vector<BoundRange> ranges;
    {
        std::lock_guard<std::mutex> guard(g_bound_lock);
        for (UINT i = 0; i < count; ++i) {
            auto it = g_bound.find(host_lists[i]);
            if (it == g_bound.end()) continue;
            for (const BoundRange& r : it->second) {
                bool covered = false;
                for (const BoundRange& have : ranges) covered = covered || (r.va >= have.va && r.va + r.size <= have.va + have.size);
                if (!covered) ranges.push_back(r);
            }
        }
    }
    for (const BoundRange& r : ranges) {
        if (!readable(reinterpret_cast<const void*>(r.va), r.size)) continue;   // freed since it was bound
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = buffer_holding_locked(r.va, r.size);
        if (i == SIZE_MAX) continue;
        const uint64_t begin = r.va - g_shadows[i].title_va;
        copy_buffer(g_shadows[i], true, begin, begin + r.size);
    }
}

D3D12_GPU_VIRTUAL_ADDRESS bx_xbox_host_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title) {
    if (!title) return title;
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        const Shadow& s = g_shadows[i];
        if (title >= s.title_va && title < s.title_va + s.size) return s.host->GetGPUVirtualAddress() + (title - s.title_va);
    }
    return title;   // not a title address this layer knows: a host address already, or untranslated
}

/* Plain title memory bound as index or vertex data: a CPU-writable host buffer of the same size
   is created for the range (once; later ranges inside it reuse it) and refreshed at submission. */
bool bx_xbox_back_title_buffer(ID3D12Device* device, uint64_t va, uint64_t size) {
    if (!device || !va || !size) return false;
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    if (bx_xbox_try_host_gpu_va(va, &host) && bx_xbox_try_host_gpu_va(va + size - 1, &host)) return true;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* resource = nullptr;
    return SUCCEEDED(make_shadow(device, va, desc, "host buffer for bound title memory", &resource)) && resource;
}

/* The title address a host shadow resource was created for (0 when it is not a shadow). */
uint64_t bx_xbox_shadow_title_va(ID3D12Resource* host) {
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        if (g_shadows[i].host == host) return g_shadows[i].title_va;
    }
    return 0;
}

/* Copies [title_va, title_va + size) from title memory to the host shadow that
   bx_xbox_host_gpu_va resolves the address to (first match). False when there is none. */
bool bx_xbox_sync_title_range(uint64_t title_va, uint64_t size) {
    if (!title_va || !size) return false;
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        const Shadow& s = g_shadows[i];
        if (title_va >= s.title_va && title_va < s.title_va + s.size) {
            const uint64_t begin = title_va - s.title_va;
            const uint64_t end = begin + size > s.size ? s.size : begin + size;
            if (!readable(reinterpret_cast<const void*>(title_va), end - begin)) return false;
            return copy_buffer(s, true, begin, end);
        }
    }
    return false;
}

bool bx_xbox_title_memory_attach(ID3D12Resource* host, uint64_t title_va, uint64_t size, ULONGLONG attributes) {
    return remember({host, title_va, size, host->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER, host->GetDesc(),
                     attributes});
}

void bx_xbox_placed_forget(IUnknown* host) {
    Shadow gone{};
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            if (static_cast<IUnknown*>(g_shadows[i].host) == host) {
                gone = g_shadows[i];
                g_shadows[i] = g_shadows[--g_count];
                break;
            }
        }
    }
    if (gone.title_attributes) XMemFree(reinterpret_cast<void*>(gone.title_va), gone.title_attributes);
}

D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE bx_xbox_resource_get_gpu_virtual_address(void* self) {
    BX_D3D_TRACE("XboxResource", "GetGPUVirtualAddress");
    auto* host = bx_xbox_host<ID3D12Resource>(self);
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            if (g_shadows[i].host == host) return g_shadows[i].title_va;
        }
    }
    return host->GetGPUVirtualAddress();
}

} // extern "C"

/*
 * Page pools (RegisterPagePoolX / UnregisterPagePoolX, authorized GDK documentation): a title
 * registers a 64 KB-aligned, fully mapped range of its graphics memory as the source of later
 * CopyPageMappingsX calls. Registration is validated and recorded; the handle is the record.
 * CopyPageMappingsX itself (a queue method) is not implemented yet and stays a logged stub.
 */
namespace {

struct PagePool {
    uint64_t address;
    UINT pages;
    PagePool* next;
};

PagePool* g_pools = nullptr;   // guarded by g_lock

bool fully_mapped(uint64_t address, uint64_t size) {
    auto cursor = static_cast<uintptr_t>(address);
    const uintptr_t end = cursor + static_cast<uintptr_t>(size);
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(reinterpret_cast<void*>(cursor), &region, sizeof(region)) || region.State != MEM_COMMIT) {
            return false;
        }
        cursor = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
    }
    return true;
}

} // namespace

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_device_register_page_pool_x(void*, D3D12_GPU_VIRTUAL_ADDRESS address, UINT pages,
                                                              HANDLE* handle) {
    BX_D3D_TRACE("XboxDevice", "RegisterPagePoolX");
    constexpr uint64_t kPage = 64 * 1024;
    const bool valid = handle && pages && address && (address % kPage) == 0 && fully_mapped(address, pages * kPage);
    char detail[160];
    std::snprintf(detail, sizeof(detail), "address=0x%llx pages=%u %s", static_cast<unsigned long long>(address), pages,
                  valid ? "registered" : "rejected (unaligned, empty or not fully mapped)");
    bx_log_emit(valid ? BX_LOG_INFO : BX_LOG_WARN, "d3d12_xs", "page_pool", detail);
    if (!valid) return E_INVALIDARG;
    auto* pool = new (std::nothrow) PagePool{address, pages, nullptr};
    if (!pool) return E_OUTOFMEMORY;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        pool->next = g_pools;
        g_pools = pool;
    }
    *handle = pool;
    return S_OK;
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_unregister_page_pool_x(void*, HANDLE handle) {
    BX_D3D_TRACE("XboxDevice", "UnregisterPagePoolX");
    std::lock_guard<std::mutex> guard(g_lock);
    for (PagePool** link = &g_pools; *link; link = &(*link)->next) {
        if (*link == handle) {
            PagePool* gone = *link;
            *link = gone->next;
            delete gone;
            return S_OK;
        }
    }
    return E_INVALIDARG;
}

} // extern "C"

/*
 * Map on a resource that has title-visible memory (placed at a title address, or committed with
 * XMemAlloc memory) returns that memory, as on the console, where CPU and GPU share it. Other
 * resources map their host resource. Writes through the title pointer reach the host resource
 * only where this layer copies them (buffers at creation; texture contents are not copied yet,
 * logged at creation).
 */
extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_resource_map(void* self, UINT subresource, const D3D12_RANGE* read, void** data) {
    BX_D3D_TRACE("XboxResource", "Map");
    auto* host = bx_xbox_host<ID3D12Resource>(self);
    uint64_t title_va = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            Shadow& s = g_shadows[i];
            if (s.host != host) continue;
            title_va = s.title_va;
            // Make GPU results visible: refresh the read range of title memory from the host.
            const uint64_t begin = read ? read->Begin : 0, end = read ? read->End : s.size;
            if (s.buffer && end > begin) copy_buffer(s, false, begin, end < s.size ? end : s.size);
            ++s.mapped;
        }
    }
    if (!title_va) {
        const HRESULT hr = host->Map(subresource, read, data);
        if (FAILED(hr)) bx_xbox_log_host_failure("XboxResource", "Map", hr);
        return hr;
    }
    if (subresource != 0) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "title_memory_map",
                        "Map of a non-zero subresource of title memory returns the resource base");
        }
    }
    if (data) *data = reinterpret_cast<void*>(title_va);
    return S_OK;
}

extern "C" void STDMETHODCALLTYPE bx_xbox_resource_unmap(void* self, UINT subresource, const D3D12_RANGE* written) {
    BX_D3D_TRACE("XboxResource", "Unmap");
    auto* host = bx_xbox_host<ID3D12Resource>(self);
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            Shadow& s = g_shadows[i];
            if (s.host != host) continue;
            // Hand the CPU's writes to the host resource (a null range means all of it).
            const uint64_t begin = written ? written->Begin : 0, end = written ? written->End : s.size;
            if (s.buffer && end > begin) copy_buffer(s, true, begin, end < s.size ? end : s.size);
            if (s.mapped > 0) --s.mapped;
            return;
        }
    }
    host->Unmap(subresource, written);
}

/*
 * Before a submission, buffers the title keeps mapped (persistent maps) are copied from title
 * memory to their host resources, up to 16 MB each; larger ones are logged once and not copied.
 */
void bx_xbox_sync_mapped_buffers() {
    constexpr uint64_t kLimit = 16ull << 20;
    std::lock_guard<std::mutex> guard(g_lock);
    for (size_t i = 0; i < g_count; ++i) {
        const Shadow& s = g_shadows[i];
        if (!s.mapped || !s.buffer) continue;
        if (s.size > kLimit) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 4) {
                char detail[128];
                std::snprintf(detail, sizeof(detail), "persistently mapped buffer of %llu bytes not copied to the host before submit",
                              static_cast<unsigned long long>(s.size));
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "title_memory_sync", detail);
            }
            continue;
        }
        copy_buffer(s, true, 0, s.size);
    }
}
