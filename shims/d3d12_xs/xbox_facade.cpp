#include "xbox_facade.h"

#include "unified_memory.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

/*
 * ADR 0009: Xbox-layout objects over the PC proxies. See xbox_facade.h for the layout and
 * xbox_tables_generated.cpp (tools/gen_xbox_tables.py) for the slot order.
 */

namespace {

constexpr uint8_t kOutOfLineCommon = 0x1;   // Xbox OutOfLineFlags_Common

struct Entry {
    IUnknown* host;
    const BxXboxIface* iface;
    BxXboxObject* object;
};

std::mutex g_lock;
Entry* g_entries = nullptr;
size_t g_count = 0;
size_t g_capacity = 0;

void translate_ending_access(D3D12_RENDER_PASS_ENDING_ACCESS* access) {
    if (!access) return;
    if (access->Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE) {
        access->Resolve.pSrcResource = bx_xbox_unwrap_as(access->Resolve.pSrcResource);
        access->Resolve.pDstResource = bx_xbox_unwrap_as(access->Resolve.pDstResource);
        return;
    }
    // The union only carries Resolve. Clearing its pointers keeps a wrapper out of the host
    // when the title left one in an access that does not resolve.
    access->Resolve.pSrcResource = nullptr;
    access->Resolve.pDstResource = nullptr;
}

void translate_geometry(D3D12_RAYTRACING_GEOMETRY_DESC* geometry) {
    if (!geometry) return;
    if (geometry->Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
        geometry->Triangles.Transform3x4 = bx_xbox_host_gpu_va(geometry->Triangles.Transform3x4);
        geometry->Triangles.IndexBuffer = bx_xbox_host_gpu_va(geometry->Triangles.IndexBuffer);
        geometry->Triangles.VertexBuffer.StartAddress = bx_xbox_host_gpu_va(geometry->Triangles.VertexBuffer.StartAddress);
    } else if (geometry->Type == D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS) {
        geometry->AABBs.AABBs.StartAddress = bx_xbox_host_gpu_va(geometry->AABBs.AABBs.StartAddress);
    }
}

bool same_iid(REFIID a, REFIID b) {
    return std::memcmp(&a, &b, sizeof(IID)) == 0;
}

bool answers(const BxXboxIface* iface, REFIID riid) {
    for (size_t i = 0; i < iface->iid_count; ++i) {
        if (same_iid(iface->iids[i], riid)) return true;
    }
    return false;
}

const BxXboxIface* iface_of_object(const void* p) {
    if (!p) return nullptr;
    const void* table = *static_cast<const void* const*>(p);
    for (size_t i = 0; i < bx_xbox_iface_count; ++i) {
        if (bx_xbox_ifaces[i]->table == table) return bx_xbox_ifaces[i];
    }
    return nullptr;
}

void log_iid(const char* event, const char* what, REFIID riid, bx_log_level_t level = BX_LOG_WARN) {
    char guid[40];
    bx_format_guid(riid, guid, sizeof(guid));
    char detail[160];
    std::snprintf(detail, sizeof(detail), "%s iid=%s", what, guid);
    bx_log_emit(level, "d3d12_xs", event, detail);
}

BxXboxObject* find_locked(IUnknown* host, const BxXboxIface* iface) {
    for (size_t i = 0; i < g_count; ++i) {
        if (g_entries[i].host == host && g_entries[i].iface == iface) return g_entries[i].object;
    }
    return nullptr;
}

bool insert_locked(Entry entry) {
    if (g_count == g_capacity) {
        const size_t capacity = g_capacity ? g_capacity * 2 : 64;
        auto* grown = new (std::nothrow) Entry[capacity];
        if (!grown) return false;
        if (g_count) std::memcpy(grown, g_entries, g_count * sizeof(Entry));
        delete[] g_entries;
        g_entries = grown;
        g_capacity = capacity;
    }
    g_entries[g_count++] = entry;
    return true;
}

void erase_locked(BxXboxObject* object) {
    for (size_t i = 0; i < g_count; ++i) {
        if (g_entries[i].object == object) {
            g_entries[i] = g_entries[--g_count];
            return;
        }
    }
}

} // namespace

const BxXboxIface* bx_xbox_iface_for(REFIID riid) {
    for (size_t i = 0; i < bx_xbox_iface_count; ++i) {
        if (answers(bx_xbox_ifaces[i], riid)) return bx_xbox_ifaces[i];
    }
    return nullptr;
}

REFIID bx_xbox_host_riid(REFIID riid) {
    const BxXboxIface* iface = bx_xbox_iface_for(riid);
    return iface ? *iface->host_iid : riid;
}

