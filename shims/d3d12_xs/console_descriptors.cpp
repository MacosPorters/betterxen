/*
 * Descriptors of translated console draws (#720). Active with BX_CONSOLE_SHADERS=1.
 *
 * On the console a CBV/SRV/UAV descriptor is 32 bytes of memory at its handle, and a title may
 * copy those bytes itself: the target build fills per-draw descriptor tables with memcpy, never
 * telling Direct3D. The host heap behind such a table then holds nothing at those indices.
 *
 * So that the copies can be followed:
 *   1. every CreateConstantBufferView and CreateShaderResourceView also writes a marker into the
 *      title's descriptor memory at the handle: a magic word, the id of a registry entry that
 *      holds the view, and the id's complement. The title copies the marker with its bytes;
 *   2. SetGraphicsRootDescriptorTable is noted per command list, and each translated draw
 *      records the tables bound at that moment;
 *   3. when the list is submitted, the entries the draw's shaders read (the translation's
 *      `USE` lines) are looked up through their markers and written to the host heap at the same
 *      index, before the host executes the list.
 * Direct3D's own copies (CopyDescriptors, CopyDescriptorsSimple) copy the title-side bytes as
 * well as the host descriptors, as they do on the console: the title goes on to copy from their
 * destinations by hand.
 * A constant buffer at a 256-byte-aligned address in unified title memory (ADR 0011) is read in
 * place: the host view points at the host buffer that is the title's memory, and nothing is
 * copied (BX_UNIFIED_CONSTANTS=0 turns this off). Any other constant buffer's bytes are copied from
 * title memory into the constant ring at that moment, so the host sees what the title had written
 * by submission whatever backs the title's address. The ring is made of 4 MiB upload buffers; a
 * buffer is written again only once the GPU has finished every submission that read it (a fence
 * per queue, signalled after the submission's lists), and a submission that needs more takes
 * another buffer, up to 128 MiB. Past that the copy is refused and logged, never wrapped onto
 * constants a draw still needs.
 *
 * The marker is BetterXen's own format, not the console's descriptor encoding (which is not
 * known here): a title that reads its descriptors back, rather than only copying them, would
 * see it. Entries without a marker are left as the host heap has them and are logged.
 *
 * Typed buffer loads (#822) read a table entry's constant buffer as raw loads do and unpack it by a
 * format code, written to root constants at each translated draw or dispatch from the view in the
 * entry at that moment (bx_console_set_buffer_formats). The format is the one the title gave the
 * buffer view: a constant view made for a buffer view keeps it.
 *
 * Limits, logged when met: a registered texture is kept referenced until the shim releases it
 * (placed_x.cpp releases implicit shadows the title has replaced; their markers then resolve to null
 * views); a table changed between a draw and the submission of its list is read at submission.
 */
#include "console_pipelines.h"

#include "xbox_facade.h"

#include "bx_log.h"
#include "title_memory.h"
#include "unified_memory.h"

#include <array>
#include <climits>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t kMarkerMagic = 0x31445842u;   // "BXD1"
constexpr uint32_t kSamplerMagic = 0x31535842u;   // "BXS1"
constexpr UINT kSamplerSize = 16;
constexpr UINT kDescriptorSize = 32;             // console CBV/SRV/UAV descriptor
constexpr UINT kTables = 8;                      // root parameters followed per list

void log(bx_log_level_t level, const char* event, const char* fmt, ...) {
    char detail[400];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(detail, sizeof(detail), fmt, args);
    va_end(args);
    bx_log_emit(level, "d3d12_xs", event, detail);
}

bool sampled(std::atomic<uint64_t>& counter, uint64_t* total) {
    *total = ++counter;
    return (*total & (*total - 1)) == 0;
}

enum class ViewKind : uint8_t { Cbv = 0, Srv = 1, Uav = 2 };

struct View {
    ViewKind kind = ViewKind::Cbv;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};   // host description
    uint64_t title_va = 0;                   // the title's address of the constant data
    ID3D12Resource* resource = nullptr;      // SRV/UAV: host resource, referenced
    ID3D12Resource* counter = nullptr;       // UAV: optional counter resource, referenced
    bool has_srv_desc = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    bool has_uav_desc = false;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    bool has_typed = false;                  // CBV: made for this buffer view (#822)
    D3D12_SHADER_RESOURCE_VIEW_DESC typed{};
};

std::mutex g_view_lock;
std::vector<View> g_views(1);   // id 0 is never used
std::vector<std::string> g_view_keys(1);
std::unordered_map<std::string, uint32_t> g_view_ids;
std::mutex g_sampler_lock;
std::vector<D3D12_SAMPLER_DESC> g_samplers(1);
std::unordered_map<std::string, uint32_t> g_sampler_ids;
// Sampler id each title sampler slot's host descriptor already holds, under g_sampler_lock.
// Submission rewrites a host slot only when this differs, so a slot an earlier submission may
// still be reading is not written again with the same sampler (#829 review). A slot whose id
// changes was changed in title memory, which the title does only once the GPU is done with it.
std::map<uint64_t, uint32_t> g_host_sampler;
std::unordered_map<const ID3D12Resource*, std::vector<uint32_t>> g_views_of;   // resource -> ids of its views

/* `owner`: the resource the view depends on, when the shim may release it early; an SRV/UAV's own
   resource otherwise. */
