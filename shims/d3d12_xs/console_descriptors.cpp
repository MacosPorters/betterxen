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
 * title memory into the upload ring at that moment, so the host sees what the title had written by
 * submission whatever backs the title's address.
 *
 * Limit of reading in place: the host view names a cover (unified_memory.h). When the title maps
 * other pages under that range, the cover is retired and released 64 queue submissions later.
 * Views are resolved again at every submission, so a submission after the remap gets a new cover
 * over the new pages. Work submitted before the remap and still running reads the old pages (on
 * the console it would read the new ones); it would name a released buffer only if it were still
 * running 64 submissions later. Memory bound by address has the same limit.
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
 * Descriptor indexing (#855, #822): a draw or dispatch whose shaders read a table at computed entries
 * gets an array slice of it (struct Slice): host descriptors in a ring past the title's in the
 * table's heap (descriptor_heaps.cpp), bound when the work is recorded and filled at submission with
 * each entry as a texture and as a raw buffer, and a metadata buffer of the entry count and each
 * entry's format code and stride. A buffer entry is read from a copy of its title memory (up to
 * 64 KiB, and up to kSliceCopyBudget per submission), else from its host buffer (logged). A slice a
 * recorded list holds is not given to another table until the list is reset (RingState).
 *
 * The upload ring that holds those copies and the constant copies is fenced per submission
 * (ring_put): a copy never goes over bytes a submission still in flight may read. It grows by 4 MiB
 * buffers when a submission needs more, up to 128 MiB, and shrinks back when they go unused.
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

#include <algorithm>
#include <array>
#include <climits>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
    ID3D12Resource* owner = nullptr;         // CBV: the buffer `cbv` lies in, not referenced (cleared when released)
    uint64_t bytes = 0;                      // CBV of a buffer view: the view's size (`cbv` stops at 64 KiB)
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
    g_views.back().owner = owner;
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

/* The upload ring: 4 MiB upload buffers, and the one copies go to now. A buffer holds the ring-fence
   values (per queue) of the submissions that copied into it, and is written again only once each of
   them has completed: each bx_console_submit that copies gets a value of its queue's ring fence,
   signaled after the submission's lists (bx_console_submitted), so a copy never goes over bytes a
   submission still in flight, or the one being prepared, may read. When no buffer is free another
   is made, up to 128 MiB; past that a copy waits, without holding the ring, up to 2 s in all for a
   buffer only earlier submissions read, and is refused (logged) after that, or at once when only
   the copy's own submission reads them all. A buffer free and unused for 30 s is released (the
   current one is kept), so the ring shrinks back after a burst. Copies happen only inside a
   submission (t_token). */
struct RingToken {
    ID3D12Fence* fence = nullptr;   // the queue's ring fence; null outside a submission
    uint64_t value = 0;
    bool used = false;
};
thread_local RingToken t_token;
thread_local std::unique_lock<std::mutex> t_queue_hold;   // the queue's submit lock, while t_token is set

struct QueueRing {
    std::mutex submit;   // one submission at a time per queue, so its fence values are signaled in order
    ID3D12Fence* fence = nullptr;
    uint64_t next = 0;
    bool failed = false;
};
std::mutex g_queue_ring_lock;
std::unordered_map<const void*, std::unique_ptr<QueueRing>> g_queue_rings;

struct UploadBuffer {
    ID3D12Resource* buffer = nullptr;
    uint8_t* mapped = nullptr;
    std::vector<std::pair<ID3D12Fence*, uint64_t>> until;   // per queue fence: the last value that copied into it
    uint64_t last_used = 0;                                 // GetTickCount64 when it last became current
};
constexpr uint64_t kUploadBuffer = 4ull << 20;
constexpr size_t kUploadBuffers = 32;   // 128 MiB
constexpr uint64_t kUploadIdleMs = 30000;
std::mutex g_upload_ring_lock;
std::vector<std::unique_ptr<UploadBuffer>> g_upload_buffers;
UploadBuffer* g_upload_current = nullptr;
uint64_t g_upload_cursor = 0;
uint64_t g_upload_last_trim = 0;

void log_ring_refusal(const char* why, uint64_t size) {
    static std::atomic<uint64_t> refused{0};
    uint64_t total = 0;
    if (sampled(refused, &total)) {
        log(BX_LOG_WARN, "console_upload_ring", "a copy of %llu bytes is not made: %s; total=%llu", static_cast<unsigned long long>(size),
            why, static_cast<unsigned long long>(total));
    }
}

bool upload_free_locked(const UploadBuffer& b) {
    for (const auto& [fence, value] : b.until) {
        if (fence->GetCompletedValue() < value) return false;
    }
    return true;
}

bool upload_own_locked(const UploadBuffer& b) {   // read by the submission being prepared on this thread
    for (const auto& [fence, value] : b.until) {
        if (fence == t_token.fence && value == t_token.value) return true;
    }
    return false;
}

UploadBuffer* upload_make_locked(ID3D12Device* device) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = kUploadBuffer;
    d.Height = d.DepthOrArraySize = d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    auto b = std::make_unique<UploadBuffer>();
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               __uuidof(ID3D12Resource), reinterpret_cast<void**>(&b->buffer))) ||
        FAILED(b->buffer->Map(0, nullptr, reinterpret_cast<void**>(&b->mapped)))) {
        if (b->buffer) b->buffer->Release();
        return nullptr;
    }
    g_upload_buffers.push_back(std::move(b));
    const size_t n = g_upload_buffers.size();
    if (n > 1 && (n & (n - 1)) == 0) {
        log(BX_LOG_INFO, "console_upload_ring", "the upload ring grew to %zu buffers (%llu MiB): the work in flight needs that much", n,
            static_cast<unsigned long long>(n * (kUploadBuffer >> 20)));
    }
    return g_upload_buffers.back().get();
}

