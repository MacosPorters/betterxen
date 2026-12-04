#include "unified_memory.h"

#include "console_pipelines.h"
#include "title_memory.h"

#include "bx_log.h"
#include "bx_xmem_internal.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <vector>

// ID3D12Device13 (public DirectX headers; the toolchain's header stops at ID3D12Device10). Only
// the slot order matters for the two methods before the one this file calls. Not in the unnamed
// namespace below: a class no other file can see and that nothing here implements lets the
// compiler decide its pure virtual functions are never implemented, and it then turns the call
// through the host's table into a call of the "pure virtual called" handler.
struct BxHostDevice13 : ID3D12Device10 {
    virtual void STDMETHODCALLTYPE CreateSampler2(const void*, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;                      // ID3D12Device11
    virtual void* STDMETHODCALLTYPE GetResourceAllocationInfo3(void*, UINT, UINT, const void*, const UINT32*,
                                                               const DXGI_FORMAT* const*, void*) = 0;                   // ID3D12Device12
    virtual HRESULT STDMETHODCALLTYPE OpenExistingHeapFromAddress1(const void* address, SIZE_T size, REFIID riid,
                                                                   void** heap) = 0;                                    // ID3D12Device13
};

namespace {

constexpr uint64_t kPage = 64 * 1024;
constexpr uint64_t kHostPage = 16 * 1024;      // what the host wraps memory in
constexpr unsigned kEarlierPages = 64;         // how far before an address a cover for a view may start
constexpr uint64_t kSmall = 2ull << 20;        // covers below this are found by a bounded scan
constexpr uint64_t kReleaseAfter = 64;         // queue submissions a dropped buffer is kept for
constexpr uint64_t kMaxCover = 1ull << 30;     // a larger range is refused, not wrapped

const GUID kIidDevice13 = {0x14eecffc, 0x4df8, 0x40f7, {0xa1, 0x18, 0x5c, 0x81, 0x6f, 0x45, 0x69, 0x5e}};
using Device13 = BxHostDevice13;

std::mutex g_lock;
ID3D12Device* g_device = nullptr;     // the host device (referenced)
Device13* g_device13 = nullptr;       // the same object, when it has the interface
std::atomic<bool> g_enabled{false};

// Buffers kept for views of memory and for memory bound by address (bx_unified_cover). Covers below
// kSmall are in an ordered map (one that holds an address starts less than kSmall before it); the
// few larger ones in a list.
struct Cover {
    uint64_t base, len;
    ID3D12Resource* buffer;
    D3D12_GPU_VIRTUAL_ADDRESS gpu_va;
    uint64_t valid_from;   // addresses below it show pages the title has replaced since: never handed out again
    uint64_t lowest;       // the lowest address handed out
};
std::map<uint64_t, std::vector<Cover>> g_small;   // by base
std::vector<Cover> g_large;
struct Retired {
    ID3D12Resource* buffer;
    uint64_t submission;
};
std::vector<Retired> g_retired;
std::atomic<uint64_t> g_submissions{0};

// Covers that could not be made, so that the same view or binding does not ask the host again at
// every use. Forgotten when the memory under them changes, and after kRefusedFor submissions
// (memory can also appear in ways xmem does not see).
struct Refused {
    uint64_t base, len, submission;
};
std::vector<Refused> g_refused;
constexpr uint64_t kRefusedFor = 512;
constexpr size_t kRefusedMax = 4096;

// g_lock held.
bool refused_locked(uint64_t base, uint64_t len) {
    const uint64_t now = g_submissions.load();
    for (size_t i = 0; i < g_refused.size();) {
        if (g_refused[i].submission + kRefusedFor <= now) {
            g_refused[i] = g_refused.back();
            g_refused.pop_back();
            continue;
        }
        if (g_refused[i].base == base && g_refused[i].len == len) return true;
        ++i;
    }
    return false;
}

struct Counters {
    std::atomic<uint64_t> buffers{0}, buffer_bytes{0};        // bx_unified_buffer successes, title bytes
    std::atomic<uint64_t> covers{0}, cover_bytes{0};          // covers made; bytes of the live ones
    std::atomic<uint64_t> for_views{0}, for_bound{0};         // bx_unified_cover successes, by kind of use
    std::atomic<uint64_t> dropped{0}, kept_before{0}, released{0};
    std::atomic<uint64_t> absent{0}, refused_heap{0}, refused_buffer{0}, too_large{0}, no_start{0};
    std::atomic<uint64_t> not_asked{0};                       // uses of a range the host refused shortly before
    std::atomic<uint64_t> changed{0};                         // the title's mapping changed while the host wrapped it
} g_counts;

// Wraps in progress (wrap): the host calls run without xmem's remap guard, so the mapping
// listener marks each one a change overlaps, and its buffer is not kept. g_lock held.
struct Wrapping {
    uint64_t base, len;
    bool changed;
};
std::vector<Wrapping*> g_wrapping;

// BX_TEST_UNIFIED_WRAP_DELAY_MS: milliseconds the host calls of each wrap are made to take longer,
// for the conformance test of #879 (a host call that blocks must not hold up the title's remaps).
// Off unless set.
DWORD wrap_delay_ms() {
    static const DWORD ms = [] {
        char v[16] = {};
        const DWORD n = GetEnvironmentVariableA("BX_TEST_UNIFIED_WRAP_DELAY_MS", v, sizeof(v));
        return n > 0 && n < sizeof(v) ? static_cast<DWORD>(std::strtoul(v, nullptr, 10)) : 0ul;
    }();
    return ms;
}

void log(bx_log_level_t level, const char* detail) { bx_log_emit(level, "d3d12_xs", "unified_memory", detail); }

D3D12_RESOURCE_DESC buffer_desc(uint64_t size, D3D12_RESOURCE_FLAGS flags) {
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

uint64_t page_end(uint64_t address) { return (address + kPage - 1) & ~(kPage - 1); }

// The host buffer over [base, base + len) of memory, handed to `keep` while the title's mappings
// of the range cannot change: what `keep` records is told of every later change by the mapping
// listener, with none missed between the wrapping and the recording. No lock of this file is held
// by the caller. xmem's remap guard is held only to map the title's pages and register the wrap,
// and again to decide and run `keep`; never across the host's calls (#879): a host call that
// blocks would otherwise hold up every remap of the title's memory, and with it the title. A change
// of the range while the host wraps it is seen by the listener (g_wrapping), and the buffer is then
// released: the caller copies instead. `keep` returns false to have the buffer released (E_ABORT,
// no reason counted).
template <typename Keep>
HRESULT wrap(uint64_t base, uint64_t len, D3D12_RESOURCE_FLAGS flags, std::atomic<uint64_t>** why, Keep keep) {
    *why = nullptr;
    Wrapping wrapping{base, len, false};
    bx_xmem_remap_guard_enter();
    bx_xmem_map_range(base, len);   // slots xmem has recorded and not mapped yet
    const bool present = bx_title_memory_present(base, len);
    if (present) {
        std::lock_guard<std::mutex> guard(g_lock);
        g_wrapping.push_back(&wrapping);
    }
    bx_xmem_remap_guard_leave();
    if (!present) {
        *why = &g_counts.absent;
        return E_FAIL;
    }

    if (const DWORD delay = wrap_delay_ms()) Sleep(delay);
    ID3D12Resource* buffer = nullptr;
    ID3D12Heap* heap = nullptr;
    HRESULT hr = g_device13->OpenExistingHeapFromAddress1(reinterpret_cast<const void*>(static_cast<uintptr_t>(base)),
                                                          static_cast<SIZE_T>(len), __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
    if (FAILED(hr) || !heap) {
        *why = &g_counts.refused_heap;
        hr = FAILED(hr) ? hr : E_FAIL;
    } else {
        const D3D12_RESOURCE_DESC desc = buffer_desc(len, flags);
        hr = g_device->CreatePlacedResource(heap, 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                            reinterpret_cast<void**>(&buffer));
        heap->Release();   // the buffer keeps its heap
        if (FAILED(hr) || !buffer) {
            *why = &g_counts.refused_buffer;
            hr = FAILED(hr) ? hr : E_FAIL;
            buffer = nullptr;
        }
    }

    bool kept = false;
    bx_xmem_remap_guard_enter();
    bool changed = false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        changed = wrapping.changed;
        for (size_t i = 0; i < g_wrapping.size(); ++i) {
            if (g_wrapping[i] == &wrapping) {
                g_wrapping[i] = g_wrapping.back();
                g_wrapping.pop_back();
                break;
            }
        }
    }
    if (buffer && changed) {
        *why = &g_counts.changed;
        hr = E_ABORT;
    } else if (buffer) {
        kept = keep(buffer);
        if (!kept) hr = E_ABORT;
    }
    bx_xmem_remap_guard_leave();
    if (buffer && !kept) buffer->Release();   // a host call too: after the guard
    return hr;
}

void note_failure(std::atomic<uint64_t>* why, uint64_t base, uint64_t len, HRESULT hr) {
    if (!why) return;
    const uint64_t n = ++*why;
    if ((n & (n - 1)) != 0) return;   // the first, then at powers of two
    const char* reason = why == &g_counts.absent ? "not all of it is mapped memory"
                         : why == &g_counts.refused_heap ? "the host refused the memory"
                         : why == &g_counts.refused_buffer ? "the host refused a buffer on it"
                         : why == &g_counts.changed        ? "the title's mapping changed while it was wrapped"
                                                           : "larger than this layer wraps";
    char detail[200];
    std::snprintf(detail, sizeof(detail), "title memory 0x%llx..0x%llx is copied, not shared: %s (hr=0x%08lx); total=%llu",
                  static_cast<unsigned long long>(base), static_cast<unsigned long long>(base + len), reason,
                  static_cast<unsigned long>(hr), static_cast<unsigned long long>(n));
    log(BX_LOG_WARN, detail);
}

// Where a cover for a view of `element`-byte elements at `va` starts (bx_unified_view_fits), or 0.
uint64_t view_base(uint64_t va, UINT element) {
    const uint64_t page = va & ~(kPage - 1);
    if (!element || (va - page) % element == 0) return page;
    uint64_t base = va & ~(kHostPage - 1);
    for (unsigned k = 0; k < kEarlierPages && base >= kHostPage; ++k, base -= kHostPage) {
        if ((va - base) % element == 0) return base;
    }
    return 0;
}

// A kept cover that holds [va, va + size) from a start that fits `element`, or null. g_lock held.
Cover* find_locked(uint64_t va, uint64_t size, UINT element, bool earlier_start, ID3D12Resource* exclude = nullptr) {
    auto fits = [&](const Cover& c) {
        if (c.buffer == exclude || va < c.valid_from || va + size > c.base + c.len) return false;
        if (!element) return true;
        if (!earlier_start && (c.base & (kPage - 1))) return false;
        return (va - c.base) % element == 0;
    };
    const uint64_t from = va > kSmall ? va - kSmall : 0;
    for (auto it = g_small.lower_bound(from); it != g_small.end() && it->first <= va; ++it) {
        for (Cover& c : it->second) {
            if (fits(c)) return &c;
        }
    }
    for (Cover& c : g_large) {
        if (fits(c)) return &c;
    }
    return nullptr;
}

// What a change of the title's memory at [begin, end) means for a cover that overlaps it. A cover
// for a view may start some host pages before the first page any view or binding reads
// (view_base). Those pages may change under it: the cover stays for the memory its users read,
// and never hands the changed addresses out again. A change at or after the first page read drops
// it. Returns true when the cover is dropped. g_lock held.
bool changed_locked(Cover& c, uint64_t begin, uint64_t end) {
    if (c.base >= end || c.base + c.len <= begin) return false;
    if (end <= (c.lowest & ~(kPage - 1))) {
        if (end > c.valid_from) c.valid_from = end;
        ++g_counts.kept_before;
        return false;
    }
    return true;
}

// The mapping listener: on the thread that changes the mapping, under xmem's remap lock.
// Registered whether or not memory is shared: placed_x.cpp also releases its copies of memory the
// title frees (bx_xbox_placed_mapping_changed).
void mapping_changed(uint64_t begin, uint64_t end) {
    if (!g_enabled.load()) {
        bx_xbox_placed_mapping_changed(begin, end);
        return;
    }
    size_t gone = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const uint64_t now = g_submissions.load();
        auto drop = [&](const Cover& c) {
            g_retired.push_back({c.buffer, now});
            g_counts.cover_bytes -= c.len;
            ++gone;
        };
        const uint64_t from = begin > kSmall ? begin - kSmall : 0;
        for (auto it = g_small.lower_bound(from); it != g_small.end() && it->first < end;) {
            std::vector<Cover>& at = it->second;
            for (size_t i = 0; i < at.size();) {
                if (changed_locked(at[i], begin, end)) {
                    drop(at[i]);
                    at[i] = at.back();
                    at.pop_back();
                } else {
                    ++i;
                }
            }
            it = at.empty() ? g_small.erase(it) : std::next(it);
        }
        for (size_t i = 0; i < g_large.size();) {
            if (changed_locked(g_large[i], begin, end)) {
                drop(g_large[i]);
                g_large[i] = g_large.back();
                g_large.pop_back();
            } else {
                ++i;
            }
        }
        for (Wrapping* w : g_wrapping) {
            if (w->base < end && w->base + w->len > begin) w->changed = true;
        }
        for (size_t i = 0; i < g_refused.size();) {
            if (g_refused[i].base < end && g_refused[i].base + g_refused[i].len > begin) {
                g_refused[i] = g_refused.back();
                g_refused.pop_back();
            } else {
                ++i;
            }
        }
    }
    g_counts.dropped += gone;
    bx_xbox_placed_mapping_changed(begin, end);
}

} // namespace

void bx_unified_init(ID3D12Device* host) {
    static std::atomic<bool> done{false};
    if (!host || done.exchange(true)) return;
    char v[4] = {};
    // On unless BX_UNIFIED_MEMORY=0.
    const bool wanted = !(GetEnvironmentVariableA("BX_UNIFIED_MEMORY", v, sizeof(v)) == 1 && v[0] == '0');
    Device13* device13 = nullptr;
    const HRESULT qi = host->QueryInterface(kIidDevice13, reinterpret_cast<void**>(&device13));
    // Tried on this layer's own memory: a buffer on the heap the host makes of it must map to it.
    HRESULT heap_hr = E_NOINTERFACE, buffer_hr = E_FAIL;
    bool same_memory = false;
    if (SUCCEEDED(qi) && device13) {
        void* memory = VirtualAlloc(nullptr, kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        ID3D12Heap* heap = nullptr;
        if (memory) heap_hr = device13->OpenExistingHeapFromAddress1(memory, kPage, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap));
        if (SUCCEEDED(heap_hr) && heap) {
            ID3D12Resource* buffer = nullptr;
            const D3D12_RESOURCE_DESC desc = buffer_desc(kPage, D3D12_RESOURCE_FLAG_NONE);
            buffer_hr = host->CreatePlacedResource(heap, 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                   reinterpret_cast<void**>(&buffer));
            if (SUCCEEDED(buffer_hr) && buffer) {
                void* mapped = nullptr;
                same_memory = SUCCEEDED(buffer->Map(0, nullptr, &mapped)) && mapped == memory;
                buffer->Release();
            }
            heap->Release();
        }
        // The buffer is gone before its memory.
        if (memory) VirtualFree(memory, 0, MEM_RELEASE);
    }
    char detail[256];
    std::snprintf(detail, sizeof(detail),
                  "the host %s wrap title memory in a buffer (ID3D12Device13 hr=0x%08lx, heap from memory hr=0x%08lx, buffer on it "
                  "hr=0x%08lx, same memory %s); unified memory is %s: buffers in title memory are %s",
                  same_memory ? "can" : "cannot", static_cast<unsigned long>(qi), static_cast<unsigned long>(heap_hr),
                  static_cast<unsigned long>(buffer_hr), same_memory ? "yes" : "no", wanted ? "on" : "off (BX_UNIFIED_MEMORY=0)",
                  same_memory && wanted ? "shared" : "copied");
    log(BX_LOG_INFO, detail);
    if (!same_memory || !wanted) {
        if (device13) device13->Release();
        bx_xmem_set_mapping_listener(mapping_changed);   // for the copies placed_x.cpp makes instead
        return;
    }
    host->AddRef();
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_device = host;
        g_device13 = device13;
    }
    bx_xmem_set_mapping_listener(mapping_changed);
    g_enabled.store(true);
}