uint32_t intern(const std::string& key, const View& view, ID3D12Resource* owner = nullptr) {
    std::lock_guard<std::mutex> guard(g_view_lock);
    auto it = g_view_ids.find(key);
    if (it != g_view_ids.end()) return it->second;
    const uint32_t id = static_cast<uint32_t>(g_views.size());
    g_views.push_back(view);
    g_view_keys.push_back(key);
    if (view.resource) view.resource->AddRef();
    if (view.counter) view.counter->AddRef();
    if (const ID3D12Resource* index = owner ? owner : view.resource) g_views_of[index].push_back(id);
    if (view.counter && view.counter != view.resource) g_views_of[view.counter].push_back(id);
    g_view_ids.emplace(key, id);
    return id;
}

void write_marker(uint64_t title_handle, uint32_t id) {
    if (!bx_xbox_title_descriptors(title_handle, 1)) return;
    const uint32_t words[8] = {kMarkerMagic, id, ~id, 0, 0, 0, 0, 0};
    std::memcpy(reinterpret_cast<void*>(title_handle), words, sizeof(words));
}

bool readable(uint64_t address, uint64_t size) {
    return bx_title_memory_present(address, size);
}

/* The constant ring (see the top of the file). g_ring_lock guards everything here but t_used. */
struct RingBuffer {
    ID3D12Resource* buffer = nullptr;
    uint8_t* mapped = nullptr;
    unsigned users = 0;   // submissions that copied into it and have not reached their queue yet
    std::vector<std::pair<ID3D12Fence*, uint64_t>> until;   // free once each fence has reached its value
};
constexpr uint64_t kRingBuffer = 4ull << 20;
constexpr size_t kRingBuffers = 32;   // 128 MiB
std::mutex g_ring_lock;
std::vector<std::unique_ptr<RingBuffer>> g_ring;
RingBuffer* g_ring_current = nullptr;
uint64_t g_ring_cursor = 0;
thread_local std::vector<RingBuffer*> t_used;   // ring buffers this thread's submission copied into
struct QueueFence {
    ID3D12Fence* fence = nullptr;
    uint64_t value = 0;
};
std::unordered_map<const void*, QueueFence> g_ring_fences;   // per queue
std::atomic<uint64_t> g_ring_full{0};

bool ring_free_locked(const RingBuffer& r) {
    if (r.users) return false;
    for (const auto& [fence, value] : r.until) {
        if (fence->GetCompletedValue() < value) return false;
    }
    return true;
}

// Waits up to 2 s for a ring buffer no submission being prepared uses, the one whose fences are
// lowest first. g_ring_lock held.
RingBuffer* ring_wait_locked() {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    RingBuffer* got = nullptr;
    for (auto& r : g_ring) {
        if (r.get() == g_ring_current || r->users || !event) continue;
        bool done = true;
        for (const auto& [fence, value] : r->until) {
            if (fence->GetCompletedValue() >= value) continue;
            done = SUCCEEDED(fence->SetEventOnCompletion(value, event)) && WaitForSingleObject(event, 2000) == WAIT_OBJECT_0;
            if (!done) break;
        }
        if (done) {
            got = r.get();
            break;
        }
    }
    if (event) CloseHandle(event);
    return got;
}

RingBuffer* ring_make(ID3D12Device* device) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kRingBuffer;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto r = std::make_unique<RingBuffer>();
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               __uuidof(ID3D12Resource), reinterpret_cast<void**>(&r->buffer))) ||
        FAILED(r->buffer->Map(0, nullptr, reinterpret_cast<void**>(&r->mapped)))) {
        if (r->buffer) r->buffer->Release();
        return nullptr;
    }
    g_ring.push_back(std::move(r));
    const size_t n = g_ring.size();
    if (n > 1 && (n & (n - 1)) == 0) {
        log(BX_LOG_INFO, "constant_ring", "the constant ring grew to %zu buffers (%llu MiB): the draws in flight need that much", n,
            static_cast<unsigned long long>(n * (kRingBuffer >> 20)));
    }
    return g_ring.back().get();
}

/* The constant data at `title_va`, copied to the constant ring at a 256-byte-aligned offset. */
bool constant_copy(ID3D12Device* device, uint64_t title_va, uint64_t size, D3D12_CONSTANT_BUFFER_VIEW_DESC* out) {
    if (!size || size > 65536 || !readable(title_va, size)) return false;
    const uint64_t aligned = (size + 255) & ~255ull;
    std::lock_guard<std::mutex> guard(g_ring_lock);
    if (!g_ring_current || g_ring_cursor + aligned > kRingBuffer) {
        RingBuffer* next = nullptr;
        for (auto& r : g_ring) {
            if (r.get() != g_ring_current && ring_free_locked(*r)) {
                next = r.get();
                break;
            }
        }
        if (!next && g_ring.size() < kRingBuffers) next = ring_make(device);
        if (!next) next = ring_wait_locked();
        if (!next) {
            uint64_t total = 0;
            if (sampled(g_ring_full, &total)) {
                log(BX_LOG_WARN, "constant_ring",
                    "the constant ring is full (%zu buffers, all read by work in flight or by this submission); a constant buffer "
                    "is not copied and its draw reads what the host view had; total=%llu",
                    g_ring.size(), static_cast<unsigned long long>(total));
            }
            return false;
        }
        next->until.clear();
        g_ring_current = next;
        g_ring_cursor = 0;
    }
    RingBuffer* r = g_ring_current;
    std::memset(r->mapped + g_ring_cursor, 0, aligned);
    std::memcpy(r->mapped + g_ring_cursor, reinterpret_cast<const void*>(title_va), size);
    bx_title_copy_count(BxTitleCopy::ConstantCopy, size);
    out->BufferLocation = r->buffer->GetGPUVirtualAddress() + g_ring_cursor;
    out->SizeInBytes = static_cast<UINT>(aligned);
    g_ring_cursor += aligned;
    bool listed = false;
    for (RingBuffer* used : t_used) listed = listed || used == r;
    if (!listed) {
        t_used.push_back(r);
        ++r->users;
    }
    return true;
}