// Releases buffers that are free and unused for kUploadIdleMs, keeping the current one. Checked at
// most every 10 s.
void upload_trim_locked() {
    const uint64_t now = GetTickCount64();
    if (now - g_upload_last_trim < 10000) return;
    g_upload_last_trim = now;
    size_t released = 0;
    for (size_t i = 0; i < g_upload_buffers.size();) {
        UploadBuffer* b = g_upload_buffers[i].get();
        if (b != g_upload_current && now - b->last_used >= kUploadIdleMs && upload_free_locked(*b)) {
            b->buffer->Release();
            g_upload_buffers.erase(g_upload_buffers.begin() + static_cast<std::ptrdiff_t>(i));
            ++released;
        } else {
            ++i;
        }
    }
    if (released) {
        log(BX_LOG_INFO, "console_upload_ring", "the upload ring released %zu idle buffer(s); %zu left", released, g_upload_buffers.size());
    }
}

/* `size` bytes at `src`, copied to the upload ring at a 256-byte-aligned offset: the ring buffer,
   the offset and the bytes taken (`size` rounded up to 256, zero-filled). False (logged) when the
   ring has no room the GPU is done with. */
bool ring_put(ID3D12Device* device, const void* src, uint64_t size, ID3D12Resource** out_ring, uint64_t* out_offset,
              uint64_t* out_bytes) {
    if (!size || size > 65536) return false;
    if (!t_token.fence) {
        log_ring_refusal("there is no submission fence for it", size);
        return false;
    }
    const uint64_t aligned = (size + 255) & ~255ull;
    const uint64_t deadline = GetTickCount64() + 2000;
    std::unique_lock<std::mutex> guard(g_upload_ring_lock);
    while (!g_upload_current || g_upload_cursor + aligned > kUploadBuffer) {
        upload_trim_locked();
        UploadBuffer* next = nullptr;
        for (auto& b : g_upload_buffers) {
            if (b.get() != g_upload_current && upload_free_locked(*b)) {
                next = b.get();
                break;
            }
        }
        if (!next && g_upload_buffers.size() < kUploadBuffers) next = upload_make_locked(device);
        if (next) {
            next->until.clear();
            next->last_used = GetTickCount64();
            g_upload_current = next;
            g_upload_cursor = 0;
            break;
        }
        // Full: wait for a buffer only earlier submissions read, 2 s at most in all.
        std::vector<std::pair<ID3D12Fence*, uint64_t>> until;
        for (auto& b : g_upload_buffers) {
            if (b.get() != g_upload_current && !upload_own_locked(*b)) {
                until = b->until;
                break;
            }
        }
        const uint64_t now = GetTickCount64();
        if (until.empty()) {
            log_ring_refusal("this submission's own copies fill the 128 MiB upload ring", size);
            return false;
        }
        if (now >= deadline) {
            log_ring_refusal("the upload ring is full, and no earlier submission still reading it finished in 2 s", size);
            return false;
        }
        static HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        guard.unlock();   // other submissions go on while this one waits
        for (const auto& [fence, value] : until) {
            const uint64_t t = GetTickCount64();
            if (fence->GetCompletedValue() >= value) continue;
            if (t >= deadline || !event || FAILED(fence->SetEventOnCompletion(value, event)) ||
                WaitForSingleObject(event, static_cast<DWORD>(deadline - t)) != WAIT_OBJECT_0) {
                break;
            }
        }
        guard.lock();   // and looks again: another submission may have taken it meanwhile
    }
    UploadBuffer* b = g_upload_current;
    uint8_t* at = b->mapped + g_upload_cursor;
    std::memset(at, 0, aligned);
    std::memcpy(at, src, size);
    bool updated = false;
    for (auto& entry : b->until) {
        if (entry.first == t_token.fence) {
            if (entry.second < t_token.value) entry.second = t_token.value;
            updated = true;
        }
    }
    if (!updated) b->until.emplace_back(t_token.fence, t_token.value);
    t_token.used = true;
    *out_ring = b->buffer;
    *out_offset = g_upload_cursor;
    *out_bytes = aligned;
    g_upload_cursor += aligned;
    return true;
}

/* Starts a submission's use of the upload ring on `queue` (bx_console_submitted ends it). */
void begin_ring_submission(ID3D12CommandQueue* queue) {
    QueueRing* qr = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_queue_ring_lock);
        auto& slot = g_queue_rings[queue];
        if (!slot) slot = std::make_unique<QueueRing>();
        qr = slot.get();
    }
    t_queue_hold = std::unique_lock<std::mutex>(qr->submit);
    if (!qr->fence && !qr->failed) {
        ID3D12Device* device = nullptr;
        if (FAILED(queue->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&qr->fence)))) {
            qr->fence = nullptr;
            qr->failed = true;
            log(BX_LOG_WARN, "console_upload_ring", "no ring fence for a queue; translated work on it gets no copies of title memory");
        }
        if (device) device->Release();
    }
    t_token = RingToken{qr->fence, qr->fence ? ++qr->next : 0, false};
}

/* The title's data at `title_va`, copied to the upload ring (ring_put). */
bool ring_copy(ID3D12Device* device, uint64_t title_va, uint64_t size, ID3D12Resource** out_ring, uint64_t* out_offset,
               uint64_t* out_bytes) {
    if (!size || size > 65536 || !readable(title_va, size)) return false;
    if (!ring_put(device, reinterpret_cast<const void*>(title_va), size, out_ring, out_offset, out_bytes)) return false;
    bx_title_copy_count(BxTitleCopy::ConstantCopy, size);
    return true;
}