void* bx_xbox_wrap(REFIID riid, void* raw, HRESULT* failure) {
    if (failure) *failure = E_OUTOFMEMORY;
    if (!raw) return nullptr;
    auto* unknown = static_cast<IUnknown*>(raw);
    const BxXboxIface* iface = bx_xbox_iface_for(riid);
    if (!iface) {
        log_iid("xbox_unwrapped", "no Xbox table answers this interface; returning the PC object", riid);
        return raw;
    }
    void* typed = nullptr;
    if (FAILED(unknown->QueryInterface(*iface->host_iid, &typed)) || !typed) {
        // The Xbox table forwards to an interface this host object lacks. Handing back the PC
        // object would let a title call Xbox slot numbers on a PC table, so this fails instead.
        log_iid("xbox_wrap_refused", iface->name, *iface->host_iid, BX_LOG_ERROR);
        unknown->Release();
        if (failure) *failure = E_NOINTERFACE;
        return nullptr;
    }
    unknown->Release();
    auto* host = static_cast<IUnknown*>(typed);

    std::lock_guard<std::mutex> guard(g_lock);
    if (BxXboxObject* existing = find_locked(host, iface)) {
        ULONG refs = existing->refs.load();
        while (refs != 0 && !existing->refs.compare_exchange_weak(refs, refs + 1)) {
        }
        if (refs != 0) {
            existing->xbox_ref_count = refs + 1;
            host->Release();
            return existing;
        }
    }
    auto* object = new (std::nothrow) BxXboxObject{};
    if (!object) {
        host->Release();
        return nullptr;
    }
    object->function_table = iface->table;
    object->xbox_ref_count = 1;
    if (iface == &bx_xbox_Device) {
        object->xbox_fields[kBxXboxDeviceOutOfLineOffset - offsetof(BxXboxObject, xbox_fields)] = kOutOfLineCommon;
    }
    object->host = host;
    object->iface = iface;
    object->refs.store(1);
    if (!insert_locked({host, iface, object})) {
        host->Release();
        delete object;
        return nullptr;
    }
    return object;
}

HRESULT bx_xbox_wrap_result(HRESULT hr, REFIID riid, void** ppv) {
    if (SUCCEEDED(hr) && ppv && *ppv) {
        HRESULT failure = E_OUTOFMEMORY;
        void* wrapped = bx_xbox_wrap(riid, *ppv, &failure);
        if (!wrapped) {
            *ppv = nullptr;
            return failure;
        }
        *ppv = wrapped;
    }
    return hr;
}

IUnknown* bx_xbox_unwrap(const void* p) {
    if (iface_of_object(p)) return static_cast<const BxXboxObject*>(p)->host;
    return static_cast<IUnknown*>(const_cast<void*>(p));
}

void bx_xbox_log_host_failure(const char* iface, const char* method, HRESULT hr) {
    char detail[160];
    std::snprintf(detail, sizeof(detail), "%s::%s hr=0x%08lx", iface, method, static_cast<unsigned long>(hr));
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "host_call_failed", detail);
}