bool unified_constants() {
    static const bool on = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("BX_UNIFIED_CONSTANTS", v, sizeof(v)) == 1 && v[0] == '0');
    }();
    return on;
}

/* A view of the constant data at `title_va` in title memory itself: only at a 256-byte-aligned
   address (the PC contract for a constant buffer view's location) in unified title memory. */
bool constant_in_place(uint64_t title_va, uint64_t size, D3D12_CONSTANT_BUFFER_VIEW_DESC* out) {
    if (!size || size > 65536 || (title_va & 255) || !unified_constants() || !bx_unified_enabled()) return false;
    const uint64_t aligned = (size + 255) & ~255ull;
    D3D12_GPU_VIRTUAL_ADDRESS host = 0;
    if (!bx_unified_gpu_va(title_va, aligned, &host) || (host & 255)) return false;
    out->BufferLocation = host;
    out->SizeInBytes = static_cast<UINT>(aligned);
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        log(BX_LOG_INFO, "constant_ring",
            "constant buffers at 256-byte-aligned addresses in unified title memory are read in place, not copied "
            "(BX_UNIFIED_CONSTANTS=0 copies them)");
    }
    return true;
}

struct Draw {
    std::shared_ptr<BxConsolePipeline> pipeline;
    uint64_t tables[kTables];
};

std::mutex g_list_lock;
std::unordered_map<const void*, std::vector<Draw>> g_draws;                       // per list, since its reset
std::unordered_map<const void*, std::array<uint64_t, kTables>> g_tables;          // graphics title table handles bound
std::unordered_map<const void*, std::array<uint64_t, kTables>> g_compute_tables;  // compute title table handles bound

std::atomic<uint64_t> g_resolved{0};
std::atomic<uint64_t> g_unmarked{0};

void resolve_sampler(ID3D12Device* device, const char* key, const BxConsoleUse& use, uint64_t entry) {
    uint32_t words[4]{};
    std::memcpy(words, reinterpret_cast<const void*>(entry), sizeof(words));
    D3D12_SAMPLER_DESC desc{};
    bool marked = false;
    if (words[0] == kSamplerMagic && words[1] != 0 && words[2] == ~words[1]) {
        std::lock_guard<std::mutex> guard(g_sampler_lock);
        marked = words[1] < g_samplers.size();
        if (marked) desc = g_samplers[words[1]];
    }
    if (marked) {
        {
            std::lock_guard<std::mutex> guard(g_sampler_lock);
            auto [it, inserted] = g_host_sampler.try_emplace(entry, words[1]);
            if (!inserted && it->second == words[1]) return;   // the host slot already holds it
            it->second = words[1];
        }
        device->CreateSampler(&desc, bx_xbox_host_cpu_handle({static_cast<SIZE_T>(entry)}));
        ++g_resolved;
    } else {
        uint64_t total = 0;
        if (sampled(g_unmarked, &total)) {
            log(BX_LOG_WARN, "console_descriptor",
                "pipeline %s reads sampler entry %u of root parameter %u without a tracked sampler; left as the host heap has it; total=%llu",
                key, use.entry, use.param, static_cast<unsigned long long>(total));
        }
    }
}