/* The constant data at `title_va`, copied to the upload ring (ring_copy). */
bool constant_copy(ID3D12Device* device, uint64_t title_va, uint64_t size, D3D12_CONSTANT_BUFFER_VIEW_DESC* out) {
    ID3D12Resource* ring = nullptr;
    uint64_t offset = 0, bytes = 0;
    if (!ring_copy(device, title_va, size, &ring, &offset, &bytes)) return false;
    out->BufferLocation = ring->GetGPUVirtualAddress() + offset;
    out->SizeInBytes = static_cast<UINT>(bytes);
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
        log(BX_LOG_INFO, "console_upload_ring",
            "constant buffers at 256-byte-aligned addresses in unified title memory are read in place, not copied "
            "(BX_UNIFIED_CONSTANTS=0 copies them)");
    }
    return true;
}

/* An array slice holds the table's first `span` entries past the title's host descriptors.
   Metadata is followed by typed slots for each entry, including a trailing null entry. */
struct Slice {
    const ID3D12DescriptorHeap* heap;   // host heap, not referenced: checked again at submission
    uint64_t table;                     // the title's table
    UINT index;                         // the slice's first descriptor in the host heap
    UINT at;                            // its position in the ring (index - the title's descriptors)
    UINT span;
    uint32_t texture_dims;
    bool buffers;
};

constexpr UINT kSliceAlign = 8;   // slices start at multiples of this past the title's descriptors

UINT slice_size(UINT span) {
    const UINT n = 2 + kBxSliceStride * (span + 1);
    return (n + kSliceAlign - 1) / kSliceAlign * kSliceAlign;
}

struct Draw {
    std::shared_ptr<BxConsolePipeline> pipeline;
    uint64_t tables[kTables];
    std::vector<Slice> slices;
};

/* Per heap with a ring: the slices placed in it, by (table, span) and by position, and where the next
   one goes. Draws of the same table share its slice; it is filled at each submission with what the
   table holds then. A slice that a recorded list holds (from the draw that took it until the list is
   reset or released) is never given to another table: placement skips it, and when every place is
   held the new slice is not bound (logged). A slice of a list that was reset while the GPU still runs
   it may be given to another table: that list then reads the other table's views, but a slot only
   ever holds its own kind of view (slices start at multiples of kSliceAlign) or a null one. */
struct Placed {
    uint64_t table;
    UINT span;
    UINT size;
    UINT holders;   // draws of recorded lists that use the slice
};
struct RingState {
    UINT cursor = 0;                                     // ring-relative
    std::map<std::pair<uint64_t, UINT>, UINT> slices;   // (table, span) -> ring-relative position
    std::map<UINT, Placed> placed;                       // ring-relative position -> slice
};
std::mutex g_ring_lock;
std::unordered_map<const void*, RingState> g_rings;
std::atomic<uint64_t> g_ring_wraps{0};
std::atomic<uint64_t> g_ring_full{0};

/* The slice of `span` entries of the title table at `table` in its heap's ring, held for one draw
   (release_slice), or false. */
bool take_slice(uint64_t table, UINT span, BxDescriptorRing* ring, UINT* index) {
    if (!bx_xbox_descriptor_ring(table, ring)) return false;
    const UINT size = slice_size(span);
    if (size > ring->size) return false;
    std::lock_guard<std::mutex> guard(g_ring_lock);
    RingState& state = g_rings[ring->heap];
    auto it = state.slices.find({table, span});
    if (it != state.slices.end()) {
        ++state.placed[it->second].holders;
        *index = ring->title_count + it->second;
        return true;
    }
    // From the cursor, the first run of `size` places that no held slice overlaps, wrapping once.
    UINT at = state.cursor;
    bool wrapped = false;
    for (;;) {
        if (at + size > ring->size) {
            if (wrapped) {
                uint64_t total = 0;
                if (sampled(g_ring_full, &total)) {
                    log(BX_LOG_WARN, "console_array_slice",
                        "the array-slice ring of a descriptor heap (%u descriptors) has no room that recorded lists do not hold "
                        "for a slice of %u entries; total=%llu",
                        ring->size, span, static_cast<unsigned long long>(total));
                }
                return false;
            }
            wrapped = true;
            at = 0;
            uint64_t total = 0;
            if (sampled(g_ring_wraps, &total)) {
                log(BX_LOG_INFO, "console_array_ring", "the array-slice ring of a descriptor heap (%u descriptors) wrapped; total=%llu",
                    ring->size, static_cast<unsigned long long>(total));
            }
        }
        // The slices that overlap [at, at + size): the one before `at`, if it reaches past it, and
        // those that start inside.
        auto first = state.placed.upper_bound(at);
        if (first != state.placed.begin() && std::prev(first)->first + std::prev(first)->second.size > at) --first;
        UINT held_end = 0;
        for (auto p = first; p != state.placed.end() && p->first < at + size; ++p) {
            if (p->second.holders) held_end = p->first + p->second.size;
        }
        if (held_end) {
            at = held_end;
            continue;
        }
        while (first != state.placed.end() && first->first < at + size) {
            state.slices.erase({first->second.table, first->second.span});
            first = state.placed.erase(first);
        }
        break;
    }
    state.placed[at] = Placed{table, span, size, 1};
    state.slices.emplace(std::make_pair(table, span), at);
    state.cursor = at + size;
    *index = ring->title_count + at;
    return true;
}