extern "C" {

HRESULT STDMETHODCALLTYPE bx_xbox_query_interface(void* self, REFIID riid, void** ppv) {
    auto* object = static_cast<BxXboxObject*>(self);
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (same_iid(riid, IID_BxProxyHost)) {
        *ppv = object->host;   // by contract, no reference (see bx_unwrap_raw)
        return S_OK;
    }
    if (same_iid(riid, __uuidof(IUnknown)) || answers(object->iface, riid)) {
        bx_xbox_add_ref(self);
        *ppv = self;
        return S_OK;
    }
    void* raw = nullptr;
    HRESULT hr = object->host->QueryInterface(riid, &raw);
    if (FAILED(hr) || !raw) return hr;
    if (bx_xbox_iface_for(riid)) {
        HRESULT failure = E_OUTOFMEMORY;
        *ppv = bx_xbox_wrap(riid, raw, &failure);
        return *ppv ? S_OK : failure;
    }
    log_iid("xbox_qi_unwrapped", object->iface->name, riid);
    *ppv = raw;
    return S_OK;
}

ULONG STDMETHODCALLTYPE bx_xbox_add_ref(void* self) {
    auto* object = static_cast<BxXboxObject*>(self);
    const ULONG refs = object->refs.fetch_add(1) + 1;
    object->xbox_ref_count = refs;
    return refs;
}

ULONG STDMETHODCALLTYPE bx_xbox_release(void* self) {
    auto* object = static_cast<BxXboxObject*>(self);
    std::unique_lock<std::mutex> guard(g_lock);
    const ULONG refs = object->refs.fetch_sub(1) - 1;
    object->xbox_ref_count = refs;
    if (refs != 0) return refs;
    erase_locked(object);
    guard.unlock();
    if (object->iface == &bx_xbox_Resource) bx_xbox_placed_forget(object->host);
    if (object->iface == &bx_xbox_CommandAllocator || object->iface == &bx_xbox_GraphicsCommandList) {
        bx_xbox_command_memory_forget(object->host);
    }
    if (object->iface == &bx_xbox_DescriptorHeap) bx_xbox_descriptor_heap_forget(object->host);
    if (object->iface == &bx_xbox_Fence) bx_xbox_fence_forget(object->host);
    if (object->iface == &bx_xbox_PipelineState) bx_xbox_pipeline_forget(object->host);
    if (object->iface == &bx_xbox_GraphicsCommandList) {
        bx_xbox_list_forget(object->host);
        bx_xbox_gpu_writes_reset(object->host);
        bx_xbox_bound_memory_reset(object->host);
    }
    object->host->Release();
    delete object;
    return 0;
}

void STDMETHODCALLTYPE bx_xbox_get_device(void* self, REFIID riid, void** ppv) {
    if (!ppv) return;
    *ppv = nullptr;
    auto* child = bx_xbox_host<ID3D12DeviceChild>(self);
    void* device = nullptr;
    if (SUCCEEDED(child->GetDevice(riid, &device)) && device) *ppv = bx_xbox_wrap(riid, device);
}

HRESULT STDMETHODCALLTYPE bx_xbox_heap_get_protected_resource_session(void* self, REFIID riid, void** session) {
    BX_D3D_TRACE("XboxHeap", "GetProtectedResourceSession");
    if (session) *session = nullptr;
    ID3D12Heap1* heap1 = nullptr;
    const HRESULT qi = bx_xbox_host<ID3D12Heap>(self)->QueryInterface(__uuidof(ID3D12Heap1), reinterpret_cast<void**>(&heap1));
    if (FAILED(qi) || !heap1) {
        static std::atomic<bool> noted{false};
        if (!noted.exchange(true)) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "heap_protected_session",
                        "the host heap has no ID3D12Heap1; GetProtectedResourceSession returns E_NOINTERFACE");
        }
        return E_NOINTERFACE;
    }
    const HRESULT hr = heap1->GetProtectedResourceSession(riid, session);
    heap1->Release();
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxHeap", "GetProtectedResourceSession", hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_queue_x(void* self, const BxXboxCommandQueueDesc* desc,
                                                                REFIID riid, void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommandQueueX");
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    D3D12_COMMAND_QUEUE_DESC pc{};
    pc.Type = desc->Type;
    pc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    pc.Flags = bx_host_queue_flags(desc->Flags, "CreateCommandQueueX");   // bits 24-27: console priority
    char detail[160];
    std::snprintf(detail, sizeof(detail), "type=%d flags=0x%x engine_or_pipe=%u queue=%u (indices not used by the host)",
                  static_cast<int>(desc->Type), static_cast<unsigned>(desc->Flags), desc->EngineOrPipeIndex,
                  desc->QueueIndex);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "CreateCommandQueueX", detail);
    const HRESULT hr = bx_xbox_host<ID3D12Device>(self)->CreateCommandQueue(&pc, bx_xbox_host_riid(riid), ppv);
    return bx_xbox_wrap_result(hr, riid, ppv);
}

HRESULT STDMETHODCALLTYPE bx_xbox_device_create_command_list_x(void* self, const BxXboxCommandListDesc* desc,
                                                               ID3D12CommandAllocator* allocator,
                                                               ID3D12PipelineState* initial_state, REFIID riid,
                                                               void** ppv) {
    BX_D3D_TRACE("XboxDevice", "CreateCommandListX");
    if (!desc || !ppv) return E_INVALIDARG;
    *ppv = nullptr;
    char detail[160];
    std::snprintf(detail, sizeof(detail), "type=%d xbox_flags=0x%x node_mask=0x%x barrier_batch=%u (flags and batch not used by the host)",
                  static_cast<int>(desc->Type), desc->Flags, desc->NodeMask, desc->ResourceBarrierBatchSize);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "CreateCommandListX", detail);
    const HRESULT hr = bx_xbox_host<ID3D12Device>(self)->CreateCommandList(
        desc->NodeMask, desc->Type, bx_xbox_unwrap_as(allocator),
        bx_xbox_pipeline_is_null(initial_state) ? nullptr : bx_xbox_unwrap_as(initial_state), bx_xbox_host_riid(riid), ppv);
    if (FAILED(hr)) bx_xbox_log_host_failure("XboxDevice", "CreateCommandListX", hr);
    if (SUCCEEDED(hr) && *ppv) bx_xbox_list_note_allocator(*ppv, bx_xbox_unwrap_as(allocator));
    return bx_xbox_wrap_result(hr, riid, ppv);
}