/* Writes the host view for one table entry a translated draw or dispatch uses. */
void resolve(ID3D12Device* device, const char* key, const BxConsoleUse& use, uint64_t entry, BxTextureUploads* uploads) {
    uint32_t words[8] = {};
    std::memcpy(words, reinterpret_cast<const void*>(entry), sizeof(words));
    View view;
    bool ok = words[0] == kMarkerMagic && words[2] == ~words[1];
    if (ok) {
        std::lock_guard<std::mutex> guard(g_view_lock);
        ok = words[1] != 0 && words[1] < g_views.size();
        if (ok) view = g_views[words[1]];
        // Held for this resolve: bx_console_forget_resource may drop the registry's reference.
        if (ok && view.resource) view.resource->AddRef();
        if (ok && view.counter) view.counter->AddRef();
    }
    if (ok && view.resource) bx_xbox_note_resource_use(view.resource, 4);   // diagnostic; outside g_view_lock
    const D3D12_CPU_DESCRIPTOR_HANDLE host = bx_xbox_host_cpu_handle({static_cast<SIZE_T>(entry)});
    uint64_t total = 0;
    // A view whose resource the shim has released (an implicit shadow the title replaced) resolves
    // to a null view: never to memory that is gone.
    const bool released = ok && view.kind != ViewKind::Cbv && !view.resource;
    const bool wants_uav = use.kind == BxConsoleUseKind::UavBuf || use.kind == BxConsoleUseKind::UavTex;
    if (ok && use.kind == BxConsoleUseKind::Cb && view.kind == ViewKind::Cbv) {
        bx_xbox_survey_cbv(view.title_va, true);   // diagnostic (unified-memory survey)
        D3D12_CONSTANT_BUFFER_VIEW_DESC copy{};
        if (constant_in_place(view.title_va, view.cbv.SizeInBytes, &copy) ||
            constant_copy(device, view.title_va, view.cbv.SizeInBytes, &copy)) {
            device->CreateConstantBufferView(&copy, host);
        } else {
            device->CreateConstantBufferView(view.cbv.BufferLocation ? &view.cbv : nullptr, host);
        }
        ++g_resolved;
    } else if (ok && use.kind == BxConsoleUseKind::Tex && view.kind == ViewKind::Srv && !(released && !view.has_srv_desc)) {
        // A texture placed in title memory is read through a copy of its contents (#745).
        ID3D12Resource* contents = released ? nullptr : bx_xbox_texture_contents(view.resource, uploads);
        device->CreateShaderResourceView(contents, view.has_srv_desc ? &view.srv : nullptr, host);
        ++g_resolved;
    } else if (ok && use.kind == BxConsoleUseKind::Tex && view.kind == ViewKind::Uav && !released && view.resource) {
        // A compute shader reading a RWTexture via image_load requests TEX while the title bound a UAV.
        ID3D12Resource* contents = bx_xbox_texture_contents(view.resource, uploads);
        device->CreateShaderResourceView(contents, nullptr, host);
        ++g_resolved;
    } else if (ok && wants_uav && view.kind == ViewKind::Uav && !(released && !view.has_uav_desc)) {
        device->CreateUnorderedAccessView(released ? nullptr : view.resource, released ? nullptr : view.counter,
                                          view.has_uav_desc ? &view.uav : nullptr, host);
        ++g_resolved;
    } else if (sampled(g_unmarked, &total)) {
        const char* kind_name = use.kind == BxConsoleUseKind::Cb ? "constant buffer"
                                : use.kind == BxConsoleUseKind::Tex ? "texture"
                                : use.kind == BxConsoleUseKind::UavBuf ? "UAV buffer"
                                                                       : "UAV texture";
        log(BX_LOG_WARN, "console_descriptor",
            "pipeline %s uses %s entry %u of root parameter %u, which holds %s (%08x %08x %08x %08x); left as the host heap has it; "
            "total=%llu, resolved=%llu",
            key, kind_name, use.entry, use.param,
            ok ? "a view of another kind" : "no view this layer created", words[0], words[1], words[2], words[3],
            static_cast<unsigned long long>(total), static_cast<unsigned long long>(g_resolved.load()));
    }
    if (ok && view.resource) view.resource->Release();
    if (ok && view.counter) view.counter->Release();
}

} // namespace

void bx_console_mark_cbv_of(uint64_t title_handle, uint64_t title_va, const D3D12_CONSTANT_BUFFER_VIEW_DESC& host_desc,
                            ID3D12Resource* owner, const D3D12_SHADER_RESOURCE_VIEW_DESC* typed) {
    if (!bx_console_shaders_enabled() || !title_handle) return;
    View view;
    view.cbv = host_desc;
    view.title_va = title_va;
    view.has_typed = typed != nullptr;
    if (typed) view.typed = *typed;
    char key[112];
    std::snprintf(key, sizeof(key), "c%llx:%llx:%u:%d:%u:%u:%u", static_cast<unsigned long long>(title_va),
                  static_cast<unsigned long long>(host_desc.BufferLocation), host_desc.SizeInBytes, typed ? 1 : 0,
                  typed ? static_cast<unsigned>(typed->Format) : 0u, typed ? typed->Shader4ComponentMapping : 0u,
                  typed ? static_cast<unsigned>(typed->Buffer.Flags) | (typed->Buffer.StructureByteStride << 8) : 0u);
    write_marker(title_handle, intern(key, view, owner));
}

void bx_console_mark_cbv(uint64_t title_handle, uint64_t title_va, const D3D12_CONSTANT_BUFFER_VIEW_DESC& host_desc) {
    bx_console_mark_cbv_of(title_handle, title_va, host_desc, nullptr);
}

void bx_console_forget_resource(ID3D12Resource* resource) {
    if (!resource) return;
    std::vector<ID3D12Resource*> references;
    {
        std::lock_guard<std::mutex> guard(g_view_lock);
        auto it = g_views_of.find(resource);
        if (it == g_views_of.end()) return;
        for (const uint32_t id : it->second) {
            View& v = g_views[id];
            if (v.resource == resource) {
                references.push_back(resource);
                v.resource = nullptr;
            }
            if (v.counter == resource) {
                references.push_back(resource);
                v.counter = nullptr;
            }
            if (v.kind == ViewKind::Cbv) v.cbv.BufferLocation = 0;   // the fallback lay in the released buffer
            // A new view made later with the same description gets a new id.
            auto key = g_view_ids.find(g_view_keys[id]);
            if (key != g_view_ids.end() && key->second == id) g_view_ids.erase(key);
        }
        g_views_of.erase(it);
    }
    for (ID3D12Resource* r : references) r->Release();
}

void bx_console_mark_srv(uint64_t title_handle, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* host_desc) {
    if (!bx_console_shaders_enabled() || !title_handle || !host) return;
    View view;
    view.kind = ViewKind::Srv;
    view.resource = host;
    view.has_srv_desc = host_desc != nullptr;
    if (host_desc) view.srv = *host_desc;
    std::string key = "s" + std::to_string(reinterpret_cast<uintptr_t>(host)) + ":";
    if (host_desc) key.append(reinterpret_cast<const char*>(host_desc), sizeof(*host_desc));
    write_marker(title_handle, intern(key, view));
}