/* A draw no longer uses its slices (its list was reset or released, or it repeated the draw before it). */
void release_slices(const std::vector<Slice>& slices) {
    if (slices.empty()) return;
    std::lock_guard<std::mutex> guard(g_ring_lock);
    for (const Slice& slice : slices) {
        auto state = g_rings.find(slice.heap);
        if (state == g_rings.end()) continue;   // the heap was released
        auto placed = state->second.placed.find(slice.at);
        if (placed != state->second.placed.end() && placed->second.holders) --placed->second.holders;
    }
}

std::mutex g_list_lock;
std::unordered_map<const void*, std::vector<Draw>> g_draws;                       // per list, since its reset
std::unordered_map<const void*, std::array<uint64_t, kTables>> g_tables;          // graphics title table handles bound
std::unordered_map<const void*, std::array<uint64_t, kTables>> g_compute_tables;  // compute title table handles bound

bool is_buffer_view_for_cb(const View& view);

struct BindingSnapshot {
    std::array<uint32_t, 4> words{};
    ViewKind kind = ViewKind::Cbv;
    bool marked = false;
    bool cb_compatible = false;
};

BindingSnapshot binding_snapshot(uint64_t entry) {
    BindingSnapshot snapshot;
    std::memcpy(snapshot.words.data(), reinterpret_cast<const void*>(entry), sizeof(snapshot.words));
    const auto& words = snapshot.words;
    if (words[0] == kMarkerMagic && words[2] == ~words[1]) {
        std::lock_guard<std::mutex> guard(g_view_lock);
        snapshot.marked = words[1] != 0 && words[1] < g_views.size();
        if (snapshot.marked) {
            const View& v = g_views[words[1]];
            snapshot.kind = v.kind;
            snapshot.cb_compatible = is_buffer_view_for_cb(v);
        }
    }
    return snapshot;
}

const char* binding_kind(const BindingSnapshot& snapshot) {
    if (!snapshot.marked) return "untracked";
    switch (snapshot.kind) {
        case ViewKind::Cbv: return "CBV";
        case ViewKind::Srv: return "SRV";
        case ViewKind::Uav: return "UAV";
    }
    return "unknown";
}

struct RejectedBinding {
    uint64_t sequence;
    uint64_t entry;
    BindingSnapshot recorded;
};

// Only sampled rejections are retained, and only until the next submit or reset of this list.
std::unordered_map<const void*, std::vector<RejectedBinding>> g_rejected_bindings;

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

enum FormatMiss : uint32_t;
uint32_t buffer_format_code(const D3D12_SHADER_RESOURCE_VIEW_DESC& v, FormatMiss* miss);
uint32_t buffer_format_code(const D3D12_UNORDERED_ACCESS_VIEW_DESC& v, FormatMiss* miss);

/* True when a descriptor entry holds a buffer view that a translated shader's `USE CB` binding can
   read: an explicit CBV, a buffer SRV (including an explicit null buffer SRV), or a buffer UAV. */
bool is_buffer_view_for_cb(const View& view) {
    if (view.kind == ViewKind::Cbv) return true;
    if (view.kind == ViewKind::Srv && view.has_srv_desc && view.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) return true;
    if (view.kind == ViewKind::Uav && view.has_uav_desc && view.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) return true;
    return false;
}

/* Builds a host CBV covering a buffer SRV or buffer UAV (or a null CBV when the view has no live
   resource). */