bool bx_xbox_alias_barriers() {
    static const bool wanted = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("BX_ALIAS_BARRIERS", v, sizeof(v)) == 1 && v[0] == '0');
    }();
    return wanted && bx_unified_enabled();
}

void bx_xbox_record_alias_barrier(ID3D12GraphicsCommandList* list, BxAliasSite site) {
    D3D12_RESOURCE_BARRIER alias{};
    alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;   // no resources: any placed resource may alias
    list->ResourceBarrier(1, &alias);
    static const char* const kWhere[] = {"after a title ResourceBarrier that names title memory",
                                         "after a title Barrier that names title memory",
                                         "before indirect arguments in title memory are copied"};
    static std::atomic<uint64_t> counts[3];
    const int i = static_cast<int>(site);
    const uint64_t k = ++counts[i];
    if ((k & (k - 1)) != 0) return;
    char detail[200];
    std::snprintf(detail, sizeof(detail),
                  "an aliasing barrier with no resources is recorded %s, so a write through one host buffer over title "
                  "memory is seen through another; total=%llu",
                  kWhere[i], static_cast<unsigned long long>(k));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "alias_barrier", detail);
}

UINT STDMETHODCALLTYPE bx_xbox_list_resource_barrier(void* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "ResourceBarrier");
    if (!barriers || count == 0) return 0;
    constexpr UINT kInline = 32;
    D3D12_RESOURCE_BARRIER inline_copy[kInline];
    D3D12_RESOURCE_BARRIER* copy = count <= kInline ? inline_copy : new (std::nothrow) D3D12_RESOURCE_BARRIER[count];
    if (!copy) return 0;
    // The console's states and barrier flags carry Xbox-only bits (console_formats.h); the host
    // gets the PC part. A transition whose two states differ only in those bits is a console
    // compression barrier with no host meaning, and is left out rather than passed as a
    // transition to the state the resource is already in.
    UINT kept = 0;
    for (UINT i = 0; i < count; ++i) {
        D3D12_RESOURCE_BARRIER& b = copy[kept];
        b = barriers[i];
        b.Flags = bx_host_barrier_flags(b.Flags, "ResourceBarrier");
        switch (b.Type) {
        case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
            b.Transition.pResource = bx_xbox_unwrap_as(b.Transition.pResource);
            bx_xbox_note_resource_use(b.Transition.pResource, 2);
            b.Transition.StateBefore = bx_host_state(b.Transition.StateBefore, "ResourceBarrier");
            b.Transition.StateAfter = bx_host_state(b.Transition.StateAfter, "ResourceBarrier");
            if (b.Transition.StateBefore == b.Transition.StateAfter &&
                barriers[i].Transition.StateBefore != barriers[i].Transition.StateAfter) {
                static std::atomic<uint64_t> dropped{0};
                const uint64_t k = ++dropped;
                if ((k & (k - 1)) == 0) {
                    char detail[200];
                    std::snprintf(detail, sizeof(detail),
                                  "a transition 0x%x -> 0x%x differs only in Xbox-only state bits and is not passed to the "
                                  "host; total=%llu",
                                  static_cast<unsigned>(barriers[i].Transition.StateBefore),
                                  static_cast<unsigned>(barriers[i].Transition.StateAfter), static_cast<unsigned long long>(k));
                    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "xbox_transition_dropped", detail);
                }
                // UAV -> UAV with Xbox bits: the title may rely on it to order its unordered-access
                // writes, so a UAV barrier on the resource takes its place (the begin half of a
                // split pair is dropped; its end half carries the barrier).
                if ((b.Transition.StateAfter & D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
                    !(b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) {
                    ID3D12Resource* resource = b.Transition.pResource;
                    b = D3D12_RESOURCE_BARRIER{};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    b.UAV.pResource = resource;
                    break;
                }
                continue;
            }
            break;
        case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
            b.Aliasing.pResourceBefore = bx_xbox_unwrap_as(b.Aliasing.pResourceBefore);
            b.Aliasing.pResourceAfter = bx_xbox_unwrap_as(b.Aliasing.pResourceAfter);
            break;
        case D3D12_RESOURCE_BARRIER_TYPE_UAV:
            b.UAV.pResource = bx_xbox_unwrap_as(b.UAV.pResource);
            bx_xbox_note_resource_use(b.UAV.pResource, 2);
            break;
        default:
            break;
        }
        ++kept;
    }
    count = kept;
    auto* list = bx_xbox_host<ID3D12GraphicsCommandList>(self);
    if (count) list->ResourceBarrier(count, copy);
    // After barriers that name a buffer over title memory, or every UAV: one aliasing barrier
    // with no resources (xbox_facade.h), in a call of its own so the host handles the title's
    // barriers as before.
    if (bx_xbox_alias_barriers()) {
        bool names = false;
        for (UINT i = 0; i < count && !names; ++i) {
            if (copy[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
                names = bx_xbox_unified_buffer(copy[i].Transition.pResource, nullptr, nullptr, nullptr);
            } else if (copy[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
                names = !copy[i].UAV.pResource || bx_xbox_unified_buffer(copy[i].UAV.pResource, nullptr, nullptr, nullptr);
            }
        }
        if (names) bx_xbox_record_alias_barrier(list, BxAliasSite::AfterResourceBarrier);
    }
    if (copy != inline_copy) delete[] copy;
    return 0;
}

void STDMETHODCALLTYPE bx_xbox_list_copy_texture_region(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x,
                                                        UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src,
                                                        const D3D12_BOX* box) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "CopyTextureRegion");
    D3D12_TEXTURE_COPY_LOCATION d{}, s{};
    if (dst) {
        d = *dst;
        d.pResource = bx_xbox_unwrap_as(d.pResource);
        bx_xbox_texture_memory_for_write(d.pResource);
        bx_xbox_note_resource_use(d.pResource, 8);
        // The footprint's format reaches the host as a PC format (console_formats.h); its offset
        // is resolved below with the buffer (bx_xbox_resolve_footprint).
        if (d.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            d.PlacedFootprint.Footprint.Format = bx_host_format(d.PlacedFootprint.Footprint.Format, "CopyTextureRegion");
        }
    }
    if (src) {
        s = *src;
        s.pResource = bx_xbox_unwrap_as(s.pResource);
        bx_xbox_note_resource_use(s.pResource, 8);
        // The footprint's format reaches the host as a PC format (console_formats.h); its offset
        // is resolved below with the buffer (bx_xbox_resolve_footprint).
        if (s.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            s.PlacedFootprint.Footprint.Format = bx_host_format(s.PlacedFootprint.Footprint.Format, "CopyTextureRegion");
        }
    }
    // The buffer side names a buffer with an offset, resolved where its pages are now (#866).
    if ((dst && !bx_xbox_resolve_footprint(d, s.pResource)) || (src && !bx_xbox_resolve_footprint(s, d.pResource))) return;
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->CopyTextureRegion(dst ? &d : nullptr, x, y, z, src ? &s : nullptr, box);
}