void bx_console_mark_sampler(uint64_t title_handle, const D3D12_SAMPLER_DESC& host_desc) {
    if (!bx_console_shaders_enabled() || !bx_xbox_title_descriptors(title_handle, 1, kSamplerSize)) return;
    uint32_t id;
    {
        const std::string key(reinterpret_cast<const char*>(&host_desc), sizeof(host_desc));
        std::lock_guard<std::mutex> guard(g_sampler_lock);
        auto [i, inserted] = g_sampler_ids.try_emplace(key, static_cast<uint32_t>(g_samplers.size()));
        if (inserted) g_samplers.push_back(host_desc);
        id = i->second;
        g_host_sampler[title_handle] = id;   // the caller wrote this sampler to the host slot
    }
    const uint32_t words[4] = {kSamplerMagic, id, ~id, 0};
    std::memcpy(reinterpret_cast<void*>(title_handle), words, sizeof(words));
}

void bx_console_mark_uav(uint64_t title_handle, ID3D12Resource* host, ID3D12Resource* counter,
                         const D3D12_UNORDERED_ACCESS_VIEW_DESC* host_desc) {
    // No resource with a description is a null view (a depth-stencil texture's, console_formats.cpp).
    if (!bx_console_shaders_enabled() || !title_handle || (!host && !host_desc)) return;
    View view;
    view.kind = ViewKind::Uav;
    view.resource = host;
    view.counter = counter;
    view.has_uav_desc = host_desc != nullptr;
    if (host_desc) view.uav = *host_desc;
    std::string key = "u" + std::to_string(reinterpret_cast<uintptr_t>(host)) + ":" +
                      std::to_string(reinterpret_cast<uintptr_t>(counter)) + ":";
    if (host_desc) key.append(reinterpret_cast<const char*>(host_desc), sizeof(*host_desc));
    write_marker(title_handle, intern(key, view));
}

void bx_console_copy_title(uint64_t dest, uint64_t src, UINT count, UINT stride) {
    if (!bx_console_shaders_enabled() || !count || dest == src) return;
    if (!bx_xbox_title_descriptors(dest, count, stride) || !bx_xbox_title_descriptors(src, count, stride)) {
        // The host slots changed but their source is unknown: resolve them again at submission.
        if (stride == kSamplerSize) bx_console_forget_sampler_slots(dest, UINT64{stride} * count);
        return;
    }
    std::memmove(reinterpret_cast<void*>(dest), reinterpret_cast<const void*>(src), static_cast<size_t>(stride) * count);
    if (stride != kSamplerSize) return;
    // The host copy moved the host descriptors too: the destination slots hold what the sources did.
    std::lock_guard<std::mutex> guard(g_sampler_lock);
    std::vector<std::pair<bool, uint32_t>> held(count);
    for (UINT i = 0; i < count; ++i) {
        auto it = g_host_sampler.find(src + UINT64{stride} * i);
        if (it != g_host_sampler.end()) held[i] = {true, it->second};
    }
    for (UINT i = 0; i < count; ++i) {
        const uint64_t slot = dest + UINT64{stride} * i;
        if (held[i].first) g_host_sampler[slot] = held[i].second;
        else g_host_sampler.erase(slot);
    }
}

void bx_console_forget_sampler_slots(uint64_t base, uint64_t bytes) {
    std::lock_guard<std::mutex> guard(g_sampler_lock);
    g_host_sampler.erase(g_host_sampler.lower_bound(base), g_host_sampler.lower_bound(base + bytes));
}

void bx_console_note_table(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_handle) {
    if (!bx_console_shaders_enabled() || param >= kTables) return;
    std::lock_guard<std::mutex> guard(g_list_lock);
    g_tables[list][param] = title_handle;
}

void bx_console_note_compute_table(ID3D12GraphicsCommandList* list, UINT param, uint64_t title_handle) {
    if (!bx_console_shaders_enabled() || param >= kTables) return;
    std::lock_guard<std::mutex> guard(g_list_lock);
    g_compute_tables[list][param] = title_handle;
}

static void record_work(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline,
                        const std::unordered_map<const void*, std::array<uint64_t, kTables>>& table_map) {
    std::lock_guard<std::mutex> guard(g_list_lock);
    Draw draw{pipeline, {}};
    auto bound = table_map.find(list);
    if (bound != table_map.end()) std::memcpy(draw.tables, bound->second.data(), sizeof(draw.tables));
    std::vector<Draw>& draws = g_draws[list];
    // Consecutive draws/dispatches with the same pipeline and tables resolve the same entries.
    if (!draws.empty() && draws.back().pipeline == pipeline && std::memcmp(draws.back().tables, draw.tables, sizeof(draw.tables)) == 0) {
        return;
    }
    draws.push_back(std::move(draw));
}

void bx_console_record_draw(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline) {
    record_work(list, pipeline, g_tables);
}

void bx_console_record_dispatch(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline) {
    record_work(list, pipeline, g_compute_tables);
}