D3D12_CONSTANT_BUFFER_VIEW_DESC cbv_for_buffer_view(const View& view, bool released) {
    if (released || !view.resource) return D3D12_CONSTANT_BUFFER_VIEW_DESC{0, 0};
    const D3D12_GPU_VIRTUAL_ADDRESS base = view.resource->GetGPUVirtualAddress();
    if (!base) return D3D12_CONSTANT_BUFFER_VIEW_DESC{0, 0};
    UINT64 first = 0;
    UINT num = 0;
    UINT stride = 0;
    bool raw = false;
    if (view.kind == ViewKind::Srv) {
        first = view.srv.Buffer.FirstElement;
        num = view.srv.Buffer.NumElements;
        stride = view.srv.Buffer.StructureByteStride;
        raw = (view.srv.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
    } else {
        first = view.uav.Buffer.FirstElement;
        num = view.uav.Buffer.NumElements;
        stride = view.uav.Buffer.StructureByteStride;
        raw = (view.uav.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
    }
    FormatMiss ignored{};
    const uint32_t code =
        view.kind == ViewKind::Srv ? buffer_format_code(view.srv, &ignored) : buffer_format_code(view.uav, &ignored);
    UINT elem = raw ? 4 : stride ? stride : ((code >> 8) & 255u);
    if (!elem) elem = 4;
    const uint64_t offset = first * static_cast<uint64_t>(elem);
    const uint64_t raw_bytes = static_cast<uint64_t>(num) * static_cast<uint64_t>(elem);
    const uint64_t addr = base + offset;
    const uint64_t aligned_addr = addr & ~255ull;
    const uint64_t pad = addr - aligned_addr;
    uint64_t size = (raw_bytes + pad + 255ull) & ~255ull;
    if (size < 256ull) size = 256ull;
    if (size > 65536ull) size = 65536ull;
    return D3D12_CONSTANT_BUFFER_VIEW_DESC{aligned_addr, static_cast<UINT>(size)};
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
    } else if (ok && use.kind == BxConsoleUseKind::Cb && is_buffer_view_for_cb(view)) {
        const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = cbv_for_buffer_view(view, released);
        device->CreateConstantBufferView(cbv.BufferLocation ? &cbv : nullptr, host);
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
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc = view.has_uav_desc ? &view.uav : nullptr;
        ID3D12Resource* counter = released ? nullptr : view.counter;
        // Translated shaders declare table UAV buffers as RWByteAddressBuffer, so a typed buffer
        // UAV is bound as a raw R32_TYPELESS view covering the same byte range.
        if (use.kind == BxConsoleUseKind::UavBuf && !released && desc &&
            desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER &&
            !(desc->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) && !desc->Buffer.StructureByteStride && !counter) {
            FormatMiss ignored{};
            const uint32_t code = buffer_format_code(*desc, &ignored);
            const uint64_t elem_bytes = (code >> 8) & 255u;
            const uint64_t start_bytes = desc->Buffer.FirstElement * elem_bytes;
            if (elem_bytes && (start_bytes & 3u) == 0) {
                raw = *desc;
                raw.Format = DXGI_FORMAT_R32_TYPELESS;
                raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                raw.Buffer.FirstElement = start_bytes / 4;
                raw.Buffer.NumElements = static_cast<UINT>((desc->Buffer.NumElements * elem_bytes + 3) / 4);
                raw.Buffer.CounterOffsetInBytes = 0;
                desc = &raw;
            }
        }
        device->CreateUnorderedAccessView(released ? nullptr : view.resource, counter, desc, host);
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
                            ID3D12Resource* owner, const D3D12_SHADER_RESOURCE_VIEW_DESC* typed, uint64_t bytes) {
    if (!bx_console_shaders_enabled() || !title_handle) return;
    View view;
    view.bytes = bytes;
    view.cbv = host_desc;
    view.title_va = title_va;
    view.has_typed = typed != nullptr;
    if (typed) view.typed = *typed;
    char key[136];
    std::snprintf(key, sizeof(key), "c%llx:%llx:%u:%d:%u:%u:%u:%llx", static_cast<unsigned long long>(title_va),
                  static_cast<unsigned long long>(host_desc.BufferLocation), host_desc.SizeInBytes, typed ? 1 : 0,
                  typed ? static_cast<unsigned>(typed->Format) : 0u, typed ? typed->Shader4ComponentMapping : 0u,
                  typed ? static_cast<unsigned>(typed->Buffer.Flags) | (typed->Buffer.StructureByteStride << 8) : 0u,
                  static_cast<unsigned long long>(bytes));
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
            if (v.owner == resource) v.owner = nullptr;
            // A new view made later with the same description gets a new id.
            auto key = g_view_ids.find(g_view_keys[id]);
            if (key != g_view_ids.end() && key->second == id) g_view_ids.erase(key);
        }
        g_views_of.erase(it);
    }
    for (ID3D12Resource* r : references) r->Release();
}

void bx_console_mark_srv(uint64_t title_handle, ID3D12Resource* host, const D3D12_SHADER_RESOURCE_VIEW_DESC* host_desc) {
    // An explicit null view has a description but no resource. Its marker must survive title-side copies.
    if (!bx_console_shaders_enabled() || !title_handle || (!host && !host_desc)) return;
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
                        const std::unordered_map<const void*, std::array<uint64_t, kTables>>& table_map, bool compute) {
    Draw draw{pipeline, {}, {}};
    {
        std::lock_guard<std::mutex> guard(g_list_lock);
        auto bound = table_map.find(list);
        if (bound != table_map.end()) std::memcpy(draw.tables, bound->second.data(), sizeof(draw.tables));
    }
    // Tables read at computed entries: each gets a slice in its heap's ring, bound now and filled at
    // submission. A table that is not bound, or whose heap has no ring, leaves the slice's parameter
    // unbound (logged): the pipeline's arrays then read whatever the parameter last held.
    const BxConsoleArray* arrays = nullptr;
    size_t array_count = 0;
    if (bx_console_pipeline_arrays(pipeline.get(), &arrays, &array_count)) {
        for (size_t a = 0; a < array_count; ++a) {
            const uint64_t table = arrays[a].param < kTables ? draw.tables[arrays[a].param] : 0;
            BxDescriptorRing ring{};
            UINT index = 0;
            if (!table || !take_slice(table, arrays[a].span, &ring, &index)) {
                static std::atomic<uint64_t> unbound{0};
                uint64_t total = 0;
                if (sampled(unbound, &total)) {
                    log(BX_LOG_WARN, "console_array_slice",
                        "a translated %s reads root parameter %u's table at computed entries, and %s; its array slice is not bound; total=%llu",
                        compute ? "dispatch" : "draw", arrays[a].param,
                        table ? "the table's heap has no array ring" : "no table is bound there", static_cast<unsigned long long>(total));
                }
                continue;
            }
            const D3D12_GPU_DESCRIPTOR_HANDLE gpu{ring.host_gpu + static_cast<UINT64>(index) * ring.increment};
            if (compute) list->SetComputeRootDescriptorTable(arrays[a].host_param, gpu);
            else list->SetGraphicsRootDescriptorTable(arrays[a].host_param, gpu);
            draw.slices.push_back({ring.heap, table, index, index - ring.title_count, arrays[a].span, arrays[a].texture_dims, arrays[a].buffers});
        }
    }
    std::lock_guard<std::mutex> guard(g_list_lock);
    std::vector<Draw>& draws = g_draws[list];
    // Consecutive draws/dispatches with the same pipeline and tables resolve the same entries.
    if (!draws.empty() && draws.back().pipeline == pipeline && std::memcmp(draws.back().tables, draw.tables, sizeof(draw.tables)) == 0 &&
        draws.back().slices.size() == draw.slices.size() &&
        std::equal(draw.slices.begin(), draw.slices.end(), draws.back().slices.begin(),
                   [](const Slice& x, const Slice& y) { return x.heap == y.heap && x.index == y.index; })) {
        release_slices(draw.slices);   // the draw before holds them
        return;
    }
    draws.push_back(std::move(draw));
}