bool bx_unified_enabled() { return g_enabled.load(); }

bool bx_unified_view_fits(uint64_t va, UINT element) { return element && view_base(va, element) != 0; }

bool bx_unified_buffer(uint64_t va, uint64_t size, D3D12_RESOURCE_FLAGS flags, bx_unified_keep_t keep, void* context) {
    if (!g_enabled.load() || !va || !size || !keep) return false;
    const uint64_t base = va & ~(kPage - 1);
    const uint64_t len = page_end(va + size) - base;
    std::atomic<uint64_t>* why = nullptr;
    HRESULT hr = E_INVALIDARG;
    bool kept = false;
    if (len > kMaxCover) {
        why = &g_counts.too_large;
    } else {
        hr = wrap(base, len, flags, &why, [&](ID3D12Resource* buffer) {
            kept = keep(context, buffer, va - base);
            return kept;
        });
    }
    if (!kept) {
        note_failure(why, base, len, hr);
        return false;
    }
    ++g_counts.buffers;
    g_counts.buffer_bytes += size;
    return true;
}

bool bx_unified_cover(uint64_t va, uint64_t size, UINT element, bool earlier_start, ID3D12Resource** host, uint64_t* offset,
                      ID3D12Resource* exclude) {
    *host = nullptr;
    *offset = 0;
    if (!g_enabled.load() || !va) return false;
    if (!size) size = 1;
    std::atomic<uint64_t>& uses = element ? g_counts.for_views : g_counts.for_bound;
    auto take = [&](Cover& c) {   // g_lock held
        if (va < c.lowest) c.lowest = va;
        *host = c.buffer;
        *offset = va - c.base;
    };
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (Cover* c = find_locked(va, size, element, earlier_start, exclude)) {
            take(*c);
            ++uses;
            return true;
        }
    }
    const uint64_t base = view_base(va, element);
    if (!base || (!earlier_start && (base & (kPage - 1)))) {
        ++g_counts.no_start;
        return false;
    }
    const uint64_t len = page_end(va + size) - base;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (refused_locked(base, len)) {
            ++g_counts.not_asked;
            return false;
        }
    }
    std::atomic<uint64_t>* why = nullptr;
    HRESULT hr = E_INVALIDARG;
    bool made = false;
    if (len > kMaxCover) {
        why = &g_counts.too_large;
    } else {
        // A cover serves views that write as well as views that read, and bound memory.
        hr = wrap(base, len, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, &why, [&](ID3D12Resource* buffer) {
            std::lock_guard<std::mutex> guard(g_lock);
            if (Cover* c = find_locked(va, size, element, earlier_start, exclude)) {   // another thread made one meanwhile
                take(*c);
                return false;
            }
            Cover c{base, len, buffer, buffer->GetGPUVirtualAddress(), base, va};
            std::vector<Cover>& at = len < kSmall ? g_small[base] : g_large;
            at.push_back(c);
            take(at.back());
            made = true;
            return true;
        });
    }
    if (!*host) {
        note_failure(why, base, len, hr);
        if (why == &g_counts.changed) return false;   // the memory is new: it may be asked for again
        std::lock_guard<std::mutex> guard(g_lock);
        if (g_refused.size() >= kRefusedMax) g_refused.clear();
        g_refused.push_back({base, len, g_submissions.load()});
        return false;
    }
    ++uses;
    if (!made) return true;
    g_counts.cover_bytes += len;
    const uint64_t n = ++g_counts.covers;
    if ((n & (n - 1)) == 0) {   // the first, then at powers of two
        char what[64] = "memory bound by address";
        if (element) std::snprintf(what, sizeof(what), "a view of %u-byte elements", element);
        char detail[224];
        std::snprintf(detail, sizeof(detail), "title memory 0x%llx..0x%llx is wrapped for %s at 0x%llx, which lies %llu bytes into it; total=%llu",
                      static_cast<unsigned long long>(base), static_cast<unsigned long long>(base + len), what,
                      static_cast<unsigned long long>(va), static_cast<unsigned long long>(va - base), static_cast<unsigned long long>(n));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "unified_cover", detail);
    }
    return true;
}