bool bx_console_dispatch_bound(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline) {
    ID3D12Device* device = nullptr;
    const BxConsoleUse* uses = nullptr;
    size_t use_count = 0;
    const char* key = "";
    if (!bx_console_pipeline_info(pipeline.get(), &device, &uses, &use_count, &key)) return true;
    std::array<uint64_t, kTables> tables{};
    {
        std::lock_guard<std::mutex> guard(g_list_lock);
        auto bound = g_compute_tables.find(list);
        if (bound != g_compute_tables.end()) tables = bound->second;
    }
    for (size_t u = 0; u < use_count; ++u) {
        if (uses[u].param >= kTables || !tables[uses[u].param]) continue;
        // Samplers live in their own heap and are resolved at submission; any entry dispatches.
        if (uses[u].kind == BxConsoleUseKind::Sampler) continue;
        const uint64_t entry = tables[uses[u].param] + static_cast<uint64_t>(kDescriptorSize) * uses[u].entry;
        if (!bx_xbox_title_descriptors(entry, 1)) continue;
        uint32_t words[4] = {};
        std::memcpy(words, reinterpret_cast<const void*>(entry), sizeof(words));
        bool marked = words[0] == kMarkerMagic && words[2] == ~words[1];
        ViewKind kind = ViewKind::Cbv;
        if (marked) {
            std::lock_guard<std::mutex> guard(g_view_lock);
            marked = words[1] != 0 && words[1] < g_views.size();
            if (marked) kind = g_views[words[1]].kind;
        }
        const BxConsoleUseKind want = uses[u].kind;
        const bool fits = marked && (want == BxConsoleUseKind::Cb    ? kind == ViewKind::Cbv
                                     : want == BxConsoleUseKind::Tex ? kind != ViewKind::Cbv
                                                                     : kind == ViewKind::Uav);
        if (fits) continue;
        static std::atomic<uint64_t> unbound{0};
        uint64_t total = 0;
        if (sampled(unbound, &total)) {
            log(BX_LOG_WARN, "console_dispatch_unbound",
                "compute pipeline %s is not dispatched: %s entry %u of root parameter %u holds %s (%08x %08x); total=%llu", key,
                want == BxConsoleUseKind::Cb ? "constant buffer" : want == BxConsoleUseKind::Tex ? "texture" : "UAV", uses[u].entry,
                uses[u].param, marked ? "a view of another kind" : "no view this layer created", words[0], words[1],
                static_cast<unsigned long long>(total));
        }
        return false;
    }
    return true;
}

namespace {

/* Format codes of typed buffer loads (#822); the contract is gfx10-translate's FORMAT_KIND_*:
   bits 3:0 kind, 6:4 components, 7 integer, 15:8 element bytes. 0: not translated (raw dwords). */
constexpr uint32_t kKind32 = 1, kKind16Float = 2, kKind8Unorm = 3, kKind1010102Unorm = 4;

struct BufferFormat {
    DXGI_FORMAT format;
    uint32_t kind, components, integer, bytes;
};
constexpr BufferFormat kBufferFormats[] = {
    {DXGI_FORMAT_R32_FLOAT, kKind32, 1, 0, 4},
    {DXGI_FORMAT_R32_UINT, kKind32, 1, 1, 4},
    {DXGI_FORMAT_R32_SINT, kKind32, 1, 1, 4},
    {DXGI_FORMAT_R32G32_FLOAT, kKind32, 2, 0, 8},
    {DXGI_FORMAT_R32G32_UINT, kKind32, 2, 1, 8},
    {DXGI_FORMAT_R32G32_SINT, kKind32, 2, 1, 8},
    {DXGI_FORMAT_R32G32B32_FLOAT, kKind32, 3, 0, 12},
    {DXGI_FORMAT_R32G32B32_UINT, kKind32, 3, 1, 12},
    {DXGI_FORMAT_R32G32B32_SINT, kKind32, 3, 1, 12},
    {DXGI_FORMAT_R32G32B32A32_FLOAT, kKind32, 4, 0, 16},
    {DXGI_FORMAT_R32G32B32A32_UINT, kKind32, 4, 1, 16},
    {DXGI_FORMAT_R32G32B32A32_SINT, kKind32, 4, 1, 16},
    {DXGI_FORMAT_R16_FLOAT, kKind16Float, 1, 0, 2},
    {DXGI_FORMAT_R16G16_FLOAT, kKind16Float, 2, 0, 4},
    {DXGI_FORMAT_R16G16B16A16_FLOAT, kKind16Float, 4, 0, 8},
    {DXGI_FORMAT_R8_UNORM, kKind8Unorm, 1, 0, 1},
    {DXGI_FORMAT_R8G8_UNORM, kKind8Unorm, 2, 0, 2},
    {DXGI_FORMAT_R8G8B8A8_UNORM, kKind8Unorm, 4, 0, 4},
    {DXGI_FORMAT_R10G10B10A2_UNORM, kKind1010102Unorm, 4, 0, 4},
};

constexpr size_t kFormatSlots = 8;   // gfx10-translate FORMAT_SLOTS

/* Why a typed binding gets code 0. */
enum FormatMiss : uint32_t { NoTable, NoView, NoBufferFormat, NotBuffer, RawOrStructured, Mapping, Untranslated };
const char* const kFormatMiss[] = {
    "no bound table",
    "no view this layer created",
    "a view without a buffer format",
    "a view that is not of a buffer",
    "a raw or structured view, which has no format",
    "a component mapping other than the default",
    "a format typed buffer loads do not translate",
};

/* The code of a typed buffer view, or 0 with the reason in `miss`. */
uint32_t buffer_format_code(const D3D12_SHADER_RESOURCE_VIEW_DESC& v, FormatMiss* miss) {
    if (v.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        *miss = NotBuffer;
        return 0;
    }
    if ((v.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) || v.Buffer.StructureByteStride) {
        *miss = RawOrStructured;
        return 0;
    }
    if (v.Shader4ComponentMapping != D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING) {
        *miss = Mapping;
        return 0;
    }
    for (const BufferFormat& f : kBufferFormats) {
        if (f.format == v.Format) return f.kind | (f.components << 4) | (f.integer << 7) | (f.bytes << 8);
    }
    *miss = Untranslated;
    return 0;
}

std::mutex g_format_log_lock;
std::unordered_set<uint64_t> g_format_logged;   // (format << 8 | reason) already logged

} // namespace