void STDMETHODCALLTYPE bx_xbox_list_copy_resource(void* self, ID3D12Resource* dst, ID3D12Resource* src) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "CopyResource");
    ID3D12Resource* d = bx_xbox_unwrap_as<ID3D12Resource>(dst);
    bx_xbox_texture_memory_for_write(d);
    bx_xbox_note_resource_use(d, 8);
    bx_xbox_note_resource_use(bx_xbox_unwrap_as<ID3D12Resource>(src), 8);
    if (bx_xbox_copy_unified_buffers(bx_xbox_host<ID3D12GraphicsCommandList>(self), d, bx_xbox_unwrap_as<ID3D12Resource>(src))) return;
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->CopyResource(d, bx_xbox_unwrap_as<ID3D12Resource>(src));
}

void STDMETHODCALLTYPE bx_xbox_list_resolve_subresource(void* self, ID3D12Resource* dst, UINT dst_sub, ID3D12Resource* src,
                                                        UINT src_sub, DXGI_FORMAT format) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "ResolveSubresource");
    ID3D12Resource* d = bx_xbox_unwrap_as<ID3D12Resource>(dst);
    bx_xbox_texture_memory_for_write(d);
    bx_xbox_note_resource_use(d, 8);
    bx_xbox_note_resource_use(bx_xbox_unwrap_as<ID3D12Resource>(src), 8);
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->ResolveSubresource(d, dst_sub, bx_xbox_unwrap_as<ID3D12Resource>(src), src_sub,
                                                                      format);
}

/* CopyTextureRegionX (GDK d3d12_xs.h): CopyTextureRegion plus D3D12XBOX_COPY_FLAGS, which only
   steer the console's compression metadata (HTILE resummarize, forced decompress, clear
   propagation). The host keeps no such metadata, so the copy is the PC one. Leaving the call a
   stub left the copy undone, and the target build then stalled its frame until its hang
   watchdog ended the process (#722). */
void STDMETHODCALLTYPE bx_xbox_list_copy_texture_region_x(void* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x,
                                                          UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src,
                                                          const D3D12_BOX* box, UINT /*flags*/) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "CopyTextureRegionX");
    bx_xbox_list_copy_texture_region(self, dst, x, y, z, src, box);
}