bool bx_unified_gpu_va(uint64_t va, uint64_t size, D3D12_GPU_VIRTUAL_ADDRESS* host) {
    ID3D12Resource* buffer = nullptr;
    uint64_t offset = 0;
    if (!bx_unified_cover(va, size, 0, true, &buffer, &offset)) return false;
    *host = buffer->GetGPUVirtualAddress() + offset;
    return true;
}

bool bx_unified_find_gpu_va(uint64_t va, D3D12_GPU_VIRTUAL_ADDRESS* host) {
    if (!g_enabled.load() || !va) return false;
    std::lock_guard<std::mutex> guard(g_lock);
    Cover* c = find_locked(va, 1, 0, true);
    if (!c) return false;
    if (va < c->lowest) c->lowest = va;   // a use like any other: the page of `va` must stay as it is
    *host = c->gpu_va + (va - c->base);
    return true;
}

void bx_unified_note_submission() {
    if (!g_enabled.load()) return;
    const uint64_t now = ++g_submissions;
    std::vector<ID3D12Resource*> release;
    size_t waiting = 0, live = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_retired.size();) {
            if (g_retired[i].submission + kReleaseAfter <= now) {
                release.push_back(g_retired[i].buffer);
                g_retired[i] = g_retired.back();
                g_retired.pop_back();
            } else {
                ++i;
            }
        }
        waiting = g_retired.size();
        live = g_large.size();
        for (const auto& entry : g_small) live += entry.second.size();
    }
    for (ID3D12Resource* buffer : release) {
        bx_console_forget_resource(buffer);   // markers of views made on it resolve to null views from now on
        buffer->Release();
    }
    g_counts.released += release.size();

    static std::atomic<uint64_t> next{0};
    const uint64_t tick = GetTickCount64();
    uint64_t due = next.load();
    if (tick < due || !next.compare_exchange_strong(due, tick + 10000)) return;
    auto n = [](const std::atomic<uint64_t>& v) { return static_cast<unsigned long long>(v.load()); };
    char detail[768];
    std::snprintf(detail, sizeof(detail),
                  "shared with the title: %llu placed buffers (%.1f MiB of title memory); covers for views and bound memory: %zu live "
                  "(%.1f MiB), %llu made, used by %llu views and %llu bindings; dropped after a remap or free %llu (kept, the change "
                  "lay before what is read: %llu), released %llu, waiting %zu; copied instead: memory absent %llu, heap refused "
                  "%llu, buffer refused %llu, too large %llu, no start fits the elements %llu, refused shortly before %llu, mapping "
                  "changed while wrapped %llu",
                  n(g_counts.buffers), g_counts.buffer_bytes.load() / 1048576.0, live, g_counts.cover_bytes.load() / 1048576.0,
                  n(g_counts.covers), n(g_counts.for_views), n(g_counts.for_bound), n(g_counts.dropped), n(g_counts.kept_before),
                  n(g_counts.released), waiting, n(g_counts.absent), n(g_counts.refused_heap), n(g_counts.refused_buffer),
                  n(g_counts.too_large), n(g_counts.no_start), n(g_counts.not_asked), n(g_counts.changed));
    log(BX_LOG_INFO, detail);
}