void bx_console_set_buffer_formats(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline,
                                   bool compute) {
    const BxConsoleUse* formats = nullptr;
    size_t count = 0;
    UINT param = UINT_MAX;
    if (!bx_console_pipeline_formats(pipeline.get(), &formats, &count, &param) || !count || param == UINT_MAX) return;
    std::array<uint64_t, kTables> tables{};
    {
        std::lock_guard<std::mutex> guard(g_list_lock);
        const auto& map = compute ? g_compute_tables : g_tables;
        auto bound = map.find(list);
        if (bound != map.end()) tables = bound->second;
    }
    uint32_t codes[kFormatSlots] = {};
    const size_t n = count < kFormatSlots ? count : kFormatSlots;
    for (size_t k = 0; k < n; ++k) {
        FormatMiss why = NoTable;
        const uint64_t entry = formats[k].param < kTables && tables[formats[k].param]
                                   ? tables[formats[k].param] + static_cast<uint64_t>(kDescriptorSize) * formats[k].entry
                                   : 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        if (entry && bx_xbox_title_descriptors(entry, 1)) {
            uint32_t words[3] = {};
            std::memcpy(words, reinterpret_cast<const void*>(entry), sizeof(words));
            why = NoView;
            if (words[0] == kMarkerMagic && words[2] == ~words[1]) {
                std::lock_guard<std::mutex> guard(g_view_lock);
                if (words[1] != 0 && words[1] < g_views.size()) {
                    const View& view = g_views[words[1]];
                    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc = view.kind == ViewKind::Cbv && view.has_typed ? &view.typed
                                                                  : view.kind == ViewKind::Srv && view.has_srv_desc ? &view.srv
                                                                                                                     : nullptr;
                    why = NoBufferFormat;
                    if (desc) {
                        format = desc->Format;
                        codes[k] = buffer_format_code(*desc, &why);
                    }
                }
            }
        }
        if (codes[k]) continue;
        // Logged once per format and reason: the shader reads raw dwords for this binding.
        const uint64_t once = (static_cast<uint64_t>(format) << 8) | why;
        bool first = false;
        {
            std::lock_guard<std::mutex> guard(g_format_log_lock);
            first = g_format_logged.insert(once).second;
        }
        if (first) {
            const char* key = "";
            ID3D12Device* device = nullptr;
            const BxConsoleUse* uses = nullptr;
            size_t use_count = 0;
            bx_console_pipeline_info(pipeline.get(), &device, &uses, &use_count, &key);
            log(BX_LOG_WARN, "console_buffer_format",
                "pipeline %s reads typed buffer entry %u of root parameter %u through %s (DXGI format %u); its typed loads read raw dwords",
                key, formats[k].entry, formats[k].param, kFormatMiss[why], static_cast<unsigned>(format));
        }
    }
    if (compute) {
        list->SetComputeRoot32BitConstants(param, static_cast<UINT>(n), codes, 0);
    } else {
        list->SetGraphicsRoot32BitConstants(param, static_cast<UINT>(n), codes, 0);
    }
}

void bx_console_descriptors_reset(ID3D12GraphicsCommandList* list) {
    std::lock_guard<std::mutex> guard(g_list_lock);
    g_draws.erase(list);
    g_tables.erase(list);
    g_compute_tables.erase(list);
}

namespace {

/* Per queue: a list of the shim's own that uploads texture contents (placed_x.cpp) ahead of the
   title's lists, its allocators in turn, and a fence for both (#745). */
struct UploadContext {
    static constexpr UINT kTurns = 4;
    std::mutex lock;
    ID3D12CommandAllocator* allocators[kTurns] = {};
    UINT64 allocator_values[kTurns] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;
    UINT64 next = 1;
    UINT turn = 0;
    bool failed = false;
};
std::mutex g_upload_lock;
std::unordered_map<const void*, std::unique_ptr<UploadContext>> g_uploads;

UploadContext* upload_context(ID3D12CommandQueue* queue) {
    UploadContext* ctx = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_upload_lock);
        auto& slot = g_uploads[queue];
        if (!slot) slot = std::make_unique<UploadContext>();
        ctx = slot.get();
    }
    std::lock_guard<std::mutex> guard(ctx->lock);
    if (ctx->list || ctx->failed) return ctx->failed ? nullptr : ctx;
    ID3D12Device* device = nullptr;
    HRESULT hr = queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device));
    const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
    for (UINT i = 0; SUCCEEDED(hr) && i < UploadContext::kTurns; ++i) {
        hr = device->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&ctx->allocators[i]));
    }
    if (SUCCEEDED(hr)) {
        hr = device->CreateCommandList(0, type, ctx->allocators[0], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                       reinterpret_cast<void**>(&ctx->list));
    }
    if (SUCCEEDED(hr)) hr = ctx->list->Close();
    if (SUCCEEDED(hr)) hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&ctx->fence));
    if (device) device->Release();
    ctx->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr) || !ctx->event) {
        ctx->failed = true;
        log(BX_LOG_WARN, "texture_upload", "no upload list for this queue (hr=0x%08lx); texture contents are not uploaded on it",
            static_cast<unsigned long>(FAILED(hr) ? hr : E_OUTOFMEMORY));
        return nullptr;
    }
    return ctx;
}

} // namespace