void STDMETHODCALLTYPE bx_xbox_list_barrier(void* self, UINT32 count, const D3D12_BARRIER_GROUP* groups) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "Barrier");
    if (!count || !groups) {
        bx_xbox_host<ID3D12GraphicsCommandList7>(self)->Barrier(count, groups);
        return;
    }
    UINT ntex = 0, nbuf = 0;
    for (UINT32 i = 0; i < count; ++i) {
        if (!groups[i].NumBarriers) continue;
        if (groups[i].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[i].pTextureBarriers) ntex += groups[i].NumBarriers;
        else if (groups[i].Type == D3D12_BARRIER_TYPE_BUFFER && groups[i].pBufferBarriers) nbuf += groups[i].NumBarriers;
    }
    auto* copy = new (std::nothrow) D3D12_BARRIER_GROUP[count];
    auto* tex = ntex ? new (std::nothrow) D3D12_TEXTURE_BARRIER[ntex] : nullptr;
    auto* buf = nbuf ? new (std::nothrow) D3D12_BUFFER_BARRIER[nbuf] : nullptr;
    if (!copy || (ntex && !tex) || (nbuf && !buf)) {
        bx_log_emit(BX_LOG_ERROR, "d3d12_xs", "Barrier", "out of memory translating arguments; call dropped");
        delete[] copy;
        delete[] tex;
        delete[] buf;
        return;
    }
    UINT ti = 0, bi = 0;
    for (UINT32 i = 0; i < count; ++i) {
        copy[i] = groups[i];
        if (groups[i].Type == D3D12_BARRIER_TYPE_TEXTURE && groups[i].NumBarriers && groups[i].pTextureBarriers) {
            for (UINT j = 0; j < groups[i].NumBarriers; ++j) {
                tex[ti + j] = groups[i].pTextureBarriers[j];
                tex[ti + j].pResource = bx_xbox_unwrap_as(tex[ti + j].pResource);
            }
            copy[i].pTextureBarriers = tex + ti;
            ti += groups[i].NumBarriers;
        } else if (groups[i].Type == D3D12_BARRIER_TYPE_BUFFER && groups[i].NumBarriers && groups[i].pBufferBarriers) {
            for (UINT j = 0; j < groups[i].NumBarriers; ++j) {
                buf[bi + j] = groups[i].pBufferBarriers[j];
                buf[bi + j].pResource = bx_xbox_unwrap_as(buf[bi + j].pResource);
            }
            copy[i].pBufferBarriers = buf + bi;
            bi += groups[i].NumBarriers;
        }
    }
    bx_xbox_host<ID3D12GraphicsCommandList7>(self)->Barrier(count, copy);
    // As after ResourceBarrier: after a global barrier or one that names a buffer over title
    // memory. A list may hold both kinds of barrier; this one names no resource.
    if (bx_xbox_alias_barriers()) {
        bool names = false;
        for (UINT32 i = 0; i < count && !names; ++i) {
            if (!copy[i].NumBarriers) continue;
            if (copy[i].Type == D3D12_BARRIER_TYPE_GLOBAL) names = true;
            if (copy[i].Type == D3D12_BARRIER_TYPE_BUFFER && copy[i].pBufferBarriers) {
                for (UINT32 j = 0; j < copy[i].NumBarriers && !names; ++j) {
                    names = bx_xbox_unified_buffer(copy[i].pBufferBarriers[j].pResource, nullptr, nullptr, nullptr);
                }
            }
        }
        if (names) {
            bx_xbox_record_alias_barrier(bx_xbox_host<ID3D12GraphicsCommandList>(self), BxAliasSite::AfterBarrier);
        }
    }
    delete[] copy;
    delete[] tex;
    delete[] buf;
}

void STDMETHODCALLTYPE bx_xbox_list_begin_render_pass(void* self, UINT count,
                                                      const D3D12_RENDER_PASS_RENDER_TARGET_DESC* render_targets,
                                                      const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* depth_stencil,
                                                      D3D12_RENDER_PASS_FLAGS flags) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "BeginRenderPass");
    D3D12_RENDER_PASS_RENDER_TARGET_DESC* targets = nullptr;
    if (count && render_targets) {
        targets = new (std::nothrow) D3D12_RENDER_PASS_RENDER_TARGET_DESC[count];
        if (!targets) {
            bx_log_emit(BX_LOG_ERROR, "d3d12_xs", "BeginRenderPass", "out of memory translating arguments; call dropped");
            return;
        }
        for (UINT i = 0; i < count; ++i) {
            targets[i] = render_targets[i];
            targets[i].cpuDescriptor = bx_xbox_host_cpu_handle(render_targets[i].cpuDescriptor);
            translate_ending_access(&targets[i].EndingAccess);
        }
    }
    D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth{};
    if (depth_stencil) {
        depth = *depth_stencil;
        depth.cpuDescriptor = bx_xbox_host_cpu_handle(depth_stencil->cpuDescriptor);
        translate_ending_access(&depth.DepthEndingAccess);
        translate_ending_access(&depth.StencilEndingAccess);
    }
    bx_xbox_host<ID3D12GraphicsCommandList4>(self)->BeginRenderPass(count, targets, depth_stencil ? &depth : nullptr, flags);
    delete[] targets;
}