void bx_console_record_draw(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline) {
    record_work(list, pipeline, g_tables, false);
}

void bx_console_record_dispatch(ID3D12GraphicsCommandList* list, const std::shared_ptr<BxConsolePipeline>& pipeline) {
    record_work(list, pipeline, g_compute_tables, true);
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
        const BindingSnapshot snapshot = binding_snapshot(entry);
        const ViewKind kind = snapshot.kind;
        const BxConsoleUseKind want = uses[u].kind;
        const bool fits = snapshot.marked && (want == BxConsoleUseKind::Cb    ? snapshot.cb_compatible
                                              : want == BxConsoleUseKind::Tex ? kind != ViewKind::Cbv
                                                                              : kind == ViewKind::Uav);
        if (fits) continue;
        static std::atomic<uint64_t> unbound{0};
        uint64_t total = 0;
        if (sampled(unbound, &total)) {
            {
                std::lock_guard<std::mutex> guard(g_list_lock);
                auto& rejected = g_rejected_bindings[list];
                if (rejected.size() < 8) rejected.push_back({total, entry, snapshot});
            }
            log(BX_LOG_WARN, "console_dispatch_unbound",
                "compute pipeline %s is not dispatched: %s entry %u of root parameter %u holds %s (%08x %08x); total=%llu; actual=%s",
                key, want == BxConsoleUseKind::Cb ? "constant buffer" : want == BxConsoleUseKind::Tex ? "texture" : "UAV",
                uses[u].entry, uses[u].param, snapshot.marked ? "a view of another kind" : "no view this layer created",
                snapshot.words[0], snapshot.words[1], static_cast<unsigned long long>(total), binding_kind(snapshot));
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

uint32_t buffer_format_code(const D3D12_UNORDERED_ACCESS_VIEW_DESC& v, FormatMiss* miss) {
    if (v.ViewDimension != D3D12_UAV_DIMENSION_BUFFER) {
        *miss = NotBuffer;
        return 0;
    }
    if ((v.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) || v.Buffer.StructureByteStride) {
        *miss = RawOrStructured;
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
                    if (view.kind == ViewKind::Uav && view.has_uav_desc) {
                        format = view.uav.Format;
                        codes[k] = buffer_format_code(view.uav, &why);
                    } else {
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

namespace {

/* Bytes of title buffers one submission copies into array slices; beyond it a buffer is read from
   its host buffer when it has one, and as null otherwise (logged). Keeps the upload ring (16 MiB)
   from wrapping onto copies of the same submission. */
constexpr uint64_t kSliceCopyBudget = 8ull << 20;

struct ArrayTexture {
    uint32_t mask;
    UINT slot;
    D3D12_SRV_DIMENSION view;
};

constexpr ArrayTexture kArrayTextures[] = {
    {1u << 0, kBxSlice1d, D3D12_SRV_DIMENSION_TEXTURE1D},
    {1u << 1, kBxSlice2d, D3D12_SRV_DIMENSION_TEXTURE2D},
    {1u << 5, kBxSlice2dArray, D3D12_SRV_DIMENSION_TEXTURE2DARRAY},
};

D3D12_SRV_DIMENSION array_texture_dimension(const View& view) {
    if (view.kind != ViewKind::Srv || !view.resource) return D3D12_SRV_DIMENSION_UNKNOWN;
    if (view.has_srv_desc) return view.srv.ViewDimension;
    const auto desc = view.resource->GetDesc();
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && desc.DepthOrArraySize == 1) {
        return D3D12_SRV_DIMENSION_TEXTURE1D;
    }
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.SampleDesc.Count == 1) {
        return desc.DepthOrArraySize > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
    }
    return D3D12_SRV_DIMENSION_UNKNOWN;
}

void null_texture(ID3D12Device* device, D3D12_SRV_DIMENSION dim, D3D12_CPU_DESCRIPTOR_HANDLE host) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.ViewDimension = dim;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (dim == D3D12_SRV_DIMENSION_TEXTURE1D) {
        d.Texture1D.MipLevels = 1;
    } else if (dim == D3D12_SRV_DIMENSION_TEXTURE2DARRAY) {
        d.Texture2DArray.MipLevels = 1;
        d.Texture2DArray.ArraySize = 1;
    } else {
        d.Texture2D.MipLevels = 1;
    }
    device->CreateShaderResourceView(nullptr, &d, host);
}

/* A raw view of `bytes` bytes of `resource` from byte `offset` (a multiple of 4); a null raw view
   without a resource. */
void raw_buffer(ID3D12Device* device, ID3D12Resource* resource, uint64_t offset, uint64_t bytes, D3D12_CPU_DESCRIPTOR_HANDLE host) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    d.Buffer.FirstElement = resource ? offset / 4 : 0;
    d.Buffer.NumElements = resource ? static_cast<UINT>(bytes / 4) : 1;
    if (resource && !d.Buffer.NumElements) resource = nullptr;
    device->CreateShaderResourceView(resource, &d, host);
}

std::atomic<uint64_t> g_slice_misses{0};

void log_slice_miss(UINT entry, const char* what, uint64_t bytes) {
    uint64_t total = 0;
    if (sampled(g_slice_misses, &total)) {
        log(BX_LOG_WARN, "console_array_slice", "buffer entry %u of an indexed table (%llu bytes) %s; total=%llu", entry,
            static_cast<unsigned long long>(bytes), what, static_cast<unsigned long long>(total));
    }
}

/* Writes the buffer slot of one entry; its format code and stride go to `meta`. */
void fill_buffer(ID3D12Device* device, const View& view, ID3D12Resource* owner, UINT e, D3D12_CPU_DESCRIPTOR_HANDLE host,
                 uint32_t* meta, uint64_t* copied) {
    // Format code and stride: a typed view's format and element size; a structured view's stride; a
    // raw or untyped view has no stride (0: indexed loads then read element 0's address).
    const D3D12_SHADER_RESOURCE_VIEW_DESC* desc = view.kind == ViewKind::Cbv && view.has_typed ? &view.typed
                                                  : view.kind == ViewKind::Srv && view.has_srv_desc ? &view.srv
                                                                                                     : nullptr;
    if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        FormatMiss why = NoView;
        meta[0] = buffer_format_code(*desc, &why);
        meta[1] = meta[0] ? meta[0] >> 8 : desc->Buffer.StructureByteStride;
    }
    if (view.kind == ViewKind::Cbv) {
        const uint64_t bytes = view.bytes ? view.bytes : view.cbv.SizeInBytes;
        ID3D12Resource* ring = nullptr;
        uint64_t offset = 0, taken = 0;
        const char* why = bytes > 65536                        ? "it is larger than 64 KiB"
                          : *copied + bytes > kSliceCopyBudget ? "this submission's copy budget is spent"
                                                               : nullptr;
        if (!why) {
            if (ring_copy(device, view.title_va, bytes, &ring, &offset, &taken)) {
                *copied += taken;
                raw_buffer(device, ring, offset, (bytes + 3) & ~3ull, host);
                return;
            }
            why = "its title memory is not readable or the upload ring is full";
        }
        // Not copied: the host buffer the view was made in, which holds the title's data when its
        // memory is shared and its last upload otherwise (logged either way).
        const uint64_t base = owner ? owner->GetGPUVirtualAddress() : 0;
        const uint64_t at = view.cbv.BufferLocation;
        char what[160];
        if (owner && at >= base && (at - base) % 4 == 0 && at - base < owner->GetDesc().Width) {
            const uint64_t room = owner->GetDesc().Width - (at - base);
            raw_buffer(device, owner, at - base, bytes < room ? bytes : room, host);
            std::snprintf(what, sizeof(what), "is read from its host buffer, which may hold an older upload: %s", why);
            log_slice_miss(e, what, bytes);
            return;
        }
        std::snprintf(what, sizeof(what), "is read as null: %s, and it has no host buffer", why);
        log_slice_miss(e, what, bytes);
        raw_buffer(device, nullptr, 0, 0, host);
        return;
    }
    if (view.kind == ViewKind::Srv && view.resource && desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const uint64_t element = (desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4
                                 : desc->Buffer.StructureByteStride ? desc->Buffer.StructureByteStride
                                                                    : meta[1];
        const uint64_t offset = desc->Buffer.FirstElement * element;
        if (element && offset % 4 == 0) {
            raw_buffer(device, view.resource, offset, desc->Buffer.NumElements * element, host);
            return;
        }
    }
    raw_buffer(device, nullptr, 0, 0, host);
}

/* Writes one array slice from what its table holds now. */
void fill_slice(ID3D12Device* device, const Slice& slice, BxTextureUploads* uploads, uint64_t* copied) {
    BxDescriptorRing ring{};
    if (!bx_xbox_descriptor_ring(slice.table, &ring) || ring.heap != slice.heap) return;   // the heap is gone
    // A heap made again at the same address may have another ring: write only inside this one.
    if (slice.index < ring.title_count || slice.index - ring.title_count > ring.size ||
        slice_size(slice.span) > ring.title_count + ring.size - slice.index) {
        static std::atomic<uint64_t> outside{0};
        uint64_t total = 0;
        if (sampled(outside, &total)) {
            log(BX_LOG_WARN, "console_array_slice", "an array slice at descriptor %u (%u entries) lies outside its heap's ring (%u + %u); not filled; total=%llu",
                slice.index, slice.span, ring.title_count, ring.size, static_cast<unsigned long long>(total));
        }
        return;
    }
    const auto host = [&](UINT k) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{ring.host_cpu + static_cast<SIZE_T>(slice.index + k) * ring.increment};
    };
    std::vector<uint32_t> meta(1 + 2 * (static_cast<size_t>(slice.span) + 1), 0);
    meta[0] = slice.span;
    bool past = false;   // the table ends before the span
    for (UINT e = 0; e <= slice.span; ++e) {
        const uint64_t entry = slice.table + static_cast<uint64_t>(kDescriptorSize) * e;
        past = past || e == slice.span || !bx_xbox_title_descriptors(entry, 1);
        View view;
        ID3D12Resource* owner = nullptr;
        bool ok = false;
        if (!past) {
            uint32_t words[3] = {};
            std::memcpy(words, reinterpret_cast<const void*>(entry), sizeof(words));
            if (words[0] == kMarkerMagic && words[2] == ~words[1]) {
                std::lock_guard<std::mutex> guard(g_view_lock);
                ok = words[1] != 0 && words[1] < g_views.size();
                if (ok) {
                    view = g_views[words[1]];
                    owner = view.owner;
                    // Held for this fill: bx_console_forget_resource may drop the registry's reference.
                    if (view.resource) view.resource->AddRef();
                    if (owner) owner->AddRef();
                }
            }
        }
        const UINT first = kBxSliceStride * e;
        if (slice.texture_dims) {
            const auto dim = ok ? array_texture_dimension(view) : D3D12_SRV_DIMENSION_UNKNOWN;
            for (const auto& texture : kArrayTextures) {
                if (!(slice.texture_dims & texture.mask)) continue;
                const auto dst = host(first + texture.slot);
                ID3D12Resource* contents = dim == texture.view ? bx_xbox_texture_contents(view.resource, uploads) : nullptr;
                if (contents) {
                    device->CreateShaderResourceView(contents, view.has_srv_desc ? &view.srv : nullptr, dst);
                    ++g_resolved;
                } else {
                    null_texture(device, texture.view, dst);
                }
            }
        }
        if (slice.buffers) {
            const auto dst = host(first + kBxSliceBuffer);
            if (ok) fill_buffer(device, view, owner, e, dst, &meta[1 + 2 * static_cast<size_t>(e)], copied);
            else raw_buffer(device, nullptr, 0, 0, dst);
        }
        if (view.resource && ok) view.resource->Release();
        if (owner) owner->Release();
    }
    ID3D12Resource* buffer = nullptr;
    uint64_t offset = 0, taken = 0;
    if (ring_put(device, meta.data(), meta.size() * sizeof(uint32_t), &buffer, &offset, &taken)) {
        raw_buffer(device, buffer, offset, (meta.size() * sizeof(uint32_t) + 3) & ~3ull, host(kBxSliceMeta));
    } else {
        // A null metadata view reads n = 0, so every index reads entry 0: entry 0 is made null too,
        // and the slice reads only zeros (logged).
        raw_buffer(device, nullptr, 0, 0, host(kBxSliceMeta));
        for (const auto& texture : kArrayTextures) {
            if (slice.texture_dims & texture.mask) null_texture(device, texture.view, host(texture.slot));
        }
        if (slice.buffers) raw_buffer(device, nullptr, 0, 0, host(kBxSliceBuffer));
        uint64_t total = 0;
        if (sampled(g_slice_misses, &total)) {
            log(BX_LOG_WARN, "console_array_slice",
                "the metadata of an array slice (%u entries) did not fit in the upload ring; the slice reads 0; total=%llu", slice.span,
                static_cast<unsigned long long>(total));
        }
    }
}

} // namespace