void bx_console_submitted(ID3D12CommandQueue* queue) {
    if (t_used.empty()) return;
    std::vector<RingBuffer*> used;
    used.swap(t_used);
    std::lock_guard<std::mutex> guard(g_ring_lock);
    QueueFence& qf = g_ring_fences[queue];
    if (!qf.fence) {
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) && device) {
            device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&qf.fence));
            device->Release();
        }
    }
    if (!qf.fence || FAILED(queue->Signal(qf.fence, qf.value + 1))) {
        // Without a fence these ring buffers are never known to be free: they stay in use.
        log(BX_LOG_WARN, "constant_ring", "no fence for this queue; %zu constant ring buffer(s) are not reused", used.size());
        return;
    }
    ++qf.value;
    for (RingBuffer* r : used) {
        --r->users;
        bool updated = false;
        for (auto& entry : r->until) {
            if (entry.first == qf.fence) {
                entry.second = qf.value;
                updated = true;
            }
        }
        if (!updated) r->until.emplace_back(qf.fence, qf.value);
    }
}

void bx_console_submit(ID3D12CommandQueue* queue, ID3D12CommandList* const* host_lists, UINT count) {
    if (!bx_console_shaders_enabled()) return;
    std::vector<Draw> draws;
    {
        std::lock_guard<std::mutex> guard(g_list_lock);
        for (UINT i = 0; i < count; ++i) {
            auto it = g_draws.find(host_lists[i]);
            if (it != g_draws.end()) draws.insert(draws.end(), it->second.begin(), it->second.end());
        }
    }
    if (draws.empty()) return;
    UploadContext* ctx = queue ? upload_context(queue) : nullptr;
    std::unique_lock<std::mutex> held;
    BxTextureUploads uploads{nullptr, nullptr, 0, false, nullptr};
    UINT turn = 0;
    if (ctx) {
        held = std::unique_lock<std::mutex>(ctx->lock);
        turn = ctx->turn % UploadContext::kTurns;
        if (ctx->fence->GetCompletedValue() < ctx->allocator_values[turn]) {
            ctx->fence->SetEventOnCompletion(ctx->allocator_values[turn], ctx->event);
            WaitForSingleObject(ctx->event, 2000);
        }
        if (SUCCEEDED(ctx->allocators[turn]->Reset()) && SUCCEEDED(ctx->list->Reset(ctx->allocators[turn], nullptr))) {
            uploads = BxTextureUploads{ctx->list, ctx->fence, ctx->next, false, queue};
        }
    }
    std::unordered_set<uint64_t> done;   // entries written for this submission
    for (const Draw& draw : draws) {
        ID3D12Device* device = nullptr;
        const BxConsoleUse* uses = nullptr;
        size_t use_count = 0;
        const char* key = "";
        if (!bx_console_pipeline_info(draw.pipeline.get(), &device, &uses, &use_count, &key)) continue;
        for (size_t u = 0; u < use_count; ++u) {
            if (uses[u].param >= kTables || !draw.tables[uses[u].param]) continue;
            const bool sampler = uses[u].kind == BxConsoleUseKind::Sampler;
            const UINT stride = sampler ? kSamplerSize : kDescriptorSize;
            const uint64_t entry = draw.tables[uses[u].param] + static_cast<uint64_t>(stride) * uses[u].entry;
            if (!bx_xbox_title_descriptors(entry, 1, stride)) continue;
            if (!done.insert(entry * 8 + static_cast<uint64_t>(uses[u].kind)).second) continue;
            if (sampler) resolve_sampler(device, key, uses[u], entry);
            else resolve(device, key, uses[u], entry, uploads.list ? &uploads : nullptr);
        }
        // Texture arrays (descriptor indexing): the shader may read any entry of the table, so each
        // entry holding a shader resource view this layer made is resolved. Other entries are the
        // table's constant buffers, UAVs or unused slots, and are left as they are.
        const BxConsoleUse* arrays = nullptr;
        size_t array_count = 0;
        if (!bx_console_pipeline_arrays(draw.pipeline.get(), &arrays, &array_count)) continue;
        for (size_t a = 0; a < array_count; ++a) {
            if (arrays[a].param >= kTables || !draw.tables[arrays[a].param]) continue;
            for (UINT e = 0; e < arrays[a].entry; ++e) {
                const uint64_t entry = draw.tables[arrays[a].param] + static_cast<uint64_t>(kDescriptorSize) * e;
                if (!bx_xbox_title_descriptors(entry, 1)) break;
                uint32_t words[3] = {};
                std::memcpy(words, reinterpret_cast<const void*>(entry), sizeof(words));
                if (words[0] != kMarkerMagic || words[2] != ~words[1]) continue;
                {
                    std::lock_guard<std::mutex> guard(g_view_lock);
                    if (words[1] == 0 || words[1] >= g_views.size() || g_views[words[1]].kind != ViewKind::Srv) continue;
                }
                const BxConsoleUse use{BxConsoleUseKind::Tex, arrays[a].param, e};
                if (!done.insert(entry * 8 + static_cast<uint64_t>(use.kind)).second) continue;
                resolve(device, key, use, entry, uploads.list ? &uploads : nullptr);
            }
        }
    }
    if (uploads.list) {
        ctx->list->Close();
        if (uploads.recorded) {
            ID3D12CommandList* lists[] = {ctx->list};
            queue->ExecuteCommandLists(1, lists);
            queue->Signal(ctx->fence, uploads.value);
            ctx->allocator_values[turn] = uploads.value;
            ++ctx->next;
            ++ctx->turn;
        }
    }
}