void STDMETHODCALLTYPE bx_xbox_list_dispatch_rays(void* self, const D3D12_DISPATCH_RAYS_DESC* desc) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "DispatchRays");
    if (!desc) {
        bx_xbox_host<ID3D12GraphicsCommandList4>(self)->DispatchRays(nullptr);
        return;
    }
    D3D12_DISPATCH_RAYS_DESC copy = *desc;
    copy.RayGenerationShaderRecord.StartAddress = bx_xbox_host_gpu_va(desc->RayGenerationShaderRecord.StartAddress);
    copy.MissShaderTable.StartAddress = bx_xbox_host_gpu_va(desc->MissShaderTable.StartAddress);
    copy.HitGroupTable.StartAddress = bx_xbox_host_gpu_va(desc->HitGroupTable.StartAddress);
    copy.CallableShaderTable.StartAddress = bx_xbox_host_gpu_va(desc->CallableShaderTable.StartAddress);
    bx_xbox_host<ID3D12GraphicsCommandList4>(self)->DispatchRays(&copy);
}

void STDMETHODCALLTYPE bx_xbox_list_build_raytracing_acceleration_structure(
    void* self, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC* desc, UINT post_count,
    const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* post) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "BuildRaytracingAccelerationStructure");
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC copy{};
    D3D12_RAYTRACING_GEOMETRY_DESC* geometries = nullptr;
    const D3D12_RAYTRACING_GEOMETRY_DESC** geometry_ptrs = nullptr;
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* post_copy = nullptr;
    bool failed = false;
    if (desc) {
        copy = *desc;
        copy.DestAccelerationStructureData = bx_xbox_host_gpu_va(desc->DestAccelerationStructureData);
        copy.SourceAccelerationStructureData = bx_xbox_host_gpu_va(desc->SourceAccelerationStructureData);
        copy.ScratchAccelerationStructureData = bx_xbox_host_gpu_va(desc->ScratchAccelerationStructureData);
        const UINT n = desc->Inputs.NumDescs;
        if (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
            /* Instance descriptors live in GPU memory and hold nested BLAS title GPU VAs;
               forwarding them untranslated would hand the host invalid GPU addresses. */
            BX_VTABLE_STUB_LOG("XboxGraphicsCommandList", 119u, "BuildRaytracingAccelerationStructure(TLAS)");
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "BuildRaytracingAccelerationStructure",
                        "TLAS instance descriptors contain nested title GPU VAs in GPU memory; build skipped");
            return;
        } else if (desc->Inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL && n) {
            if (desc->Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY && desc->Inputs.pGeometryDescs) {
                geometries = new (std::nothrow) D3D12_RAYTRACING_GEOMETRY_DESC[n];
                if (!geometries) failed = true;
                else {
                    for (UINT i = 0; i < n; ++i) {
                        geometries[i] = desc->Inputs.pGeometryDescs[i];
                        translate_geometry(&geometries[i]);
                    }
                    copy.Inputs.pGeometryDescs = geometries;
                }
            } else if (desc->Inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY_OF_POINTERS && desc->Inputs.ppGeometryDescs) {
                geometries = new (std::nothrow) D3D12_RAYTRACING_GEOMETRY_DESC[n];
                geometry_ptrs = new (std::nothrow) const D3D12_RAYTRACING_GEOMETRY_DESC*[n];
                if (!geometries || !geometry_ptrs) failed = true;
                else {
                    for (UINT i = 0; i < n; ++i) {
                        if (!desc->Inputs.ppGeometryDescs[i]) {
                            geometry_ptrs[i] = nullptr;
                            continue;
                        }
                        geometries[i] = *desc->Inputs.ppGeometryDescs[i];
                        translate_geometry(&geometries[i]);
                        geometry_ptrs[i] = &geometries[i];
                    }
                    copy.Inputs.ppGeometryDescs = geometry_ptrs;
                }
            }
        }
    }
    if (!failed && post && post_count) {
        post_copy = new (std::nothrow) D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC[post_count];
        if (!post_copy) failed = true;
        else {
            for (UINT i = 0; i < post_count; ++i) {
                post_copy[i] = post[i];
                post_copy[i].DestBuffer = bx_xbox_host_gpu_va(post[i].DestBuffer);
            }
        }
    }
    if (failed) {
        bx_log_emit(BX_LOG_ERROR, "d3d12_xs", "BuildRaytracingAccelerationStructure",
                    "out of memory translating arguments; call dropped");
    } else {
        bx_xbox_host<ID3D12GraphicsCommandList4>(self)->BuildRaytracingAccelerationStructure(
            desc ? &copy : nullptr, post_count, post_copy);
    }
    delete[] geometries;
    delete[] geometry_ptrs;
    delete[] post_copy;
}