void bx_console_forget_array_ring(const void* host_heap) {
    std::lock_guard<std::mutex> guard(g_ring_lock);
    g_rings.erase(host_heap);
}

void bx_console_descriptors_reset(ID3D12GraphicsCommandList* list) {
    std::vector<Draw> draws;
    {
        std::lock_guard<std::mutex> guard(g_list_lock);
        auto it = g_draws.find(list);
        if (it != g_draws.end()) draws = std::move(it->second);
    }
    for (const Draw& draw : draws) release_slices(draw.slices);
    std::lock_guard<std::mutex> guard(g_list_lock);
    g_draws.erase(list);
    g_tables.erase(list);
    g_compute_tables.erase(list);
    g_rejected_bindings.erase(list);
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

void bx_console_submit(ID3D12CommandQueue* queue, ID3D12CommandList* const* host_lists, UINT count) {
    if (!bx_console_shaders_enabled()) return;
    std::vector<Draw> draws;
    std::vector<RejectedBinding> rejected;
    {
        std::lock_guard<std::mutex> guard(g_list_lock);
        for (UINT i = 0; i < count; ++i) {
            auto it = g_draws.find(host_lists[i]);
            if (it != g_draws.end()) draws.insert(draws.end(), it->second.begin(), it->second.end());
            if (auto probes = g_rejected_bindings.extract(host_lists[i]); !probes.empty()) {
                rejected.insert(rejected.end(), probes.mapped().begin(), probes.mapped().end());
            }
        }
    }
    for (const auto& probe : rejected) {
        const auto sequence = static_cast<unsigned long long>(probe.sequence);
        if (!bx_xbox_title_descriptors(probe.entry, 1)) {
            log(BX_LOG_INFO, "console_dispatch_binding_at_submit",
                "rejection=%llu recorded=%s submitted=outside descriptor heap", sequence, binding_kind(probe.recorded));
            continue;
        }
        const BindingSnapshot current = binding_snapshot(probe.entry);
        const bool changed = probe.recorded.words != current.words || probe.recorded.marked != current.marked ||
                             probe.recorded.kind != current.kind;
        log(BX_LOG_INFO, "console_dispatch_binding_at_submit", "rejection=%llu recorded=%s submitted=%s changed=%s",
            sequence, binding_kind(probe.recorded), binding_kind(current), changed ? "yes" : "no");
    }
    if (draws.empty()) return;
    if (queue) begin_ring_submission(queue);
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
    // Draws using the same slice may request different view types. Merge their requirements
    // before filling it once, in the order the submission first uses each slice.
    std::map<std::pair<const void*, UINT>, size_t> slice_indices;
    std::vector<std::pair<ID3D12Device*, Slice>> submission_slices;
    uint64_t copied = 0;                 // bytes of buffers copied into slices for it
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
        for (const Slice& slice : draw.slices) {
            const auto [it, inserted] = slice_indices.try_emplace({slice.heap, slice.index}, submission_slices.size());
            if (inserted) {
                submission_slices.emplace_back(device, slice);
            } else {
                Slice& merged = submission_slices[it->second].second;
                merged.texture_dims |= slice.texture_dims;
                merged.buffers |= slice.buffers;
            }
        }
    }
    for (const auto& [device, slice] : submission_slices) {
        fill_slice(device, slice, uploads.list ? &uploads : nullptr, &copied);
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

void bx_console_submitted(ID3D12CommandQueue* queue) {
    if (!t_queue_hold.owns_lock()) return;
    if (t_token.used && queue) queue->Signal(t_token.fence, t_token.value);
    t_token = RingToken{};
    t_queue_hold.unlock();
    t_queue_hold = std::unique_lock<std::mutex>();
}