void STDMETHODCALLTYPE bx_xbox_list_emit_raytracing_postbuild_info(
    void* self, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC* desc, UINT source_count,
    const D3D12_GPU_VIRTUAL_ADDRESS* sources) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "EmitRaytracingAccelerationStructurePostbuildInfo");
    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC copy{};
    if (desc) {
        copy = *desc;
        copy.DestBuffer = bx_xbox_host_gpu_va(desc->DestBuffer);
    }
    D3D12_GPU_VIRTUAL_ADDRESS* translated = nullptr;
    if (sources && source_count) {
        translated = new (std::nothrow) D3D12_GPU_VIRTUAL_ADDRESS[source_count];
        if (!translated) {
            bx_log_emit(BX_LOG_ERROR, "d3d12_xs", "EmitRaytracingAccelerationStructurePostbuildInfo",
                        "out of memory translating arguments; call dropped");
            return;
        }
        for (UINT i = 0; i < source_count; ++i) translated[i] = bx_xbox_host_gpu_va(sources[i]);
    }
    bx_xbox_host<ID3D12GraphicsCommandList4>(self)->EmitRaytracingAccelerationStructurePostbuildInfo(
        desc ? &copy : nullptr, source_count, translated);
    delete[] translated;
}

void STDMETHODCALLTYPE bx_xbox_list_write_buffer_immediate(void* self, UINT count,
                                                           const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* params,
                                                           const D3D12_WRITEBUFFERIMMEDIATE_MODE* modes) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "WriteBufferImmediate");
    if (!count || !params) {
        bx_xbox_host<ID3D12GraphicsCommandList2>(self)->WriteBufferImmediate(count, params, modes);
        return;
    }
    constexpr UINT kInline = 16;
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER inline_copy[kInline];
    auto* copy = count <= kInline ? inline_copy : new (std::nothrow) D3D12_WRITEBUFFERIMMEDIATE_PARAMETER[count];
    if (!copy) {
        bx_log_emit(BX_LOG_ERROR, "d3d12_xs", "WriteBufferImmediate",
                    "out of memory translating arguments; call dropped");
        return;
    }
    for (UINT i = 0; i < count; ++i) {
        copy[i] = params[i];
        copy[i].Dest = bx_xbox_host_gpu_va(params[i].Dest);
    }
    bx_xbox_host<ID3D12GraphicsCommandList2>(self)->WriteBufferImmediate(count, copy, modes);
    if (copy != inline_copy) delete[] copy;
}

void STDMETHODCALLTYPE bx_xbox_list_so_set_targets(void* self, UINT start, UINT count,
                                                   const D3D12_STREAM_OUTPUT_BUFFER_VIEW* views) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "SOSetTargets");
    if (!count || !views) {
        bx_xbox_host<ID3D12GraphicsCommandList>(self)->SOSetTargets(start, count, views);
        return;
    }
    constexpr UINT kInline = 4;
    D3D12_STREAM_OUTPUT_BUFFER_VIEW inline_copy[kInline];
    auto* copy = count <= kInline ? inline_copy : new (std::nothrow) D3D12_STREAM_OUTPUT_BUFFER_VIEW[count];
    if (!copy) {
        bx_log_emit(BX_LOG_ERROR, "d3d12_xs", "SOSetTargets", "out of memory translating arguments; call dropped");
        return;
    }
    for (UINT i = 0; i < count; ++i) {
        copy[i] = views[i];
        copy[i].BufferLocation = bx_xbox_host_gpu_va(views[i].BufferLocation);
        copy[i].BufferFilledSizeLocation = bx_xbox_host_gpu_va(views[i].BufferFilledSizeLocation);
    }
    bx_xbox_host<ID3D12GraphicsCommandList>(self)->SOSetTargets(start, count, copy);
    if (copy != inline_copy) delete[] copy;
}

} // extern "C"
