/*
 * Resources placed at a title-chosen GPU virtual address (ADR 0009, "translation by copy").
 *
 * On the console a title maps its own physical pages at an address and places resources there
 * with ID3D12Device::CreatePlacedResourceX / CreatePlacedResourceX1; CPU and GPU see the same
 * memory. Where the host can wrap that memory, a buffer is the title's memory itself
 * (unified_memory.h, ADR 0011). Everything else, and every buffer on a host that cannot, gets a
 * shadow resource on the host:
 *
 *  - a buffer gets a committed buffer in a CPU-visible write-back heap, filled from the title's
 *    memory when it is created;
 *  - a texture gets a committed texture on a default heap. Its contents reach the host when a
 *    translated draw reads it (bx_xbox_texture_contents, below: a CPU-writable copy filled from
 *    title memory, untiled through the GDK's XG); other views of it read the empty texture
 *    (logged at creation when translation is off).
 *
 * The title's address and the shadow are recorded, and the resource reports the title's address
 * from GetGPUVirtualAddress. Keeping the shadow in step with later CPU writes, and translating
 * title addresses in GPU calls, are not done yet; both are logged when reached.
 */
#include "console_formats.h"
#include "console_pipelines.h"
#include "gdk_xg.h"
#include "xbox_facade.h"
#include "title_memory.h"
#include "unified_memory.h"

#include "bx_log.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>
#include <unordered_set>
#include <map>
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
    bool implicit = false;         // made for a view of placed memory (implicit_shadow); owned by this table
    bool bound = false;            // made for title memory bound by address (bx_xbox_bind_title_memory); owned by this table
    bool simultaneous = false;     // texture made with D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS
    uint64_t span = 0;             // implicit: the bytes of title memory the resource covers
    bool reserved = false;         // texture made as a reserved resource: memory mapped at first use
    // Unified title memory (unified_memory.h): the host buffer is the title's memory, spanning the
    // 64 KiB pages the buffer touches; the title's buffer starts `host_bias` bytes into it. Nothing
    // is ever copied for it. `stale`: the title has mapped other pages under it since.
    bool unified = false;
    bool stale = false;
    uint64_t host_bias = 0;
    uint64_t host_bytes = 0;       // diagnostic: what the host says the resource takes (0 for a reserved texture)
    unsigned char used = 0;        // diagnostic: how the title has used it (bx_xbox_note_resource_use)
    uint64_t made_ms = 0, first_use_ms = 0;   // diagnostic: GetTickCount64 at creation and at first use
};

/*
 * Texture memory on first use (#782). The host copy of every texture a title places costs as much
 * as the texture, but only the textures a draw reads ever get contents: on the target build's
 * Series S runs, 23,105 live host textures held 5.9 GB while translated draws read 16 of them
 * (24 MB). A read-only 2D texture of at least 64 KiB is therefore made as a reserved resource (no
 * memory: 2,000 unmapped 1024x1024 BC1 textures added 9 MB, mapped 1.3 GB). Its memory,
 * one heap holding every tile, is mapped when its contents are first uploaded for a draw (on the
 * submitting queue, ahead of the upload) or when a title's GPU copy or resolve writes it (on a
 * queue of this layer's own, waited for). The resource and every view of it stay the same. Unmapped
 * tiles read as zero, as a texture never filled did before. BX_LAZY_TEXTURES=0 makes every texture
 * committed, as before.
 *
 * GPU-written textures (render target, depth, unordered access) too: on the target build about
 * 1.5 GB of them are made and never used (host_memory_written_use). Such a texture of at least
 * 64 KiB is reserved, and its memory is mapped at the first use this layer sees while a list is
 * recorded: bound as a target, named in a barrier, in a translated draw's view, or copied
 * (bx_xbox_note_resource_use). The mapping is made on this layer's queue and waited for, so it is
 * in place before the title's list runs. A title transitions a texture before it clears or writes
 * it, so the barrier maps it first. BX_LAZY_WRITTEN_TEXTURES=0 keeps them committed.
 */
constexpr uint64_t kLazyTextureMinBytes = 64 * 1024;

/* The smallest texture made reserved: 64 KiB, one tile, unless BX_LAZY_TEXTURES_MIN (bytes) says
   otherwise (a conformance test uses 0 to put small textures on this path). */
uint64_t lazy_texture_min_bytes() {
    static const uint64_t min = [] {
        char v[24] = {};
        const DWORD n = GetEnvironmentVariableA("BX_LAZY_TEXTURES_MIN", v, sizeof(v));
        return n > 0 && n < sizeof(v) ? std::strtoull(v, nullptr, 10) : kLazyTextureMinBytes;
    }();
    return min;
}

bool lazy_written_textures_enabled() {
    static const bool on = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("BX_LAZY_WRITTEN_TEXTURES", v, sizeof(v)) > 0 && v[0] == '0');
    }();
    return on;
}

bool lazy_textures_enabled() {
    static const bool on = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("BX_LAZY_TEXTURES", v, sizeof(v)) > 0 && v[0] == '0');
    }();
    return on;
}

/* Whether a reserved texture of `format` is safe on the host: it reports tiled-resource support
 * (D3D12_FORMAT_SUPPORT2_TILED), and it is not one of the formats Mullion reports as tiled although
 * the driver cannot tile them. Measured on Mullion (Apple M5, macOS 27.2): a reserved texture of
 * B8G8R8X8_UNORM/_TYPELESS/_UNORM_SRGB or B4G4R4A4_UNORM sends GetResourceTiling (and, for a 2D
 * array, creation) into the driver's sparse tile-size query, which divides by zero and ends the
 * process (exit status 148); R32_FLOAT_X8X24_TYPELESS and R24_UNORM_X8_TYPELESS are reported as not
 * tiled but still accepted. Such textures stay committed. Cached per format. */
bool host_tiles(ID3D12Device* device, DXGI_FORMAT format) {
    static std::mutex lock;
    static std::unordered_map<UINT, bool> known;
    std::lock_guard<std::mutex> guard(lock);
    const auto it = known.find(static_cast<UINT>(format));
    if (it != known.end()) return it->second;
    bool tiled = false;
    switch (format) {
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        break;   // reported as tiled, but the driver cannot tile them (above)
    default: {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
        tiled = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
                (support.Support2 & D3D12_FORMAT_SUPPORT2_TILED) != 0;
    }
    }
    known.emplace(static_cast<UINT>(format), tiled);
    if (!tiled) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "format %u is not tiled on the host: its textures are committed, not reserved",
                      static_cast<unsigned>(format));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "texture_memory", detail);
    }
    return tiled;
}

struct TextureMemory {
    ID3D12Heap* heap = nullptr;   // null until mapped
    uint64_t bytes = 0;
};
std::mutex g_memory_lock;
std::unordered_map<const void*, TextureMemory> g_texture_memory;   // reserved host texture -> its memory
std::atomic<uint64_t> g_reserved_made{0}, g_mapped_count{0}, g_mapped_bytes{0};

void note_texture_memory(const char* what) {
    const uint64_t n = g_mapped_count.load();
    char detail[200];
    std::snprintf(detail, sizeof(detail), "%s; reserved=%llu mapped=%llu mapped_bytes=%llu", what,
                  static_cast<unsigned long long>(g_reserved_made.load()), static_cast<unsigned long long>(n),
                  static_cast<unsigned long long>(g_mapped_bytes.load()));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "texture_memory", detail);
}

/* The tile regions of a reserved texture: one per standard subresource, and one per array slice
   for its packed mips, in heap order. Returns the tiles they hold. */
UINT tile_regions(UINT slices, UINT mips, const D3D12_PACKED_MIP_INFO& packed, const std::vector<D3D12_SUBRESOURCE_TILING>& tiling,
                  std::vector<D3D12_TILED_RESOURCE_COORDINATE>& coords, std::vector<D3D12_TILE_REGION_SIZE>& sizes) {
    UINT used = 0;
    for (UINT slice = 0; slice < slices; ++slice) {
        for (UINT mip = 0; mip < mips; ++mip) {
            const UINT sub = slice * mips + mip;
            D3D12_TILE_REGION_SIZE size{};
            if (mip < packed.NumStandardMips) {
                size.NumTiles = tiling[sub].WidthInTiles * tiling[sub].HeightInTiles * tiling[sub].DepthInTiles;
            } else if (mip == packed.NumStandardMips && packed.NumPackedMips) {
                size.NumTiles = packed.NumTilesForPackedMips;
            } else {
                continue;
            }
            if (!size.NumTiles) continue;
            coords.push_back(D3D12_TILED_RESOURCE_COORDINATE{0, 0, 0, sub});
            sizes.push_back(size);
            used += size.NumTiles;
        }
    }
    return used;
}

/* Maps one heap behind every tile of reserved texture `host` on `queue`, once. g_memory_lock held. */
HRESULT map_texture_memory_locked(ID3D12CommandQueue* queue, ID3D12Resource* host, TextureMemory& memory) {
    if (memory.heap) return S_FALSE;
    ID3D12Device* device = nullptr;
    if (FAILED(host->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) return E_FAIL;
    const D3D12_RESOURCE_DESC desc = host->GetDesc();
    const UINT slices = desc.DepthOrArraySize ? desc.DepthOrArraySize : 1;
    const UINT mips = desc.MipLevels ? desc.MipLevels : 1;
    UINT total = 0, count = mips * slices;
    D3D12_PACKED_MIP_INFO packed{};
    D3D12_TILE_SHAPE shape{};
    std::vector<D3D12_SUBRESOURCE_TILING> tiling(count);
    device->GetResourceTiling(host, &total, &packed, &shape, &count, 0, tiling.data());
    D3D12_HEAP_DESC heap_desc{};
    heap_desc.SizeInBytes = static_cast<UINT64>(total) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
    heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    // A render target or depth texture needs a heap that allows them (heap tier 1 keeps the kinds apart).
    const bool rt_ds = (static_cast<UINT>(desc.Flags) &
                        (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    heap_desc.Flags = rt_ds ? D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    ID3D12Heap* heap = nullptr;
    HRESULT hr = total ? device->CreateHeap(&heap_desc, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&heap)) : E_FAIL;
    device->Release();
    if (FAILED(hr) || !heap) return FAILED(hr) ? hr : E_OUTOFMEMORY;
    // One region per standard subresource, and one per array slice for its packed mips; the heap's
    // tiles follow in that order.
    std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
    std::vector<D3D12_TILE_REGION_SIZE> sizes;
    const UINT used = tile_regions(slices, mips, packed, tiling, coords, sizes);
    if (used > total) {
        heap->Release();
        return E_UNEXPECTED;
    }
    const D3D12_TILE_RANGE_FLAGS flags = D3D12_TILE_RANGE_FLAG_NONE;
    const UINT start = 0, range = used;
    queue->UpdateTileMappings(host, static_cast<UINT>(coords.size()), coords.data(), sizes.data(), heap, 1, &flags, &start,
                              &range, D3D12_TILE_MAPPING_FLAG_NONE);
    memory.heap = heap;
    memory.bytes = heap_desc.SizeInBytes;
    const uint64_t before = g_mapped_count.fetch_add(1);
    g_mapped_bytes += memory.bytes;
    // Logged for the first 16 mappings, then whenever the count passes a power of two.
    if (before < 16 || (before & (before + 1)) == 0) note_texture_memory("texture memory mapped at first use");
    return S_OK;
}

/* The memory of a reserved texture being released (or of a texture this layer drops). */
void release_texture_memory(const void* host) {
    ID3D12Heap* heap = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_memory_lock);
        auto it = g_texture_memory.find(host);
        if (it == g_texture_memory.end()) return;
        heap = it->second.heap;
        if (heap) g_mapped_bytes -= it->second.bytes;
        g_texture_memory.erase(it);
    }
    if (heap) heap->Release();
}

// Copies between a buffer's title memory and its host resource, when the host is CPU-mappable.
bool copy_buffer(const Shadow& s, bool to_host, uint64_t begin, uint64_t end, BxTitleCopy path) {
    if (!s.buffer || end <= begin || end > s.size) return false;
    if (s.unified) return true;   // the host buffer is the title's memory: there is nothing to copy
    // The host buffer holds desc.Width bytes. The title memory of a committed resource is as large
    // as its allocation, which is rounded up (to 64 KiB for a buffer): a copy of that whole size
    // would run past the host buffer, into whatever the host keeps after it, or off its mapping
    // (a page fault on a host that maps exactly the buffer).
    if (end > s.desc.Width) end = s.desc.Width;
    if (end <= begin) return false;
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};
    if (FAILED(s.host->Map(0, to_host ? &none : nullptr, &mapped)) || !mapped) return false;
    auto* host = static_cast<uint8_t*>(mapped) + begin;
    auto* title = reinterpret_cast<uint8_t*>(s.title_va) + begin;
    if (to_host) std::memcpy(host, title, static_cast<size_t>(end - begin));
    else std::memcpy(title, host, static_cast<size_t>(end - begin));
    bx_title_copy_count(path, end - begin);
    const D3D12_RANGE written{static_cast<SIZE_T>(begin), static_cast<SIZE_T>(end)};
    s.host->Unmap(0, to_host ? &written : &none);
    return true;
}

std::mutex g_lock;
Shadow* g_shadows = nullptr;
size_t g_count = 0;
size_t g_capacity = 0;

/*
 * Indexes over g_shadows (all under g_lock). A title can keep 100,000+ shadows alive (the target
 * build makes views of new addresses every frame), and every view creation, root-buffer bind,
 * texture-contents check and Map looked one up by scanning the whole array: on the target build's
 * post-loading phase that held g_lock for most of each frame. Lookups by host pointer go through a
 * hash map; lookups by title address through an ordered map of the shadows smaller than 1 MiB (one
 * that holds or overlaps an address starts at most 1 MiB before it) plus a short list of the larger
 * ones; buffers with outstanding Map calls are kept in a set for the per-submission sync.
 */
constexpr uint64_t kSmallExtent = 1ull << 20;
std::unordered_map<const void*, size_t> g_by_host;
std::multimap<uint64_t, const void*> g_by_va_small;   // title_va -> host
std::multimap<uint64_t, const void*> g_by_va_large;   // title_va -> host, shadows of 1 MiB or more
uint64_t g_large_extent = 0;                           // the largest extent ever in g_by_va_large
std::unordered_set<const void*> g_mapped_hosts;        // shadows with outstanding Map calls

/*
 * What the CPU changed in a mapped buffer copy (#782). A buffer the title maps and that is not
 * the title's memory (unified memory off, or memory the host refused to wrap) is a copy: the
 * title writes title memory, the GPU reads and writes the host buffer. A hash of every 4 KiB page
 * of title memory is recorded when the buffer is first mapped and whenever a page is copied. A
 * page whose hash no longer matches is one the CPU wrote since: only such pages go to the host,
 * whatever the buffer's size, and only they win over the host's bytes when a Map reads back (so a
 * Map with a null read range no longer overwrites what the title wrote through its pointer).
 * Pages the CPU did not write are left alone, so GPU results in them are not overwritten either.
 * One hash per page: 8 bytes per 4 KiB of mapped buffer.
 *
 * Known limits (a copy cannot do better without a second copy of the memory; shared memory has none
 * of them): a page is compared with what was last copied, not with the host, so a CPU write that
 * puts back the bytes last copied after the GPU changed the host's page is not sent; and a page
 * written by both the CPU and the GPU between two syncs goes to the host whole, so the CPU's page
 * wins over the GPU's bytes in it (also at a Map read back).
 */
constexpr uint64_t kSyncPage = 4096;
std::unordered_map<const void*, std::vector<uint64_t>> g_page_hashes;   // host -> a hash per page; under g_lock

/* A 64-bit hash of [p, p + n): four xxHash-style lanes of 8-byte words, then the tail bytes. */
uint64_t page_hash(const uint8_t* p, size_t n) {
    constexpr uint64_t k1 = 0x9E3779B185EBCA87ull, k2 = 0xC2B2AE3D27D4EB4Full;
    auto round = [](uint64_t acc, uint64_t w) {
        acc += w * k2;
        acc = (acc << 31) | (acc >> 33);
        return acc * k1;
    };
    uint64_t a = k1 + k2, b = k2, c = 0, d = 0 - k1;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        std::memcpy(w, p + i, sizeof(w));
        a = round(a, w[0]);
        b = round(b, w[1]);
        c = round(c, w[2]);
        d = round(d, w[3]);
    }
    uint64_t h = ((a << 1) | (a >> 63)) + ((b << 7) | (b >> 57)) + ((c << 12) | (c >> 52)) + ((d << 18) | (d >> 46)) + n;
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    h ^= h >> 33;
    h *= k2;
    h ^= h >> 29;
    return h;
}

/* Counters of the mapped-buffer sync (logged as `title_memory_sync`). */
std::atomic<uint64_t> g_sync_events{0}, g_sync_scanned{0}, g_sync_copied{0}, g_sync_pages{0}, g_sync_kept{0}, g_sync_largest{0};
std::atomic<uint64_t> g_sync_us{0};

uint64_t extent_of(const Shadow& s) { return s.size > s.span ? s.size : s.span; }

void index_add_locked(size_t i) {
    const Shadow& s = g_shadows[i];
    g_by_host[s.host] = i;
    const uint64_t extent = extent_of(s);
    if (extent >= kSmallExtent) {
        g_by_va_large.emplace(s.title_va, s.host);
        if (extent > g_large_extent) g_large_extent = extent;
    } else {
        g_by_va_small.emplace(s.title_va, s.host);
    }
}

void index_drop_locked(const Shadow& s) {
    for (auto* index : {&g_by_va_small, &g_by_va_large}) {
        auto range = index->equal_range(s.title_va);
        for (auto it = range.first; it != range.second; ++it) {
            if (it->second == s.host) {
                index->erase(it);
                return;
            }
        }
    }
}

// Removes shadow i (swapped with the last) and keeps the indexes in step. g_lock must be held.
void remove_at_locked(size_t i) {
    const Shadow gone = g_shadows[i];
    index_drop_locked(gone);
    g_by_host.erase(gone.host);
    g_mapped_hosts.erase(gone.host);
    g_page_hashes.erase(gone.host);
    --g_count;
    if (i != g_count) {
        g_shadows[i] = g_shadows[g_count];
        g_by_host[g_shadows[i].host] = i;
    }
}

size_t find_host_locked(const void* host) {
    auto it = g_by_host.find(host);
    return it == g_by_host.end() ? SIZE_MAX : it->second;
}

// Calls f(index) for every shadow that may overlap [lo, hi) (f checks exactly); stops when f returns
// true. f must not change g_shadows or the indexes.
template <typename F>
void for_candidates_locked(uint64_t lo, uint64_t hi, F f) {
    const uint64_t from = lo > kSmallExtent ? lo - kSmallExtent : 0;
    for (auto it = g_by_va_small.lower_bound(from); it != g_by_va_small.end() && it->first < hi; ++it) {
        const size_t i = find_host_locked(it->second);
        if (i != SIZE_MAX && f(i)) return;
    }
    const uint64_t large_from = lo > g_large_extent ? lo - g_large_extent : 0;
    for (auto it = g_by_va_large.lower_bound(large_from); it != g_by_va_large.end() && it->first < hi; ++it) {
        const size_t i = find_host_locked(it->second);
        if (i != SIZE_MAX && f(i)) return;
    }
}

bool remember_locked(const Shadow& shadow) {
    if (g_count == g_capacity) {
        const size_t capacity = g_capacity ? g_capacity * 2 : 64;
        auto* grown = new (std::nothrow) Shadow[capacity];
        if (!grown) return false;
        if (g_count) std::memcpy(grown, g_shadows, g_count * sizeof(Shadow));
        delete[] g_shadows;
        g_shadows = grown;
        g_capacity = capacity;
    }
    g_shadows[g_count] = shadow;
    g_shadows[g_count++].made_ms = GetTickCount64();   // diagnostic (unified-memory survey)
    index_add_locked(g_count - 1);
    return true;
}

bool remember(const Shadow& shadow) {
    std::lock_guard<std::mutex> guard(g_lock);
    return remember_locked(shadow);
}

/* BX_PLACED_LOG_EVERY=1 logs every shadow made and every counted event instead of a sample (tests). */
bool log_every() {
    static const bool on = [] {
        char v[4] = {};
        return GetEnvironmentVariableA("BX_PLACED_LOG_EVERY", v, sizeof(v)) > 0 && v[0] == '1';
    }();
    return on;
}

/* Counts one occurrence; true at the 1st, 2nd, 4th, ... up to 65,536, then every 65,536th (or always,
   with BX_PLACED_LOG_EVERY=1). */
bool sampled(std::atomic<uint64_t>& counter, uint64_t* total) {
    const uint64_t n = *total = ++counter;
    return log_every() || (n <= 65536 ? (n & (n - 1)) == 0 : (n % 65536) == 0);
}

bool readable(const void* p, uint64_t size) {
    return bx_title_memory_present(reinterpret_cast<uintptr_t>(p), size);
}

/* A shadow of `desc` at `title_va`. `made` counts the shadows of the caller's kind: a creation is
   logged (placed_x_shadow) when sampled from it, a failure always. */
// `allow_unified`: a buffer may be the title's memory itself (unified_memory.h) instead of a copy.
HRESULT make_shadow(ID3D12Device* device, uint64_t title_va, const D3D12_RESOURCE_DESC& desc, const char* method,
                    std::atomic<uint64_t>& made, ID3D12Resource** out, bool allow_unified = true) {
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
    // Console tiling layouts and D3D12XBOX_RESOURCE_FLAG_* bits have no PC meaning; console 0x80 and
    // 0x100 are not PC 0x80 and 0x100 (console_formats.h).
    host_desc.Layout = buffer ? D3D12_TEXTURE_LAYOUT_ROW_MAJOR : D3D12_TEXTURE_LAYOUT_UNKNOWN;
    host_desc.Flags = bx_host_resource_flags(desc.Flags, method);
    // A buffer whose memory the host can wrap is that memory (unified_memory.h): no copy is made,
    // now or later. A refused one, and every buffer when that is off, gets a copy as before.
    if (buffer && allow_unified && bx_unified_enabled()) {
        Shadow record{nullptr, title_va, desc.Width, true, desc, 0};
        record.unified = true;
        // Recorded while the title's mappings of the range cannot change, so no change is missed
        // between the wrapping and the record (bx_xbox_placed_mapping_changed marks it stale).
        const bool shared = bx_unified_buffer(
            title_va, desc.Width, host_desc.Flags,
            [](void* context, ID3D12Resource* host, uint64_t bias) {
                auto* r = static_cast<Shadow*>(context);
                r->host = host;
                r->host_bias = bias;
                return remember(*r);
            },
            &record);
        if (shared) {
            static std::atomic<uint64_t> made{0};
            const uint64_t n = ++made;
            if ((n & (n - 1)) == 0) {
                char detail[200];
                std::snprintf(detail, sizeof(detail), "%s title_va=0x%llx width=%llu: the host buffer is the title's memory (bias %llu); total=%llu",
                              method, static_cast<unsigned long long>(title_va), static_cast<unsigned long long>(desc.Width),
                              static_cast<unsigned long long>(record.host_bias), static_cast<unsigned long long>(n));
                bx_log_emit(BX_LOG_INFO, "d3d12_xs", "placed_x_unified", detail);
            }
            *out = record.host;
            return S_OK;
        }
    }
    if (bx_is_console_only_format(desc.Format)) {
        bx_note_console_format(desc.Format, "CreatePlacedResourceX");
        host_desc.Format = bx_host_resource_format(desc.Format);
    } else if (bx_is_xbox_rt_format(host_desc.Format, host_desc.Flags)) {
        bx_note_console_format(host_desc.Format, method);
        host_desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
    }
    if (host_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        (host_desc.SampleDesc.Count != 1 || host_desc.SampleDesc.Quality != 0)) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS msaa{
            host_desc.Format, host_desc.SampleDesc.Count, D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE, 0};
        const bool ok =
            SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &msaa, sizeof(msaa))) &&
            msaa.NumQualityLevels > 0;
        if (!ok) {
            static std::atomic<uint64_t> clamped{0};
            uint64_t n = 0;
            if (sampled(clamped, &n)) {
                char detail[200];
                std::snprintf(detail, sizeof(detail),
                              "%s format=%d SampleDesc=(%u,%u) unsupported by host; clamping to (1,0); total=%llu",
                              method, static_cast<int>(host_desc.Format), host_desc.SampleDesc.Count,
                              host_desc.SampleDesc.Quality, static_cast<unsigned long long>(n));
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "placed_x_sample_desc", detail);
            }
            host_desc.SampleDesc.Count = 1;
            host_desc.SampleDesc.Quality = 0;
        } else if (host_desc.SampleDesc.Quality >= msaa.NumQualityLevels &&
                   host_desc.SampleDesc.Quality != DXGI_STANDARD_MULTISAMPLE_QUALITY_PATTERN &&
                   host_desc.SampleDesc.Quality != DXGI_CENTER_MULTISAMPLE_QUALITY_PATTERN) {
            static std::atomic<uint64_t> cleared{0};
            uint64_t n = 0;
            if (sampled(cleared, &n)) {
                char detail[200];
                std::snprintf(detail, sizeof(detail),
                              "%s format=%d SampleDesc=(%u,%u) quality >= %u; clearing quality to 0; total=%llu",
                              method, static_cast<int>(host_desc.Format), host_desc.SampleDesc.Count,
                              host_desc.SampleDesc.Quality, msaa.NumQualityLevels, static_cast<unsigned long long>(n));
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "placed_x_sample_desc", detail);
            }
            host_desc.SampleDesc.Quality = 0;
        }
    }
    // A texture the GPU never writes gets its contents from title memory, uploaded into it by the
    // shim (bx_xbox_texture_contents). Simultaneous access lets that copy promote the texture from
    // COMMON without barriers of the shim's own against the states the title's barriers name.
    constexpr UINT kGpuWrites = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const bool simultaneous = !buffer && host_desc.SampleDesc.Count <= 1 && !(static_cast<UINT>(host_desc.Flags) & kGpuWrites);
    if (simultaneous) host_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    ID3D12Resource* resource = nullptr;
    HRESULT hr = E_FAIL;
    bool made_simultaneous = false;
    bool reserved = false;
    // A 2D texture of at least 64 KiB: reserved, its memory mapped at first use. GPU-written ones
    // only when BX_LAZY_WRITTEN_TEXTURES allows it.
    const bool written = !buffer && (static_cast<UINT>(host_desc.Flags) & kGpuWrites) != 0;
    if ((simultaneous || (written && lazy_written_textures_enabled())) && lazy_textures_enabled() &&
        host_desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && host_desc.SampleDesc.Count <= 1 &&
        host_tiles(device, host_desc.Format)) {
        const UINT subs = (host_desc.MipLevels ? host_desc.MipLevels : 1) * (host_desc.DepthOrArraySize ? host_desc.DepthOrArraySize : 1);
        UINT64 packed_bytes = 0;
        device->GetCopyableFootprints(&host_desc, 0, subs, 0, nullptr, nullptr, nullptr, &packed_bytes);
        if (packed_bytes >= lazy_texture_min_bytes()) {
            D3D12_RESOURCE_DESC reserved_desc = host_desc;
            reserved_desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
            hr = device->CreateReservedResource(&reserved_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                reinterpret_cast<void**>(&resource));
            made_simultaneous = SUCCEEDED(hr);
            if (FAILED(hr)) {
                reserved_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(reserved_desc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
                hr = device->CreateReservedResource(&reserved_desc, D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource),
                                                    reinterpret_cast<void**>(&resource));
            }
            reserved = SUCCEEDED(hr) && resource;
            if (!reserved) {
                static std::atomic<bool> noted{false};
                if (!noted.exchange(true)) {
                    char detail[160];
                    std::snprintf(detail, sizeof(detail), "the host refused a reserved texture (hr=0x%08lx); textures are committed",
                                  static_cast<unsigned long>(hr));
                    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "texture_memory", detail);
                }
            } else if (g_reserved_made.fetch_add(1) == 0) {
                note_texture_memory("textures of 64 KiB or more are reserved; memory is mapped at first use");
            }
            if (reserved && written) {
                static std::atomic<bool> noted_written{false};
                if (!noted_written.exchange(true)) {
                    note_texture_memory("GPU-written textures of 64 KiB or more are reserved; memory is mapped at their first use");
                }
            }
        }
    }
    if (!reserved) {
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &host_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resource));
        made_simultaneous = simultaneous && SUCCEEDED(hr);
    }
    if (simultaneous && !reserved && FAILED(hr)) {   // the host refuses the flag: without it, uploads use barriers from COMMON
        static std::atomic<bool> noted{false};
        if (!noted.exchange(true)) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "placed_x_shadow", "the host refuses simultaneous access on a texture; made without it");
        }
        host_desc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(host_desc.Flags & ~D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &host_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             __uuidof(ID3D12Resource), reinterpret_cast<void**>(&resource));
    }
    uint64_t total = 0;
    if (FAILED(hr) || sampled(made, &total)) {
        char detail[256];
        std::snprintf(detail, sizeof(detail), "%s title_va=0x%llx dim=%d width=%llu height=%u format=%d hr=0x%08lx made=%llu",
                      method, static_cast<unsigned long long>(title_va), static_cast<int>(desc.Dimension),
                      static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<int>(desc.Format),
                      static_cast<unsigned long>(hr), static_cast<unsigned long long>(total));
        bx_log_emit(SUCCEEDED(hr) ? BX_LOG_INFO : BX_LOG_WARN, "d3d12_xs", "placed_x_shadow", detail);
    }
    if (FAILED(hr) || !resource) return FAILED(hr) ? hr : E_FAIL;

    const auto* title = reinterpret_cast<const void*>(title_va);
    if (buffer) {
        void* mapped = nullptr;
        if (SUCCEEDED(resource->Map(0, nullptr, &mapped)) && mapped) {
            if (readable(title, desc.Width)) {
                std::memcpy(mapped, title, static_cast<size_t>(desc.Width));
                bx_title_copy_count(BxTitleCopy::ShadowCreate, desc.Width);
            } else {
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "placed_x_shadow", "title memory not readable; shadow left zeroed");
            }
            resource->Unmap(0, nullptr);
        }
    } else if (!bx_console_shaders_enabled()) {
        // Contents are copied only for views of translated draws (bx_xbox_texture_contents).
        BX_STUB_LOG("d3d12_xs.dll", "CreatePlacedResourceX(texture contents)");
    }
    Shadow record{resource, title_va, desc.Width, buffer, desc, 0};
    record.simultaneous = made_simultaneous;
    record.reserved = reserved;
    if (buffer) {
        record.host_bytes = desc.Width;
    } else if (!reserved) {
        record.host_bytes = device->GetResourceAllocationInfo(0, 1, &host_desc).SizeInBytes;
    }
    if (reserved) {
        std::lock_guard<std::mutex> guard(g_memory_lock);
        g_texture_memory[resource] = TextureMemory{};
    }
    if (!remember(record)) {
        release_texture_memory(resource);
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
    static std::atomic<uint64_t> made{0};
    ID3D12Resource* resource = nullptr;
    const HRESULT hr = make_shadow(bx_xbox_host<ID3D12Device>(self), title_va, desc, method, made, &resource);
    if (FAILED(hr)) return hr;
    *ppv = resource;
    return bx_xbox_wrap_result(S_OK, riid, ppv);
}

bool same_shape(const D3D12_RESOURCE_DESC& a, const D3D12_RESOURCE_DESC& b) {
    return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height &&
           a.DepthOrArraySize == b.DepthOrArraySize && a.MipLevels == b.MipLevels && a.Format == b.Format;
}

// The bytes of title memory a placed resource of `desc` covers: XG's size for console layouts,
// 256-byte rows for the linear layout, packed elements otherwise. At least 1.
uint64_t title_span(const D3D12_RESOURCE_DESC& desc) {
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) return desc.Width ? desc.Width : 1;
    uint64_t size = 0, alignment = 0;
    if (static_cast<UINT>(desc.Layout) > 0x100 && bx_gdk_xg_layout_size(desc, &size, &alignment) && size) return size;
    bool block = false;
    const UINT element = bx_texture_element_bytes(desc.Format, &block);
    const uint64_t width = block ? (desc.Width + 3) / 4 : desc.Width;
    const uint64_t height = block ? (desc.Height + 3) / 4 : desc.Height;
    uint64_t row = width * (element ? element : 4);
    if (static_cast<UINT>(desc.Layout) == 0x100) row = (row + 255) / 256 * 256;
    size = row * (height ? height : 1) * (desc.DepthOrArraySize ? desc.DepthOrArraySize : 1);
    return size ? size : 1;
}

// Implicit shadows the title has replaced, released once enough submissions have passed.
void retire_implicit(const std::vector<Shadow>& gone);
// Takes the retired implicit shadow of `title_va` with the shape of `desc` back, if one is held.
// g_lock held (g_implicit_lock is taken inside it).
bool take_retired_locked(uint64_t title_va, const D3D12_RESOURCE_DESC& desc, Shadow* out);
// A revived texture is checked against title memory at its next translated draw.
void recheck_texture(const void* host);

/*
 * Counters of the work done for placed memory, logged together as one "placed_shadow_stats" event
 * when sampled() picks the count of events (every counted occurrence below is one event).
 *  created: implicit shadows made (a host resource and, for a buffer, a full copy of title memory);
 *    created_same_va: of those, made at the address of a shadow they replaced (another shape there);
 *  reused: views that found a live shadow of the same address and shape;
 *  revived: views that took a retired shadow of the same address and shape back instead of making one;
 *  retired / released: implicit shadows replaced, and released kReleaseAfter submissions later;
 *  uploads_made / uploads_reused: texture-contents copies written into a new upload buffer / into the
 *    texture's buffer of an earlier copy; xg_computers: XG texture computers created.
 */
std::atomic<uint64_t> g_stat_events{0}, g_stat_created{0}, g_stat_created_same_va{0}, g_stat_reused{0}, g_stat_revived{0},
    g_stat_uploads_made{0}, g_stat_uploads_reused{0};
std::atomic<uint64_t> g_implicit_retired_total{0};
std::atomic<uint64_t> g_implicit_released_total{0};

void note_shadow_stats() {
    uint64_t n = 0;
    if (!sampled(g_stat_events, &n)) return;
    char detail[384];
    std::snprintf(detail, sizeof(detail),
                  "events=%llu created=%llu created_same_va=%llu reused=%llu revived=%llu retired=%llu released=%llu "
                  "uploads_made=%llu uploads_reused=%llu xg_computers=%llu",
                  static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_stat_created.load()),
                  static_cast<unsigned long long>(g_stat_created_same_va.load()),
                  static_cast<unsigned long long>(g_stat_reused.load()), static_cast<unsigned long long>(g_stat_revived.load()),
                  static_cast<unsigned long long>(g_implicit_retired_total.load()),
                  static_cast<unsigned long long>(g_implicit_released_total.load()),
                  static_cast<unsigned long long>(g_stat_uploads_made.load()),
                  static_cast<unsigned long long>(g_stat_uploads_reused.load()),
                  static_cast<unsigned long long>(bx_gdk_xg_computers_created()));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "placed_shadow_stats", detail);
}

/*
 * A view of placed memory with no resource object, made on a copy: reuse the shadow made for the
 * same address and shape, or make one (#782). A title streams textures through recycled memory, so
 * a new view whose title range overlaps an older implicit shadow of another address or shape means
 * the title has placed something else there and no longer uses the old one: that shadow is retired
 * and released later (retire_implicit). Without this, every (address, shape) a title ever viewed kept
 * a host resource for the life of the process.
 *
 * That rule is a guess a copy needs, and for buffers it is wrong: views of other shapes over the
 * same buffer memory are all valid at once (the target build makes them all the time). Buffer views
 * therefore go to view_buffer below first, which needs no such rule where the memory can be shared.
 * A title also views the same memory with descriptions that alternate (the target build, with
 * console shaders, made about 91,000 implicit shadows in 120 s). A view whose address and shape match
 * a retired shadow not yet released takes that shadow back instead of making a new host resource: a
 * buffer's contents are copied from title memory again, as when it was made; a texture's are checked
 * against title memory at its next translated draw (bx_xbox_texture_contents), as for any texture.
 */
ID3D12Resource* implicit_shadow(ID3D12Device* device, uint64_t title_va, const D3D12_RESOURCE_DESC& desc) {
    const uint64_t span = title_span(desc);
    std::vector<Shadow> replaced;
    bool same_va = false;
    ID3D12Resource* revived = nullptr;
    bool revived_buffer = false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        ID3D12Resource* same = nullptr;
        std::vector<const void*> overlapping;
        for_candidates_locked(title_va, title_va + span, [&](size_t i) {
            const Shadow& s = g_shadows[i];
            // A copy is wanted: a placed buffer that is the title's memory starts some bytes into
            // its host buffer and is not one.
            if (s.title_va == title_va && same_shape(s.desc, desc) && !s.unified) {
                same = s.host;
                return true;
            }
            if (s.implicit && title_va < s.title_va + s.span && s.title_va < title_va + span) overlapping.push_back(s.host);
            return false;
        });
        if (same) {
            ++g_stat_reused;
            note_shadow_stats();
            return same;
        }
        for (const void* h : overlapping) {
            const size_t i = find_host_locked(h);
            if (i == SIZE_MAX) continue;
            same_va = same_va || g_shadows[i].title_va == title_va;
            replaced.push_back(g_shadows[i]);
            remove_at_locked(i);
        }
        Shadow back{};
        if (take_retired_locked(title_va, desc, &back)) {
            if (remember_locked(back)) {
                revived = back.host;
                revived_buffer = back.buffer;
                if (back.buffer && readable(reinterpret_cast<const void*>(title_va), back.size)) {
                    copy_buffer(back, true, 0, back.size, BxTitleCopy::ShadowCreate);
                }
            } else {
                replaced.push_back(back);   // no room to keep it: retired again, and a new one is made below
            }
        }
    }
    if (!replaced.empty()) retire_implicit(replaced);
    if (revived) {
        if (!revived_buffer) recheck_texture(revived);
        ++g_stat_revived;
        note_shadow_stats();
        return revived;
    }
    static std::atomic<uint64_t> made{0};
    ID3D12Resource* resource = nullptr;
    if (FAILED(make_shadow(device, title_va, desc, "implicit shadow for a placed view", made, &resource, false))) return nullptr;
    ++g_stat_created;
    if (same_va) ++g_stat_created_same_va;
    note_shadow_stats();
    std::lock_guard<std::mutex> guard(g_lock);
    const size_t i = find_host_locked(resource);
    if (i != SIZE_MAX) {
        index_drop_locked(g_shadows[i]);   // its extent changes with the span
        g_shadows[i].implicit = true;
        g_shadows[i].span = span;
        index_add_locked(i);
    }
    return resource;
}

/* Whether views of buffer memory may be made on the title's memory itself (unified_memory.h).
   BX_UNIFIED_VIEWS=0 keeps them on copies while placed buffers are shared. */
bool unified_views() {
    static const bool on = [] {
        char v[4] = {};
        return !(GetEnvironmentVariableA("BX_UNIFIED_VIEWS", v, sizeof(v)) == 1 && v[0] == '0');
    }();
    return on && bx_unified_enabled();
}

/* Diagnostic: which views may be made on a buffer that starts before their 64 KiB page
   (bx_unified_view_fits). BX_UNIFIED_SHIFT=0 none, srv only views a shader reads, uav only views a
   shader writes; anything else, all of them. */
bool earlier_start_allowed(bool writable) {
    static const int mode = [] {
        char v[8] = {};
        const DWORD n = GetEnvironmentVariableA("BX_UNIFIED_SHIFT", v, sizeof(v));
        if (n == 0 || n >= sizeof(v)) return 0;
        return !std::strcmp(v, "0") ? 1 : !std::strcmp(v, "srv") ? 2 : !std::strcmp(v, "uav") ? 3 : 0;
    }();
    return mode == 0 || (mode == 2 && !writable) || (mode == 3 && writable);
}

/*
 * The host buffer for a view of the buffer memory `desc` describes at `title_va`, and the view's
 * first element in it (`*first` is moved to it). `element` is the size of the view's elements
 * (0: unknown, or a block format); `writable`: a shader writes through the view.
 *
 * Where the memory can be shared the buffer is one unified_memory keeps over it, which starts a
 * whole number of elements before `title_va`: the view shows the title's memory itself, in both
 * directions, and stays valid whatever other views the title makes there. Otherwise (the host
 * cannot wrap the memory, or no start fits the element size) it is the implicit shadow, a copy
 * made now, as every view's buffer was before.
 */
ID3D12Resource* view_buffer(ID3D12Device* device, uint64_t title_va, const D3D12_RESOURCE_DESC& desc, UINT element, bool writable,
                            UINT64* first) {
    if (element && desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && unified_views()) {
        ID3D12Resource* host = nullptr;
        uint64_t offset = 0;
        if (bx_unified_cover(title_va, desc.Width, element, earlier_start_allowed(writable), &host, &offset)) {
            *first += offset / element;
            return host;
        }
        static std::atomic<uint64_t> copies{0};
        const uint64_t n = ++copies;
        if ((n & (n - 1)) == 0) {
            char detail[200];
            std::snprintf(detail, sizeof(detail),
                          "a view of %u-byte elements at 0x%llx (%llu bytes) is made on a copy: the memory cannot be wrapped from a "
                          "whole element before it; total=%llu",
                          element, static_cast<unsigned long long>(title_va), static_cast<unsigned long long>(desc.Width),
                          static_cast<unsigned long long>(n));
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "unified_view_copy", detail);
        }
    }
    return implicit_shadow(device, title_va, desc);
}

/* Bytes per element of the uncompressed formats bx_texture_element_bytes does not list (public DXGI
   format definitions), so a typed buffer view of one still leaves its marker: typed buffer loads
   unpack it or log its format (#822). 0 for any other. */
UINT buffer_format_bytes(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
        return 16;
    case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
        return 12;
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
        return 8;
    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT:
        return 4;
    case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
        return 2;
    case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT:
        return 1;
    default:
        return 0;
    }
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

/*
 * Texture contents (#745, #782). On the console a placed texture has one storage, the title's
 * memory. Here its one host storage is the shadow texture itself: when a view of it is resolved for
 * a translated draw (console_descriptors.cpp), its pixels are uploaded from title memory into the
 * shadow, so every view and copy command of the texture sees them. The texels are written into an
 * upload buffer (persistently mapped while it exists) and copied by the GPU, on a list the shim
 * executes on the submitting queue ahead of the title's lists (BxTextureUploads). A read-only shadow
 * has simultaneous access (make_shadow), so that copy promotes it from COMMON and it decays back
 * after the list, without barriers that would contradict the states the title's own barriers name.
 * A linear layout (D3D12XBOX_TEXTURE_LAYOUT_SWIZZLE_MODE_LINEAR, 0x100) is copied
 * row by row: rows in title memory are 256-byte aligned, the layout XG reports for linear
 * textures. Other console layouts are untiled through the GDK's XG library (ADR 0010).
 *
 * The upload is made the first time a translated draw reads the texture (until then, and after a
 * failure, the shadow is empty and the next draw tries again). An upload buffer is not written
 * again until the GPU is past its last copy (until then a check is put off). A check that finds the
 * title memory changed writes the copy into the same buffer; one that finds it unchanged releases
 * the buffer (#782), and a later change makes one again. Because a title may still be filling a texture (streaming) when it is first drawn, a
 * later draw checks whether the title memory changed: a hash over a sample of it (64 bytes every
 * 64 KiB, and the last 64). A texture found changed is checked again at its next draw, so one the
 * title rewrites every frame (a video's planes) is copied as often as it changes; a check that finds
 * no change waits kTextureCheckMs before the next, doubling up to kTextureCheckMaxMs while nothing
 * changes. Only a change copies the texture again (logged). Render targets, depth and UAV textures are written by the GPU and are
 * never copied over.
 *
 * Accepted risk: a change that falls entirely between the sampled 64-byte lines is not seen, and
 * the texture keeps its earlier contents until a sampled line changes too.
 *
 * Limit: contents are uploaded when a translated draw first reads the texture. A copy command or
 * view of a texture no translated draw has read yet still sees an empty shadow.
 */
enum class TextureKind { None, Linear, Tiled };
constexpr UINT kConsoleLayoutLinear = 0x100;
constexpr uint64_t kTextureCheckMs = 16;     // the first wait after a check found no change
constexpr uint64_t kTextureCheckMaxMs = 4000;

struct TextureUpload {
    ID3D12Resource* upload = nullptr;   // owned; upload heap, mapped at `mapped`; null while not needed
    uint8_t* mapped = nullptr;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
    std::vector<UINT> rows;
    uint64_t title_va = 0;
    bool filled = false;                // an upload has been recorded
    uint64_t checked_at = 0;            // GetTickCount64 of the last copy or check
    uint64_t interval = kTextureCheckMs;
    uint64_t sample = 0;                // the sample hash the copy was made from
    ID3D12Fence* fence = nullptr;       // the upload list's fence and the value after the last copy
    uint64_t fence_value = 0;
    uint64_t upload_bytes = 0;          // the upload buffer's size; the buffer exists only while needed
};
std::mutex g_texture_lock;
std::unordered_map<const void*, TextureUpload> g_texture_uploads;   // host texture -> its upload state

/* FNV-1a over 64 bytes every 64 KiB of [va, va + bytes), and the last 64 bytes. */
uint64_t sample_hash(uint64_t va, uint64_t bytes) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&](uint64_t at) {
        const uint64_t n = at + 64 <= bytes ? 64 : bytes - at;
        const auto* p = reinterpret_cast<const uint8_t*>(va + at);
        for (uint64_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
    };
    for (uint64_t at = 0; at < bytes; at += 64 * 1024) mix(at);
    if (bytes > 64) mix(bytes - 64);
    return h;
}

TextureKind texture_kind(const D3D12_RESOURCE_DESC& desc) {
    constexpr UINT kGpuWritten = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count > 1 ||
        (static_cast<UINT>(desc.Flags) & kGpuWritten) || bx_is_console_only_format(desc.Format)) {
        return TextureKind::None;
    }
    bool block = false;
    if (!bx_texture_element_bytes(desc.Format, &block)) return TextureKind::None;
    const UINT layout = static_cast<UINT>(desc.Layout);
    if (layout == kConsoleLayoutLinear && !block && desc.MipLevels <= 1 && desc.DepthOrArraySize <= 1) return TextureKind::Linear;
    if (layout >= kConsoleLayoutLinear && bx_gdk_xg_available()) return TextureKind::Tiled;
    return TextureKind::None;
}

void note_texture_skipped(const D3D12_RESOURCE_DESC& desc, const char* why) {
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) >= 16) return;
    char detail[200];
    std::snprintf(detail, sizeof(detail), "texture %llux%u layout=0x%x format=%d flags=0x%x: contents not copied (%s)",
                  static_cast<unsigned long long>(desc.Width), desc.Height, static_cast<UINT>(desc.Layout),
                  static_cast<int>(desc.Format), static_cast<UINT>(desc.Flags), why);
    bx_log_emit(BX_LOG_WARN, "d3d12_xs", "texture_contents", detail);
}

/* The upload buffer of `t` (t.upload_bytes, persistently mapped at t.mapped), made when a copy is
   about to be written. Released again once the GPU has copied from it (#782): a texture whose title
   memory never changes keeps only its copy. */
HRESULT make_upload(ID3D12Device* device, TextureUpload& t) {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = t.upload_bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = t.upload_bytes ? device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                                 nullptr, __uuidof(ID3D12Resource), reinterpret_cast<void**>(&t.upload))
                                : E_INVALIDARG;
    if (SUCCEEDED(hr) && t.upload) {
        ++g_stat_uploads_made;
        note_shadow_stats();
        hr = t.upload->Map(0, nullptr, reinterpret_cast<void**>(&t.mapped));
    }
    if (FAILED(hr) || !t.mapped) {
        if (t.upload) t.upload->Release();
        t.upload = nullptr;
        t.mapped = nullptr;
        return FAILED(hr) ? hr : E_FAIL;
    }
    return S_OK;
}

HRESULT make_upload(ID3D12Resource* owner, TextureUpload& t) {
    ID3D12Device* device = nullptr;
    if (!owner || FAILED(owner->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) return E_FAIL;
    const HRESULT hr = make_upload(device, t);
    device->Release();
    return hr;
}

/* The footprints of all of `host`'s subresources and an upload buffer for them. */
bool prepare_upload(ID3D12Resource* host, TextureUpload& t) {
    ID3D12Device* device = nullptr;
    if (FAILED(host->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) return false;
    const D3D12_RESOURCE_DESC desc = host->GetDesc();
    const UINT subresources = (desc.MipLevels ? desc.MipLevels : 1) * (desc.DepthOrArraySize ? desc.DepthOrArraySize : 1);
    t.footprints.resize(subresources);
    t.rows.resize(subresources);
    std::vector<UINT64> row_bytes(subresources);
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, subresources, 0, t.footprints.data(), t.rows.data(), row_bytes.data(), &total);
    t.upload_bytes = total;
    const HRESULT hr = total ? make_upload(device, t) : E_FAIL;
    device->Release();
    if (FAILED(hr) || !t.mapped) {
        bx_xbox_log_host_failure("XboxResource", "CreateCommittedResource(texture contents upload buffer)", FAILED(hr) ? hr : E_FAIL);
        t = TextureUpload{};
        return false;
    }
    return true;
}

/* Upload buffers the GPU may still be reading, released once their fence passes. */
struct Retired {
    ID3D12Resource* resource;
    ID3D12Fence* fence;
    uint64_t value;
};
std::vector<Retired> g_retired;   // under g_texture_lock

void retire_locked(TextureUpload& t) {
    if (t.upload) {
        if (t.fence && t.fence->GetCompletedValue() < t.fence_value) {
            g_retired.push_back({t.upload, t.fence, t.fence_value});
        } else {
            t.upload->Release();
        }
    }
    t.upload = nullptr;
    t.mapped = nullptr;
}

void sweep_retired_locked() {
    for (size_t i = 0; i < g_retired.size();) {
        if (g_retired[i].fence->GetCompletedValue() >= g_retired[i].value) {
            g_retired[i].resource->Release();
            g_retired[i] = g_retired.back();
            g_retired.pop_back();
        } else {
            ++i;
        }
    }
}

/*
 * Implicit shadows the title replaced (#782). The title reuses memory only once its own GPU work on
 * the old contents is done, so the host resource is no longer needed by the title; it is still
 * released only kReleaseAfter queue submissions later, as a margin for host work in flight. Its
 * texture-contents copy is retired through the copy's own fence (retire_locked), and translated-draw
 * markers of it stop referencing it (bx_console_forget_resource) and resolve to null views.
 */
constexpr uint64_t kReleaseAfter = 64;   // queue submissions
struct RetiredShadow {
    Shadow shadow;
    uint64_t submission;
};
std::mutex g_implicit_lock;   // taken after g_lock when both are held
std::multimap<uint64_t, RetiredShadow> g_implicit_retired;   // title_va -> retired shadow; under g_implicit_lock
std::atomic<uint64_t> g_submissions{0};

bool take_retired_locked(uint64_t title_va, const D3D12_RESOURCE_DESC& desc, Shadow* out) {
    std::lock_guard<std::mutex> guard(g_implicit_lock);
    auto range = g_implicit_retired.equal_range(title_va);
    for (auto it = range.first; it != range.second; ++it) {
        if (same_shape(it->second.shadow.desc, desc)) {
            *out = it->second.shadow;
            g_implicit_retired.erase(it);
            return true;
        }
    }
    return false;
}

void recheck_texture(const void* host) {
    std::lock_guard<std::mutex> guard(g_texture_lock);
    auto it = g_texture_uploads.find(host);
    if (it == g_texture_uploads.end()) return;
    it->second.checked_at = 0;
    it->second.interval = 0;
}

/* Forgets the texture-contents state of `host` (released, or no longer a shadow). */
void drop_texture_upload(const void* host) {
    std::lock_guard<std::mutex> guard(g_texture_lock);
    auto upload = g_texture_uploads.find(host);
    if (upload != g_texture_uploads.end()) {
        retire_locked(upload->second);
        g_texture_uploads.erase(upload);
    }
}

void retire_implicit(const std::vector<Shadow>& gone) {
    {
        // The upload buffer goes; what was copied (the sample of title memory) stays, so a shadow
        // taken back copies again only if its title memory changed.
        std::lock_guard<std::mutex> guard(g_texture_lock);
        for (const Shadow& s : gone) {
            auto upload = g_texture_uploads.find(s.host);
            if (upload != g_texture_uploads.end()) retire_locked(upload->second);
        }
    }
    const uint64_t now = g_submissions.load();
    {
        std::lock_guard<std::mutex> guard(g_implicit_lock);
        for (const Shadow& s : gone) g_implicit_retired.emplace(s.title_va, RetiredShadow{s, now});
    }
    g_implicit_retired_total += gone.size();
}

void sweep_implicit() {
    const uint64_t now = g_submissions.load();
    std::vector<ID3D12Resource*> release;
    size_t pending = 0;
    {
        std::lock_guard<std::mutex> guard(g_implicit_lock);
        for (auto it = g_implicit_retired.begin(); it != g_implicit_retired.end();) {
            if (it->second.submission + kReleaseAfter <= now) {
                release.push_back(it->second.shadow.host);
                it = g_implicit_retired.erase(it);
            } else {
                ++it;
            }
        }
        pending = g_implicit_retired.size();
    }
    if (release.empty()) return;
    for (ID3D12Resource* host : release) {
        bx_console_forget_resource(host);
        drop_texture_upload(host);
        host->Release();
        release_texture_memory(host);
    }
    const uint64_t before = g_implicit_released_total.fetch_add(release.size());
    const uint64_t after = before + release.size();
    note_shadow_stats();
    // Logged at the first release and whenever the total passes a power of two.
    auto bits = [](uint64_t v) {
        int n = 0;
        for (; v; v >>= 1) ++n;
        return n;
    };
    if (before == 0 || bits(after) > bits(before)) {
        size_t live = 0;
        {
            std::lock_guard<std::mutex> guard(g_lock);
            for (size_t i = 0; i < g_count; ++i) live += g_shadows[i].implicit || g_shadows[i].bound ? 1 : 0;
        }
        char detail[160];
        std::snprintf(detail, sizeof(detail), "live=%zu retired=%llu released=%llu pending=%zu", live,
                      static_cast<unsigned long long>(g_implicit_retired_total.load()), static_cast<unsigned long long>(after),
                      pending);
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "implicit_shadows", detail);
    }
}

/* This layer's own queue, for tile mappings made outside the title's lists, waited for. */
std::mutex g_own_queue_lock;   // taken before g_memory_lock when both are held
ID3D12CommandQueue* g_own_queue = nullptr;
ID3D12Fence* g_own_fence = nullptr;
UINT64 g_own_value = 0;

// Made on first use, on the device of `any`. g_own_queue_lock held.
bool own_queue_locked(ID3D12Resource* any) {
    if (!g_own_queue || !g_own_fence) {
        ID3D12Device* device = nullptr;
        if (SUCCEEDED(any->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) && device) {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (!g_own_queue &&
                FAILED(device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), reinterpret_cast<void**>(&g_own_queue)))) {
                g_own_queue = nullptr;
            }
            if (!g_own_fence &&
                FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&g_own_fence)))) {
                g_own_fence = nullptr;
            }
            device->Release();
        }
    }
    return g_own_queue && g_own_fence;
}

// Waits (up to 2 s) for what was queued on it so far. g_own_queue_lock held.
bool own_queue_wait_locked() {
    if (FAILED(g_own_queue->Signal(g_own_fence, ++g_own_value))) return false;
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool waited = done && SUCCEEDED(g_own_fence->SetEventOnCompletion(g_own_value, done)) &&
                        WaitForSingleObject(done, 2000) == WAIT_OBJECT_0;
    if (done) CloseHandle(done);
    if (!waited) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 4) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "texture_memory",
                        "this layer's queue did not finish a tile mapping within 2 s; continuing without waiting");
        }
    }
    return waited;
}

/*
 * Texture memory of title memory the title has freed (#782). A reserved texture (memory mapped at
 * first use, above) whose title memory the title frees or unmaps keeps the resource and every view
 * of it, but its tiles are unmapped (on this layer's queue, waited for) and its heap is released
 * kReleaseAfter submissions later. Its contents state is reset, so when the title maps memory
 * there again the next translated draw that reads it uploads its contents (and maps memory again),
 * and the next barrier, target binding or copy of a GPU-written one maps memory again
 * (bx_xbox_note_resource_use): a view made before the free, or after it, still works over the new
 * pages. Until then unmapped tiles read as zero; the title freed what they showed. A committed
 * texture (under 64 KiB, a format the host cannot tile, or BX_LAZY_TEXTURES=0) has no memory of
 * its own to drop without dropping the resource, which views made before the free still name, so
 * it is kept.
 */
struct RetiredHeap {
    ID3D12Heap* heap;
    uint64_t submission;
};
std::vector<RetiredHeap> g_heaps_retired;   // under g_memory_lock
std::atomic<uint64_t> g_unmapped_count{0}, g_unmapped_bytes{0};

void release_unmapped_heaps() {
    const uint64_t now = g_submissions.load();
    std::vector<ID3D12Heap*> release;
    {
        std::lock_guard<std::mutex> guard(g_memory_lock);
        for (size_t i = 0; i < g_heaps_retired.size();) {
            if (g_heaps_retired[i].submission + kReleaseAfter <= now) {
                release.push_back(g_heaps_retired[i].heap);
                g_heaps_retired[i] = g_heaps_retired.back();
                g_heaps_retired.pop_back();
            } else {
                ++i;
            }
        }
    }
    for (ID3D12Heap* heap : release) heap->Release();
}

// `hosts` hold a reference each, which is released here.
void unmap_freed_texture_memory(const std::vector<ID3D12Resource*>& hosts) {
    size_t unmapped = 0;
    uint64_t bytes = 0;
    std::vector<const void*> reset;
    {
        std::lock_guard<std::mutex> serial(g_own_queue_lock);
        if (own_queue_locked(hosts.front())) {
            // g_memory_lock is held until the unmapping is done, so no mapping is made in between.
            std::lock_guard<std::mutex> guard(g_memory_lock);
            for (ID3D12Resource* host : hosts) {
                auto it = g_texture_memory.find(host);
                if (it == g_texture_memory.end() || !it->second.heap) continue;
                ID3D12Device* device = nullptr;
                if (FAILED(host->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) continue;
                const D3D12_RESOURCE_DESC desc = host->GetDesc();
                const UINT slices = desc.DepthOrArraySize ? desc.DepthOrArraySize : 1;
                const UINT mips = desc.MipLevels ? desc.MipLevels : 1;
                UINT total = 0, count = mips * slices;
                D3D12_PACKED_MIP_INFO packed{};
                D3D12_TILE_SHAPE shape{};
                std::vector<D3D12_SUBRESOURCE_TILING> tiling(count);
                device->GetResourceTiling(host, &total, &packed, &shape, &count, 0, tiling.data());
                device->Release();
                std::vector<D3D12_TILED_RESOURCE_COORDINATE> coords;
                std::vector<D3D12_TILE_REGION_SIZE> sizes;
                const UINT used = tile_regions(slices, mips, packed, tiling, coords, sizes);
                if (!used) continue;
                const D3D12_TILE_RANGE_FLAGS null_range = D3D12_TILE_RANGE_FLAG_NULL;
                g_own_queue->UpdateTileMappings(host, static_cast<UINT>(coords.size()), coords.data(), sizes.data(), nullptr, 1,
                                                &null_range, nullptr, &used, D3D12_TILE_MAPPING_FLAG_NONE);
                g_heaps_retired.push_back({it->second.heap, g_submissions.load()});
                bytes += it->second.bytes;
                g_mapped_bytes -= it->second.bytes;
                it->second.heap = nullptr;
                it->second.bytes = 0;
                reset.push_back(host);
                ++unmapped;
            }
            if (unmapped) own_queue_wait_locked();
        }
    }
    if (!reset.empty()) {
        // Uploaded again at the next translated draw that reads it, whatever the memory holds then.
        std::lock_guard<std::mutex> guard(g_texture_lock);
        for (const void* host : reset) {
            auto it = g_texture_uploads.find(host);
            if (it == g_texture_uploads.end()) continue;
            retire_locked(it->second);
            it->second.filled = false;
            it->second.checked_at = 0;
            it->second.interval = 0;
        }
    }
    for (ID3D12Resource* host : hosts) host->Release();
    if (!unmapped) return;
    const uint64_t before = g_unmapped_count.fetch_add(unmapped), after = before + unmapped;
    const uint64_t total_bytes = g_unmapped_bytes += bytes;
    if (log_every() || before == 0 || (after ^ before) > before) {
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "texture memory of title memory the title freed is unmapped: %zu now (%llu bytes), total=%llu (%llu bytes); "
                      "mapped_bytes=%llu",
                      unmapped, static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(after),
                      static_cast<unsigned long long>(total_bytes), static_cast<unsigned long long>(g_mapped_bytes.load()));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "texture_memory_freed", detail);
    }
}

/*
 * Copies of title memory the title has freed (#782). A host buffer this layer made as a copy of
 * title memory that no resource object of the title's owns (a view's implicit shadow of buffer
 * memory, or the buffer for memory bound by address) used to be kept until a view replaced it, or
 * for the rest of the process. Once the title frees or unmaps that memory nothing can use the
 * copy again. xmem tells the mapping listener (bx_xmem_internal.h) of every such change; the
 * listener may not call xmem, so the range is only recorded here. At the next submission each such
 * copy over a recorded range whose memory is no longer all present is retired, and released
 * kReleaseAfter submissions later, as a replaced implicit shadow is. Memory remapped to other pages
 * stays present and its copies are kept (a bound range is still refreshed from it at every
 * submission). Texture shadows are left alone: their contents are read from title memory again at
 * translated draws, and a title may map pages under a texture view again later.
 */
std::mutex g_changed_lock;
std::vector<std::pair<uint64_t, uint64_t>> g_changed;   // ranges whose mapping changed since the last check
constexpr size_t kChangedMax = 4096;                     // more are merged into one bounding range
std::atomic<uint64_t> g_freed_retired_total{0};

void note_mapping_changed(uint64_t begin, uint64_t end) {
    if (end <= begin) return;
    std::lock_guard<std::mutex> guard(g_changed_lock);
    if (g_changed.size() < kChangedMax) {
        g_changed.emplace_back(begin, end);
        return;
    }
    uint64_t lo = begin, hi = end;
    for (const auto& r : g_changed) {
        lo = r.first < lo ? r.first : lo;
        hi = r.second > hi ? r.second : hi;
    }
    g_changed.assign(1, {lo, hi});
}

void retire_freed_copies() {
    std::vector<std::pair<uint64_t, uint64_t>> changed;
    {
        std::lock_guard<std::mutex> guard(g_changed_lock);
        changed.swap(g_changed);
    }
    if (changed.empty()) return;
    struct Candidate {
        const void* host;
        uint64_t va, size;
    };
    std::vector<Candidate> candidates;
    std::vector<std::pair<ID3D12Resource*, Candidate>> textures;   // reserved textures, referenced
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (const auto& r : changed) {
            for_candidates_locked(r.first, r.second, [&](size_t i) {
                const Shadow& s = g_shadows[i];
                if (s.buffer && !s.unified && (s.implicit || s.bound) && s.title_va < r.second && r.first < s.title_va + s.size) {
                    candidates.push_back({s.host, s.title_va, s.size});
                } else if (!s.buffer && s.reserved && s.title_va < r.second) {
                    const uint64_t span = s.span ? s.span : title_span(s.desc);
                    if (r.first < s.title_va + span) {
                        s.host->AddRef();   // kept alive until its memory is dealt with, whatever the title releases meanwhile
                        textures.push_back({s.host, Candidate{s.host, s.title_va, span}});
                    }
                }
                return false;
            });
        }
    }
    // Checked without g_lock: the check asks xmem about pages it has not touched yet.
    std::vector<const void*> freed;
    for (const Candidate& c : candidates) {
        if (!readable(reinterpret_cast<const void*>(c.va), c.size)) freed.push_back(c.host);
    }
    if (!textures.empty()) {
        std::vector<ID3D12Resource*> gone_memory;
        for (const auto& t : textures) {
            if (!readable(reinterpret_cast<const void*>(t.second.va), t.second.size)) {
                gone_memory.push_back(t.first);
            } else {
                t.first->Release();
            }
        }
        if (!gone_memory.empty()) unmap_freed_texture_memory(gone_memory);
    }
    if (freed.empty()) return;
    std::vector<Shadow> gone;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (const void* host : freed) {
            const size_t i = find_host_locked(host);   // SIZE_MAX: listed twice, or replaced meanwhile
            if (i == SIZE_MAX) continue;
            gone.push_back(g_shadows[i]);
            remove_at_locked(i);
        }
    }
    if (gone.empty()) return;
    retire_implicit(gone);
    const uint64_t before = g_freed_retired_total.fetch_add(gone.size()), after = before + gone.size();
    // Logged at the first retirement and whenever the total passes a power of two (every time with
    // BX_PLACED_LOG_EVERY=1).
    if (log_every() || before == 0 || (after ^ before) > before) {
        uint64_t bytes = 0;
        for (const Shadow& s : gone) bytes += s.size;
        char detail[200];
        std::snprintf(detail, sizeof(detail),
                      "host copies of title memory the title freed are retired: %zu now (%llu bytes), total=%llu; released %llu "
                      "submissions later",
                      gone.size(), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(after),
                      static_cast<unsigned long long>(kReleaseAfter));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "title_memory_freed", detail);
    }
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
    D3D12_SHADER_RESOURCE_VIEW_DESC pc{};
    std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    // The size of a buffer view's elements (0: not a buffer view, or a format of unknown size). A
    // buffer view is made on the title's memory itself where that can be shared (view_buffer).
    const bool of_buffer = pc.ViewDimension == D3D12_SRV_DIMENSION_BUFFER;
    UINT view_element = 0;
    if (of_buffer) {
        bool block = false;
        view_element = (pc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4
                       : pc.Buffer.StructureByteStride ? pc.Buffer.StructureByteStride
                                                       : bx_texture_element_bytes(pc.Format, &block);
        if (block) view_element = 0;
    }
    UINT64 first = of_buffer ? pc.Buffer.FirstElement : 0;
    ID3D12Resource* resource = of_buffer ? view_buffer(device, view_location(xbox_desc), *resource_desc, view_element, false, &first)
                                         : implicit_shadow(device, view_location(xbox_desc), *resource_desc);
    if (!resource) return;
    BxHostFormat<D3D12_SHADER_RESOURCE_VIEW_DESC> host;
    const D3D12_SHADER_RESOURCE_VIEW_DESC* host_desc = host.of(&pc, "CreatePlacedRawShaderResourceViewX");
    D3D12_SHADER_RESOURCE_VIEW_DESC biased{};
    // The bytes the view starts into a buffer that is the title's memory (0 on a copy).
    const uint64_t bias = of_buffer ? (first - pc.Buffer.FirstElement) * view_element : 0;
    if (bias && host_desc) {
        biased = *host_desc;
        biased.Buffer.FirstElement = first;
        host_desc = &biased;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC matched{};
    host_desc = bx_match_host_rt_view(resource, host_desc, matched);
    device->CreateShaderResourceView(resource, host_desc, bx_xbox_host_cpu_handle(dest));
    // "Raw" is a view of placed memory without a resource object, a texture as often as a buffer:
    // the target build makes the views of its menu textures this way, once per frame, and copies
    // them into its draws' tables. A texture view leaves the marker CreatePlacedShaderResourceViewX
    // leaves, so translated draws find it and read the texture's contents from title memory.
    if (pc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
        bx_console_mark_srv(dest.ptr, resource, host_desc);
        return;
    }
    {   // diagnostic (unified-memory survey)
        const bool raw = (pc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
        bool block = false;
        const UINT e = raw ? 4 : pc.Buffer.StructureByteStride ? pc.Buffer.StructureByteStride : bx_texture_element_bytes(pc.Format, &block);
        bx_xbox_survey_buffer_view(view_location(xbox_desc), block ? 0 : e, raw ? 0 : pc.Buffer.StructureByteStride ? 1 : (e && !block) ? 2 : 3);
    }
    // On the console this view is a buffer descriptor in the title's memory: titles copy it into
    // their draws' tables with plain stores, and scalar buffer loads read it like a constant buffer.
    // Leave a marker of a constant view of its title memory, so the copy carries it and translated
    // draws read the buffer's current contents (console_descriptors.cpp).
    // Bytes per element: 4 for a raw view, the stride for a structured one, the format's size for a
    // typed one (16 for R32G32B32A32_FLOAT; buffer_format_bytes for formats the texture table lacks).
    // A typed view of a format without a known size, or of a block-compressed one, gets no marker.
    uint64_t element = 4;
    if (!(pc.Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW)) {
        if (pc.Buffer.StructureByteStride) {
            element = pc.Buffer.StructureByteStride;
        } else {
            bool block = false;
            element = bx_texture_element_bytes(pc.Format, &block);
            if (!element && !block) element = buffer_format_bytes(pc.Format);
            if (!element || block) return;
        }
    }
    const uint64_t offset = pc.Buffer.FirstElement * element;
    const uint64_t view_bytes = static_cast<uint64_t>(pc.Buffer.NumElements) * element;
    uint64_t bytes = view_bytes;
    if (bytes > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16) bytes = D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
    cbv.BufferLocation = resource->GetGPUVirtualAddress() + bias + offset;
    cbv.SizeInBytes = static_cast<UINT>((bytes + 255) & ~255ull);
    // The fallback lies in the view's buffer, which is released when the title replaces it (a copy)
    // or the memory under it changes (a shared one); the marker is told (bx_console_forget_resource).
    // The title's view rides along: typed buffer loads unpack by its format (#822).
    if (bytes) bx_console_mark_cbv_of(dest.ptr, view_location(xbox_desc) + offset, cbv, resource, &pc, view_bytes);
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_raw_uav_x(void* self, const D3D12_RESOURCE_DESC* resource_desc,
                                                               const void* xbox_desc, D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedRawUnorderedAccessViewX");
    if (!resource_desc || !xbox_desc) return;
    auto* device = bx_xbox_host<ID3D12Device>(self);
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc{};
    std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    UINT view_element = 0;   // as for the raw SRV above
    if (pc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
        const bool raw = (pc.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) != 0;
        bool block = false;
        const UINT e = raw ? 4 : pc.Buffer.StructureByteStride ? pc.Buffer.StructureByteStride : bx_texture_element_bytes(pc.Format, &block);
        view_element = block ? 0 : e;
        // diagnostic (unified-memory survey)
        bx_xbox_survey_buffer_view(view_location(xbox_desc), view_element, raw ? 0 : pc.Buffer.StructureByteStride ? 1 : (e && !block) ? 2 : 3);
    }
    const bool of_buffer = pc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER;
    UINT64 first = of_buffer ? pc.Buffer.FirstElement : 0;
    ID3D12Resource* resource = of_buffer ? view_buffer(device, view_location(xbox_desc), *resource_desc, view_element, true, &first)
                                         : implicit_shadow(device, view_location(xbox_desc), *resource_desc);
    if (!resource) return;
    if (of_buffer) pc.Buffer.FirstElement = first;   // where the view starts in a buffer that is the title's memory
    bx_xbox_create_host_uav(device, resource, nullptr, &pc, bx_xbox_host_cpu_handle(dest), "CreatePlacedRawUnorderedAccessViewX",
                            dest.ptr);
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_srv_x(void* self, ID3D12Resource* resource, const void* xbox_desc,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedShaderResourceViewX");
    D3D12_SHADER_RESOURCE_VIEW_DESC pc{};
    if (xbox_desc) std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    BxHostFormat<D3D12_SHADER_RESOURCE_VIEW_DESC> host;
    ID3D12Resource* host_resource = bx_xbox_unwrap_as(resource);
    const D3D12_SHADER_RESOURCE_VIEW_DESC* host_desc = xbox_desc ? host.of(&pc, "CreatePlacedShaderResourceViewX") : nullptr;
    D3D12_SHADER_RESOURCE_VIEW_DESC biased{};
    if (host_desc && host_desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
        const bool raw = (host_desc->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0;
        bool block = false;
        const UINT element = raw ? 4
                             : host_desc->Buffer.StructureByteStride ? host_desc->Buffer.StructureByteStride
                                                                     : bx_texture_element_bytes(host_desc->Format, &block);
        biased = *host_desc;
        host_resource = bx_xbox_buffer_for_view(bx_xbox_host<ID3D12Device>(self), host_resource, block ? 0 : element,
                                                &biased.Buffer.FirstElement);
        host_desc = &biased;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC matched{};
    host_desc = bx_match_host_rt_view(host_resource, host_desc, matched);
    bx_xbox_host<ID3D12Device>(self)->CreateShaderResourceView(host_resource, host_desc, bx_xbox_host_cpu_handle(dest));
    // Translated draws find the view through its marker, as for CreateShaderResourceView (#745).
    bx_console_mark_srv(dest.ptr, host_resource, host_desc);
}

void STDMETHODCALLTYPE bx_xbox_device_create_placed_uav_x(void* self, ID3D12Resource* resource, const void* xbox_desc,
                                                           D3D12_CPU_DESCRIPTOR_HANDLE dest) {
    BX_D3D_TRACE("XboxDevice", "CreatePlacedUnorderedAccessViewX");
    D3D12_UNORDERED_ACCESS_VIEW_DESC pc{};
    if (xbox_desc) std::memcpy(&pc, xbox_desc, kPcViewDescBytes);
    ID3D12Resource* host_resource = bx_xbox_unwrap_as(resource);
    bx_xbox_create_host_uav(bx_xbox_host<ID3D12Device>(self), host_resource, nullptr, xbox_desc ? &pc : nullptr,
                            bx_xbox_host_cpu_handle(dest), "CreatePlacedUnorderedAccessViewX", dest.ptr);
}

bool bx_xbox_try_host_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title, D3D12_GPU_VIRTUAL_ADDRESS* host) {
    {
        std::lock_guard<std::mutex> guard(g_lock);
        bool found = false;
        for_candidates_locked(title, title + 1, [&](size_t i) {
            const Shadow& s = g_shadows[i];
            if (title >= s.title_va && title < s.title_va + s.size && !s.stale) {
                *host = s.host->GetGPUVirtualAddress() + s.host_bias + (title - s.title_va);
                found = true;
            }
            return found;
        });
        if (found) return true;
    }
    // Title memory a view or a binding already has a shared buffer over (unified_memory.h).
    return bx_unified_find_gpu_va(title, host);
}

uint64_t bx_xbox_buffer_bias(ID3D12Resource* host) {
    if (!host || !bx_unified_enabled()) return 0;
    std::lock_guard<std::mutex> guard(g_lock);
    const size_t i = find_host_locked(host);
    return i == SIZE_MAX ? 0 : g_shadows[i].host_bias;
}

bool bx_xbox_unified_buffer(ID3D12Resource* host, uint64_t* title_va, D3D12_RESOURCE_DESC* title_desc, uint64_t* bias) {
    if (!host || !bx_unified_enabled()) return false;
    std::lock_guard<std::mutex> guard(g_lock);
    const size_t i = find_host_locked(host);
    if (i == SIZE_MAX || !g_shadows[i].unified) return false;
    if (title_va) *title_va = g_shadows[i].title_va;
    if (title_desc) *title_desc = g_shadows[i].desc;
    if (bias) *bias = g_shadows[i].host_bias;
    return true;
}

bool bx_xbox_resolve_buffer(ID3D12Resource*& host, UINT64& offset, UINT64 bytes, ID3D12Resource* exclude) {
    if (!host || !bx_unified_enabled()) return true;
    uint64_t title_va;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i == SIZE_MAX || !g_shadows[i].unified) return true;
        const Shadow& s = g_shadows[i];
        if (offset > s.size || bytes > s.size - offset) return false;
        if (!s.stale) {
            offset += s.host_bias;
            return true;
        }
        title_va = s.title_va + offset;
    }
    // A remap leaves the original host resource on the old pages. Look up the
    // current mapping for this region without holding the shadow lock.
    ID3D12Resource* cover = nullptr;
    uint64_t at = 0;
    if (!bx_unified_cover(title_va, bytes, 0, false, &cover, &at, exclude)) return false;
    host = cover;
    offset = at;
    return true;
}

namespace {

void record_buffer_copy(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, UINT64 dst_offset,
                        ID3D12Resource* src, UINT64 src_offset, UINT64 bytes) {
    if (!bytes) return;
    if (!bx_xbox_resolve_buffer(src, src_offset, bytes, dst) ||
        !bx_xbox_resolve_buffer(dst, dst_offset, bytes, src)) {
        static std::atomic<uint64_t> failures{0};
        uint64_t total;
        if (sampled(failures, &total)) {
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "unified_copy_unavailable",
                        "buffer copy skipped: a placed-buffer range is out of bounds or cannot be wrapped");
        }
        return;
    }
    list->CopyBufferRegion(dst, dst_offset, src, src_offset, bytes);
}

} // namespace

void STDMETHODCALLTYPE bx_xbox_list_copy_buffer_region(void* self, ID3D12Resource* dst, UINT64 dst_offset,
                                                       ID3D12Resource* src, UINT64 src_offset, UINT64 bytes) {
    BX_D3D_TRACE("XboxGraphicsCommandList", "CopyBufferRegion");
    record_buffer_copy(bx_xbox_host<ID3D12GraphicsCommandList>(self), bx_xbox_unwrap_as<ID3D12Resource>(dst), dst_offset,
                       bx_xbox_unwrap_as<ID3D12Resource>(src), src_offset, bytes);
}

bool bx_xbox_copy_unified_buffers(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src) {
    if (!dst || !src || !bx_unified_enabled()) return false;
    D3D12_RESOURCE_DESC dst_desc{}, src_desc{};
    const bool dst_shared = bx_xbox_unified_buffer(dst, nullptr, &dst_desc, nullptr);
    const bool src_shared = bx_xbox_unified_buffer(src, nullptr, &src_desc, nullptr);
    if (!dst_shared && !src_shared) return false;
    if (!dst_shared) dst->GetDesc(&dst_desc);
    if (!src_shared) src->GetDesc(&src_desc);
    if (dst_desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || src_desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) return false;
    record_buffer_copy(list, dst, 0, src, 0, dst_desc.Width < src_desc.Width ? dst_desc.Width : src_desc.Width);
    return true;
}

ID3D12Resource* bx_xbox_buffer_for_view(ID3D12Device* device, ID3D12Resource* host, UINT element, UINT64* first, bool writable) {
    uint64_t title_va = 0, bias = 0;
    D3D12_RESOURCE_DESC desc{};
    bool stale = false;
    {
        if (!host || !bx_unified_enabled()) return host;
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i == SIZE_MAX || !g_shadows[i].unified) return host;
        title_va = g_shadows[i].title_va;
        desc = g_shadows[i].desc;
        bias = g_shadows[i].host_bias;
        stale = g_shadows[i].stale;
    }
    // The placed buffer's own host buffer serves the view when the view's elements are whole from
    // its start and it still shows the pages the title has at the address.
    if (!stale && (!bias || (element && bias % element == 0))) {
        if (bias) *first += bias / element;
        return host;
    }
    // Otherwise a buffer kept over the same memory as it is mapped now, from a start where the
    // view's elements are whole; or, when that cannot be had, a copy of the title's buffer.
    ID3D12Resource* other = view_buffer(device, title_va, desc, element, writable, first);
    return other ? other : host;
}

extern "C" D3D12_RESOURCE_DESC* STDMETHODCALLTYPE bx_xbox_resource_get_desc(void* self, D3D12_RESOURCE_DESC* out) {
    BX_D3D_TRACE("XboxResource", "GetDesc");
    auto* host = bx_xbox_host<ID3D12Resource>(self);
    if (bx_xbox_unified_buffer(host, nullptr, out, nullptr)) return out;
    return host->GetDesc(out);
}

extern "C" D3D12_RESOURCE_DESC1* STDMETHODCALLTYPE bx_xbox_resource_get_desc1(void* self, D3D12_RESOURCE_DESC1* out) {
    BX_D3D_TRACE("XboxResource", "GetDesc1");
    auto* host = bx_xbox_host<ID3D12Resource2>(self);
    D3D12_RESOURCE_DESC title{};
    if (bx_xbox_unified_buffer(host, nullptr, &title, nullptr)) {
        // D3D12_RESOURCE_DESC1 is D3D12_RESOURCE_DESC followed by SamplerFeedbackMipRegion.
        *out = D3D12_RESOURCE_DESC1{};
        std::memcpy(out, &title, sizeof(title));
        return out;
    }
    return host->GetDesc1(out);
}

void bx_xbox_placed_mapping_changed(uint64_t begin, uint64_t end) {
    note_mapping_changed(begin, end);   // copies of memory the title frees are released (retire_freed_copies)
    static std::atomic<uint64_t> total{0};
    size_t hit = 0;
    uint64_t first_va = 0, first_size = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for_candidates_locked(begin, end, [&](size_t i) {
            Shadow& s = g_shadows[i];
            if (s.unified && !s.stale && s.title_va < end && begin < s.title_va + s.size) {
                s.stale = true;
                if (!hit++) {
                    first_va = s.title_va;
                    first_size = s.size;
                }
            }
            return false;
        });
    }
    if (!hit) return;
    // The buffer still shows the pages it was made over. Views of it, memory bound by address and
    // commands recorded after the remap that name it resolve the pages now there (bx_unified_cover).
    const uint64_t before = total.fetch_add(hit), after = before + hit;
    if (before == 0 || (after ^ before) > before) {
        char detail[300];
        std::snprintf(detail, sizeof(detail),
                      "the title mapped other pages at 0x%llx..0x%llx under %zu shared placed buffer(s) (first 0x%llx, %llu bytes); "
                      "their host buffers keep the pages they were made over (views, bound memory and commands recorded "
                      "from now on use the new pages); total=%llu",
                      static_cast<unsigned long long>(begin), static_cast<unsigned long long>(end), hit,
                      static_cast<unsigned long long>(first_va), static_cast<unsigned long long>(first_size),
                      static_cast<unsigned long long>(after));
        bx_log_emit(BX_LOG_WARN, "d3d12_xs", "unified_stale_buffer", detail);
    }
}

/*
 * Title memory bound as index or vertex data.
 *
 * On the console a GPU virtual address is the title's own address and the GPU reads the memory
 * when the commands execute. A title therefore binds index and vertex data that it keeps in
 * draw. Here such a range gets a CPU-writable host buffer of its own (once: later ranges inside
 * it reuse it; it is released once the title frees the memory, retire_freed_copies), and every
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
    size_t found = SIZE_MAX;
    for_candidates_locked(va, va + (size ? size : 1), [&](size_t i) {
        const Shadow& s = g_shadows[i];
        if (s.buffer && !s.stale && va >= s.title_va && va + size <= s.title_va + s.size) found = i;
        return found != SIZE_MAX;
    });
    return found;
}

} // namespace

bool bx_xbox_title_memory_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size, D3D12_GPU_VIRTUAL_ADDRESS* host,
                                 ID3D12Resource** held) {
    if (held) *held = nullptr;
    if (!title || !size) return false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = buffer_holding_locked(title, size);
        if (i != SIZE_MAX && g_shadows[i].unified) {
            *host = g_shadows[i].host->GetGPUVirtualAddress() + g_shadows[i].host_bias + (title - g_shadows[i].title_va);
            if (held) {
                *held = g_shadows[i].host;
                (*held)->AddRef();
            }
            return true;
        }
    }
    ID3D12Resource* buffer = nullptr;
    uint64_t offset = 0;
    if (!bx_unified_cover(title, size, 0, true, &buffer, &offset)) return false;
    *host = buffer->GetGPUVirtualAddress() + offset;
    if (held) {
        // A cover is released some submissions after the title remaps its memory; the caller keeps
        // its own reference for as long as recorded work may name the buffer.
        *held = buffer;
        buffer->AddRef();
    }
    return true;
}

ID3D12Resource* bx_xbox_title_buffer_for_read(D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size, UINT64* offset) {
    if (!title || !size || size > UINT64_MAX - title) return nullptr;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = buffer_holding_locked(title, size);
        if (i != SIZE_MAX) {
            const Shadow& s = g_shadows[i];
            const UINT64 at = title - s.title_va;
            // A committed allocation can contain padding past the logical buffer.
            if (at > s.desc.Width || size > s.desc.Width - at) return nullptr;
            *offset = s.host_bias + at;
            s.host->AddRef();
            return s.host;
        }
        bool truncated = false;
        for_candidates_locked(title, title + 1, [&](size_t candidate) {
            const Shadow& s = g_shadows[candidate];
            if (s.buffer && title >= s.title_va && title - s.title_va < s.size) {
                const UINT64 at = title - s.title_va;
                truncated = at > s.desc.Width || size > s.desc.Width - at;
            }
            return truncated;
        });
        if (truncated) return nullptr;
    }
    ID3D12Resource* buffer = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS host_va = 0;
    if (!bx_xbox_title_memory_gpu_va(title, size, &host_va, &buffer)) return nullptr;
    *offset = host_va - buffer->GetGPUVirtualAddress();
    return buffer;
}

bool bx_xbox_bind_title_memory(ID3D12GraphicsCommandList* list, D3D12_GPU_VIRTUAL_ADDRESS title, UINT64 size,
                               D3D12_GPU_VIRTUAL_ADDRESS* host) {
    if (!list || !title || !size || size > kMaxBoundBytes) return false;
    bool found = false;
    D3D12_GPU_VIRTUAL_ADDRESS in_copy = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = buffer_holding_locked(title, size);
        if (i != SIZE_MAX) {
            in_copy = g_shadows[i].host->GetGPUVirtualAddress() + g_shadows[i].host_bias + (title - g_shadows[i].title_va);
            if (g_shadows[i].unified) {   // the title's memory itself: nothing to refresh at submission
                *host = in_copy;
                return true;
            }
            found = true;
        }
    }
    // Title memory the host can wrap is bound as it is: the GPU reads it when the commands run, as
    // on the console, and nothing is copied at submission. That is preferred to a copy this table
    // has of the range (a view's, or a placed buffer's the host refused to wrap).
    if (bx_unified_gpu_va(title, size, host)) return true;
    if (found) *host = in_copy;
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
        static std::atomic<uint64_t> made{0};
        ID3D12Resource* resource = nullptr;
        const HRESULT hr = make_shadow(device, title, desc, "host buffer for bound title memory", made, &resource, false);
        device->Release();
        if (FAILED(hr) || !resource) return false;
        {
            std::lock_guard<std::mutex> guard(g_lock);
            const size_t i = find_host_locked(resource);
            if (i != SIZE_MAX) g_shadows[i].bound = true;
        }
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
        copy_buffer(g_shadows[i], true, begin, begin + r.size, BxTitleCopy::BoundRefresh);
    }
}

D3D12_GPU_VIRTUAL_ADDRESS bx_xbox_host_gpu_va(D3D12_GPU_VIRTUAL_ADDRESS title) {
    if (!title) return title;
    D3D12_GPU_VIRTUAL_ADDRESS out = title;   // not a title address this layer knows: a host address already, or untranslated
    bx_xbox_try_host_gpu_va(title, &out);
    return out;
}

bool bx_xbox_title_memory_attach(ID3D12Resource* host, uint64_t title_va, uint64_t size, ULONGLONG attributes) {
    Shadow record{host, title_va, size, host->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER, host->GetDesc(), attributes};
    record.host_bytes = record.desc.Width;
    ID3D12Device* device = nullptr;
    if (!record.buffer && SUCCEEDED(host->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) && device) {
        record.host_bytes = device->GetResourceAllocationInfo(0, 1, &record.desc).SizeInBytes;
        device->Release();
    }
    return remember(record);
}

/*
 * A committed buffer's XMemAlloc memory shared with the title (#782): where the host can wrap the
 * memory (unified_memory.h), the buffer is that memory, as a placed buffer is, so nothing is
 * copied at Map, Unmap or submission, whatever its size, and no host copy of it is held. Before
 * this, every committed buffer kept a host buffer of its own beside its title memory, and one the
 * title kept mapped was copied whole before every submission up to 16 MiB and never above.
 */
namespace {
struct ShareContext {
    Shadow record;
    REFIID riid;
    void* as = nullptr;
};
std::atomic<uint64_t> g_committed_shared{0}, g_committed_shared_bytes{0};
} // namespace

bool bx_xbox_title_memory_share(const D3D12_RESOURCE_DESC& desc, uint64_t title_va, ULONGLONG attributes, REFIID riid, void** out) {
    *out = nullptr;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !title_va || !bx_unified_enabled()) return false;
    ShareContext context{Shadow{nullptr, title_va, desc.Width, true, desc, attributes}, riid};
    context.record.unified = true;
    context.record.host_bytes = 0;   // the title's memory: no host memory of its own (report_host_memory)
    const bool shared = bx_unified_buffer(
        title_va, desc.Width, desc.Flags,
        [](void* raw, ID3D12Resource* host, uint64_t bias) {
            auto* c = static_cast<ShareContext*>(raw);
            if (FAILED(host->QueryInterface(c->riid, &c->as)) || !c->as) return false;
            c->record.host = host;
            c->record.host_bias = bias;
            if (!remember(c->record)) {
                static_cast<IUnknown*>(c->as)->Release();
                c->as = nullptr;
                return false;
            }
            host->Release();   // the caller's reference is the one QueryInterface added
            return true;
        },
        &context);
    if (!shared || !context.as) return false;
    *out = context.as;
    const uint64_t n = ++g_committed_shared;
    const uint64_t bytes = g_committed_shared_bytes += desc.Width;
    if (log_every() || (n & (n - 1)) == 0) {
        char detail[224];
        std::snprintf(detail, sizeof(detail),
                      "committed buffer title_va=0x%llx width=%llu: the host buffer is the title's memory (bias %llu); total=%llu "
                      "bytes=%llu",
                      static_cast<unsigned long long>(title_va), static_cast<unsigned long long>(desc.Width),
                      static_cast<unsigned long long>(context.record.host_bias), static_cast<unsigned long long>(n),
                      static_cast<unsigned long long>(bytes));
        bx_log_emit(BX_LOG_INFO, "d3d12_xs", "committed_unified", detail);
    }
    return true;
}

void bx_xbox_texture_memory_for_write(ID3D12Resource* host) {
    if (!host) return;
    {
        std::lock_guard<std::mutex> guard(g_memory_lock);
        auto it = g_texture_memory.find(host);
        if (it == g_texture_memory.end() || it->second.heap) return;
    }
    // A GPU write into a reserved texture without memory would be dropped. The title's list runs
    // later on a queue of its own, so the mapping is made on this layer's queue and waited for.
    std::lock_guard<std::mutex> serial(g_own_queue_lock);
    HRESULT hr = E_FAIL;
    if (own_queue_locked(host)) {
        std::lock_guard<std::mutex> guard(g_memory_lock);
        auto it = g_texture_memory.find(host);
        hr = it == g_texture_memory.end() ? S_FALSE : map_texture_memory_locked(g_own_queue, host, it->second);
    }
    if (hr == S_OK) {
        own_queue_wait_locked();
    } else if (FAILED(hr)) {
        static std::atomic<int> logged{0};
        if (logged.fetch_add(1) < 8) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "texture memory for a GPU write not mapped (hr=0x%08lx); the write is lost",
                          static_cast<unsigned long>(hr));
            bx_log_emit(BX_LOG_WARN, "d3d12_xs", "texture_memory", detail);
        }
    }
}

ID3D12Resource* bx_xbox_texture_contents(ID3D12Resource* host, BxTextureUploads* uploads) {
    if (!uploads || !uploads->list) return host;
    Shadow shadow{};
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i == SIZE_MAX || g_shadows[i].buffer) return host;
        shadow = g_shadows[i];
    }
    const TextureKind kind = texture_kind(shadow.desc);
    if (kind == TextureKind::None) {
        note_texture_skipped(shadow.desc, "no copy for this layout or format");
        return host;
    }
    // The texture's entry, made on first use. The lock is held for the whole check and upload:
    // the upload writes the entry's buffer and records onto the submission's list.
    std::lock_guard<std::mutex> guard(g_texture_lock);
    sweep_retired_locked();
    TextureUpload& known = g_texture_uploads[host];
    if (!known.upload_bytes || known.title_va != shadow.title_va) {
        retire_locked(known);
        known = TextureUpload{};
        if (!prepare_upload(host, known)) {
            g_texture_uploads.erase(host);
            note_texture_skipped(shadow.desc, "the host refused its upload buffer");
            return host;
        }
        known.title_va = shadow.title_va;
    }
    const uint64_t now = GetTickCount64();
    if (known.filled && now - known.checked_at < known.interval) return host;
    // The GPU is still copying from this buffer (from an earlier submission): check later.
    if (known.fence && known.fence->GetCompletedValue() < known.fence_value) return host;
    // The GPU is past the last copy, so its upload buffer may be written again: a texture the title
    // keeps changing reuses it; one found unchanged releases it below and makes one again only when
    // its title memory changes (#782).
    known.checked_at = now;
    // The title memory the texture occupies.
    uint64_t bytes = 0;
    UINT title_pitch = 0;
    bool block = false;
    const UINT element = bx_texture_element_bytes(shadow.desc.Format, &block);
    if (kind == TextureKind::Linear) {
        title_pitch = static_cast<UINT>((shadow.desc.Width * element + 255) / 256 * 256);
        bytes = static_cast<uint64_t>(title_pitch) * shadow.desc.Height;
    } else {
        uint64_t alignment = 0;
        if (!bx_gdk_xg_layout_size(shadow.desc, &bytes, &alignment)) bytes = 0;
    }
    HRESULT hr = E_FAIL;
    UINT subresources = 0;
    uint64_t sample = 0;
    const bool filled = known.filled;
    if (!bytes) {
        hr = E_NOTIMPL;
    } else if (!readable(reinterpret_cast<const void*>(shadow.title_va), bytes)) {
        hr = E_ACCESSDENIED;
    } else {
        sample = sample_hash(shadow.title_va, bytes);
        if (filled && sample == known.sample) {
            hr = S_FALSE;   // checked, unchanged
            if (known.upload) {
                known.upload->Release();
                known.upload = nullptr;
                known.mapped = nullptr;
            }
        } else {
            if (known.upload) {
                if (filled) {   // the first copy writes the buffer prepare_upload made
                    ++g_stat_uploads_reused;
                    note_shadow_stats();
                }
                hr = S_OK;
            } else {
                hr = make_upload(host, known);   // a failure is logged below; the next draw tries again
            }
            if (SUCCEEDED(hr) && kind == TextureKind::Linear) {
                const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = known.footprints[0];
                const size_t row = static_cast<size_t>(shadow.desc.Width) * element;
                for (UINT y = 0; y < shadow.desc.Height; ++y) {
                    std::memcpy(known.mapped + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch,
                                reinterpret_cast<const uint8_t*>(shadow.title_va) + static_cast<size_t>(y) * title_pitch, row);
                }
                subresources = 1;
                hr = S_OK;
                bx_title_copy_count(BxTitleCopy::TextureUpload, static_cast<uint64_t>(row) * shadow.desc.Height);
            } else if (SUCCEEDED(hr)) {
                hr = bx_gdk_xg_detile(shadow.desc, reinterpret_cast<const void*>(shadow.title_va), known.mapped,
                                      known.footprints.data(), known.rows.data(), static_cast<UINT>(known.footprints.size()),
                                      &subresources);
                if (hr == S_OK) bx_title_copy_count(BxTitleCopy::TextureUpload, bytes);
            }
        }
    }
    if (hr == S_OK && shadow.reserved) {
        // Texture memory on first use: mapped on the submitting queue, which executes the upload
        // list after it.
        HRESULT mapped = E_FAIL;
        if (uploads->queue) {
            std::lock_guard<std::mutex> guard(g_memory_lock);
            auto it = g_texture_memory.find(host);
            mapped = it == g_texture_memory.end() ? E_UNEXPECTED : map_texture_memory_locked(uploads->queue, host, it->second);
        }
        if (FAILED(mapped)) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1) < 8) {
                char detail[160];
                std::snprintf(detail, sizeof(detail), "texture memory not mapped (hr=0x%08lx); contents not uploaded",
                              static_cast<unsigned long>(mapped));
                bx_log_emit(BX_LOG_WARN, "d3d12_xs", "texture_memory", detail);
            }
            hr = mapped;
        }
    }
    if (hr == S_OK) {
        ID3D12GraphicsCommandList* list = uploads->list;
        // A simultaneous-access shadow is promoted from COMMON by the copy and decays back after
        // the list; one without it (the host refused the flag) is moved explicitly from COMMON.
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = host;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        if (!shadow.simultaneous) list->ResourceBarrier(1, &b);
        for (UINT sub = 0; sub < subresources; ++sub) {
            D3D12_TEXTURE_COPY_LOCATION dst{host, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            dst.SubresourceIndex = sub;
            D3D12_TEXTURE_COPY_LOCATION src{known.upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = known.footprints[sub];
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        if (!shadow.simultaneous) list->ResourceBarrier(1, &b);
        uploads->recorded = true;
        known.fence = uploads->fence;
        known.fence_value = uploads->value;
        known.filled = true;
        known.sample = sample;
        // Changed: checked again at its next draw. A video or other texture the title rewrites
        // every frame is then copied as often as it changes, not at most every few hundred ms.
        known.interval = 0;
    } else if (hr == S_FALSE) {
        const uint64_t next = known.interval < kTextureCheckMs ? kTextureCheckMs : known.interval * 2;
        known.interval = next > kTextureCheckMaxMs ? kTextureCheckMaxMs : next;
    } else if (!known.filled) {
        known.checked_at = 0;   // the next draw tries again
    }
    if (hr != S_FALSE) {
        static std::atomic<int> logged{0};
        static std::atomic<int> failures{0};
        static std::atomic<int> recopied{0};
        const bool again = SUCCEEDED(hr) && filled;
        if (FAILED(hr) ? failures.fetch_add(1) < 16 : again ? recopied.fetch_add(1) < 8 : logged.fetch_add(1) < 8) {
            char detail[256];
            std::snprintf(detail, sizeof(detail), "%s texture %llux%u layout=0x%x format=%d mips=%u: %u subresource(s)%s, hr=0x%08lx",
                          kind == TextureKind::Linear ? "linear" : "tiled", static_cast<unsigned long long>(shadow.desc.Width),
                          shadow.desc.Height, static_cast<UINT>(shadow.desc.Layout), static_cast<int>(shadow.desc.Format),
                          shadow.desc.MipLevels, subresources, again ? " copied again: its title memory changed" : "",
                          static_cast<unsigned long>(hr));
            bx_log_emit(FAILED(hr) ? BX_LOG_WARN : BX_LOG_INFO, "d3d12_xs", "texture_contents", detail);
        }
    }
    return host;
}

namespace {

/* Diagnostic (unified-memory survey): filled by the bx_xbox_survey_* calls below. */
struct Survey {
    std::atomic<uint64_t> views[4]{};   // raw, structured, typed, element size unknown
    std::atomic<uint64_t> of_resources{0};
    std::atomic<uint64_t> fits{0}, fits_shifted{0}, misfits{0};
    std::atomic<uint64_t> cbv_made{0}, cbv_made_aligned{0}, cbv_used{0}, cbv_used_aligned{0};
    std::atomic<uint64_t> remapped{0}, remapped_under_placed{0}, remapped_under_view{0};
    std::mutex lock;
    std::map<UINT, std::pair<uint64_t, uint64_t>> by_element;   // element bytes -> views, views that do not fit
} g_survey;

void report_survey() {
    auto n = [](const std::atomic<uint64_t>& v) { return static_cast<unsigned long long>(v.load()); };
    char detail[400];
    std::snprintf(detail, sizeof(detail),
                  "buffer views: raw %llu, structured %llu, typed %llu, unknown %llu (of placed resources %llu); start a whole element "
                  "into their 64 KiB page %llu, only into an earlier 16 KiB page %llu, neither %llu; constant buffers 256-aligned: "
                  "made %llu of %llu, used %llu of %llu",
                  n(g_survey.views[0]), n(g_survey.views[1]), n(g_survey.views[2]), n(g_survey.views[3]), n(g_survey.of_resources),
                  n(g_survey.fits), n(g_survey.fits_shifted), n(g_survey.misfits), n(g_survey.cbv_made_aligned), n(g_survey.cbv_made),
                  n(g_survey.cbv_used_aligned), n(g_survey.cbv_used));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "unified_survey", detail);
    int at = std::snprintf(detail, sizeof(detail),
                           "pages remapped by CopyPageMappings %llu: under a live placed buffer %llu, under a view's buffer only %llu; "
                           "views by element bytes (count/misfit):",
                           n(g_survey.remapped), n(g_survey.remapped_under_placed), n(g_survey.remapped_under_view));
    std::lock_guard<std::mutex> guard(g_survey.lock);
    for (const auto& [element, counts] : g_survey.by_element) {
        if (at <= 0 || at >= static_cast<int>(sizeof(detail)) - 40) break;
        at += std::snprintf(detail + at, sizeof(detail) - at, " %u:%llu/%llu", element, static_cast<unsigned long long>(counts.first),
                            static_cast<unsigned long long>(counts.second));
    }
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "unified_survey_detail", detail);
}

/*
 * Diagnostic (unified-memory measurements): every 10 s of submissions, what the host resources
 * this file made take, by kind. Buffers are counted at the size asked for, committed textures at
 * the size the host reports for them, reserved textures at the heap mapped behind them.
 * "committed" resources are the ones a title creates without placing them; "view" buffers are made
 * for a view of placed memory that has no resource; "bound" ones for memory bound by address.
 */
void report_host_memory() {
    static std::atomic<uint64_t> next{0};
    const uint64_t now = GetTickCount64();
    uint64_t due = next.load();
    if (now < due || !next.compare_exchange_strong(due, now + 10000)) return;
    struct Kind {
        uint64_t count = 0, bytes = 0;
    };
    Kind buf_placed, buf_committed, buf_view, buf_small, buf_medium, buf_large;
    Kind written_used, written_unused, used_target, used_barrier_only, used_draw, used_copy, first_use_recent;
    struct Unused {
        uint64_t bytes, width;
        UINT height;
        int format;
        UINT flags;
    };
    std::vector<Unused> unused;
    std::vector<uint64_t> buffer_pages, view_pages;
    Kind tex_reserved, tex_readonly, tex_written, tex_committed_written, tex_committed_other;
    constexpr UINT kWritten = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto add = [](Kind& k, uint64_t bytes) {
        ++k.count;
        k.bytes += bytes;
    };
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (size_t i = 0; i < g_count; ++i) {
            const Shadow& s = g_shadows[i];
            if (s.buffer) {
                add(s.title_attributes ? buf_committed : s.implicit ? buf_view : buf_placed, s.host_bytes);
                add(s.host_bytes < 16384 ? buf_small : s.host_bytes < (1u << 20) ? buf_medium : buf_large, s.host_bytes);
                if (!s.title_attributes && s.size) {   // placed in title memory: the 64 KiB pages it covers
                    for (uint64_t page = s.title_va >> 16; page <= (s.title_va + s.size - 1) >> 16; ++page) {
                        buffer_pages.push_back(page);
                        if (s.implicit) view_pages.push_back(page);
                    }
                }
            } else if (s.reserved) {
                add(tex_reserved, 0);
            } else {
                const bool written = (static_cast<UINT>(s.desc.Flags) & kWritten) != 0;
                if (written) {
                    if (s.used) {
                        add(written_used, s.host_bytes);
                        if (s.used & 1) add(used_target, s.host_bytes);
                        if (s.used == 2) add(used_barrier_only, s.host_bytes);
                        if (s.used & 4) add(used_draw, s.host_bytes);
                        if (s.used & 8) add(used_copy, s.host_bytes);
                        if (now - s.first_use_ms < 30000) add(first_use_recent, s.host_bytes);
                    } else {
                        add(written_unused, s.host_bytes);
                        unused.push_back({s.host_bytes, s.desc.Width, s.desc.Height, static_cast<int>(s.desc.Format), static_cast<UINT>(s.desc.Flags)});
                    }
                }
                add(s.title_attributes ? (written ? tex_committed_written : tex_committed_other) : (written ? tex_written : tex_readonly),
                    s.host_bytes);
            }
        }
    }
    uint64_t upload_bytes = 0, uploads = 0, retired = 0;
    {
        std::lock_guard<std::mutex> guard(g_texture_lock);
        for (const auto& entry : g_texture_uploads) {
            if (entry.second.upload) {
                ++uploads;
                upload_bytes += entry.second.upload_bytes;
            }
        }
        retired = g_retired.size();
    }
    constexpr double kMiB = 1024.0 * 1024.0;
    char detail[400];
    std::snprintf(detail, sizeof(detail),
                  "host buffers MiB (count): placed %.0f (%llu), committed %.0f (%llu), for views %.0f (%llu); "
                  "by size: under 16 KiB %.0f (%llu), to 1 MiB %.0f (%llu), larger %.0f (%llu)",
                  buf_placed.bytes / kMiB, static_cast<unsigned long long>(buf_placed.count), buf_committed.bytes / kMiB,
                  static_cast<unsigned long long>(buf_committed.count), buf_view.bytes / kMiB,
                  static_cast<unsigned long long>(buf_view.count), buf_small.bytes / kMiB, static_cast<unsigned long long>(buf_small.count),
                  buf_medium.bytes / kMiB, static_cast<unsigned long long>(buf_medium.count), buf_large.bytes / kMiB,
                  static_cast<unsigned long long>(buf_large.count));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "host_memory_buffers", detail);
    std::snprintf(detail, sizeof(detail),
                  "host textures MiB (count): reserved, mapped now %.0f (%llu mappings made so far, %llu reserved live); placed read-only committed %.0f (%llu); "
                  "placed GPU-written %.0f (%llu); title-committed GPU-written %.0f (%llu), other %.0f (%llu); "
                  "upload buffers %.0f (%llu live, %llu retiring)",
                  g_mapped_bytes.load() / kMiB, static_cast<unsigned long long>(g_mapped_count.load()),
                  static_cast<unsigned long long>(tex_reserved.count), tex_readonly.bytes / kMiB,
                  static_cast<unsigned long long>(tex_readonly.count), tex_written.bytes / kMiB,
                  static_cast<unsigned long long>(tex_written.count), tex_committed_written.bytes / kMiB,
                  static_cast<unsigned long long>(tex_committed_written.count), tex_committed_other.bytes / kMiB,
                  static_cast<unsigned long long>(tex_committed_other.count), upload_bytes / kMiB,
                  static_cast<unsigned long long>(uploads), static_cast<unsigned long long>(retired));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "host_memory_textures", detail);
    std::snprintf(detail, sizeof(detail),
                  "GPU-written textures MiB (count): used %.0f (%llu), never used %.0f (%llu); of the used: bound as a target %.0f (%llu), "
                  "in a translated draw's view %.0f (%llu), copied %.0f (%llu), named in a barrier only %.0f (%llu); first used in the last 30 s %.0f (%llu)",
                  written_used.bytes / kMiB, static_cast<unsigned long long>(written_used.count), written_unused.bytes / kMiB,
                  static_cast<unsigned long long>(written_unused.count), used_target.bytes / kMiB,
                  static_cast<unsigned long long>(used_target.count), used_draw.bytes / kMiB, static_cast<unsigned long long>(used_draw.count),
                  used_copy.bytes / kMiB, static_cast<unsigned long long>(used_copy.count), used_barrier_only.bytes / kMiB,
                  static_cast<unsigned long long>(used_barrier_only.count), first_use_recent.bytes / kMiB,
                  static_cast<unsigned long long>(first_use_recent.count));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "host_memory_written_use", detail);
    std::sort(unused.begin(), unused.end(), [](const Unused& a, const Unused& b) { return a.bytes > b.bytes; });
    int at = std::snprintf(detail, sizeof(detail), "largest never-used GPU-written textures (MiB WxH format flags):");
    for (size_t i = 0; i < unused.size() && i < 10 && at > 0 && at < static_cast<int>(sizeof(detail)) - 40; ++i) {
        at += std::snprintf(detail + at, sizeof(detail) - at, " %.0f %llux%u f%d 0x%x;", unused[i].bytes / kMiB,
                            static_cast<unsigned long long>(unused[i].width), unused[i].height, unused[i].format, unused[i].flags);
    }
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "host_memory_written_unused", detail);
    auto distinct = [](std::vector<uint64_t>& pages) {
        std::sort(pages.begin(), pages.end());
        return static_cast<unsigned long long>(std::unique(pages.begin(), pages.end()) - pages.begin());
    };
    const unsigned long long all_pages = distinct(buffer_pages), of_views = distinct(view_pages);
    std::snprintf(detail, sizeof(detail),
                  "buffers placed in title memory cover %llu distinct 64 KiB pages of title addresses (%.0f MiB); the ones made for views alone %llu (%.0f MiB)",
                  all_pages, all_pages * 65536.0 / kMiB, of_views, of_views * 65536.0 / kMiB);
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "host_memory_buffer_pages", detail);
    report_survey();
}

} // namespace

namespace {

bool survey_fits(uint64_t title_va, UINT element, bool* shifted) {
    // In a host buffer that starts on the 64 KiB page: the view starts a whole number of elements in.
    const bool fit = (title_va & 0xFFFF) % element == 0;
    // Or in one that starts some 16 KiB host pages earlier.
    *shifted = fit;
    for (uint64_t k = 1; !*shifted && k < 64; ++k) *shifted = ((title_va & 0x3FFF) + k * 16384) % element == 0;
    return fit;
}

} // namespace

void bx_xbox_survey_buffer_view(uint64_t title_va, UINT element, int kind) {
    ++g_survey.views[kind < 0 || kind > 3 ? 3 : kind];
    if (!element) return;
    bool shifted = false;
    const bool fit = survey_fits(title_va, element, &shifted);
    ++(fit ? g_survey.fits : shifted ? g_survey.fits_shifted : g_survey.misfits);
    std::lock_guard<std::mutex> guard(g_survey.lock);
    auto& entry = g_survey.by_element[element];
    ++entry.first;
    if (!fit) ++entry.second;
}

void bx_xbox_survey_resource_view(ID3D12Resource* host, UINT element, int kind) {
    uint64_t title_va = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i == SIZE_MAX || !g_shadows[i].buffer) return;
        title_va = g_shadows[i].title_va;
    }
    ++g_survey.of_resources;
    bx_xbox_survey_buffer_view(title_va, element, kind);
}

void bx_xbox_survey_cbv(uint64_t title_va, bool at_use) {
    ++(at_use ? g_survey.cbv_used : g_survey.cbv_made);
    if ((title_va & 255) == 0) ++(at_use ? g_survey.cbv_used_aligned : g_survey.cbv_made_aligned);
}

void bx_xbox_survey_remap(uint64_t page_va) {
    bool placed = false, view = false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for_candidates_locked(page_va, page_va + 65536, [&](size_t i) {
            const Shadow& s = g_shadows[i];
            if (s.buffer && !s.title_attributes && page_va < s.title_va + s.size && s.title_va < page_va + 65536) {
                (s.implicit ? view : placed) = true;
            }
            return placed;
        });
    }
    ++g_survey.remapped;
    if (placed) ++g_survey.remapped_under_placed;
    else if (view) ++g_survey.remapped_under_view;
}

void bx_xbox_note_resource_use(ID3D12Resource* host, unsigned how) {
    if (!host) return;
    bool lazy_written = false;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i == SIZE_MAX) return;
        Shadow& s = g_shadows[i];
        if (!s.used) s.first_use_ms = GetTickCount64();
        s.used |= static_cast<unsigned char>(how);
        constexpr UINT kWrites = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                                 D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        lazy_written = s.reserved && !s.buffer && (static_cast<UINT>(s.desc.Flags) & kWrites) != 0;
    }
    // A reserved GPU-written texture gets its memory at its first use (outside g_lock: the
    // mapping waits for this layer's queue). Returns at once when it already has memory.
    if (lazy_written) bx_xbox_texture_memory_for_write(host);
}

namespace {
/* Shared committed buffers released by the title, whose memory is freed later (bx_xbox_placed_forget). */
struct SharedFree {
    ID3D12Resource* host;   // referenced: released here, before the memory is freed
    uint64_t title_va;
    ULONGLONG attributes;
    uint64_t submission;
};
std::mutex g_shared_free_lock;
std::vector<SharedFree> g_shared_frees;
std::atomic<uint64_t> g_shared_freed{0};

void free_shared_committed() {
    const uint64_t now = g_submissions.load();
    std::vector<SharedFree> due;
    {
        std::lock_guard<std::mutex> guard(g_shared_free_lock);
        for (size_t i = 0; i < g_shared_frees.size();) {
            if (g_shared_frees[i].submission + kReleaseAfter <= now) {
                due.push_back(g_shared_frees[i]);
                g_shared_frees[i] = g_shared_frees.back();
                g_shared_frees.pop_back();
            } else {
                ++i;
            }
        }
    }
    for (const SharedFree& f : due) {
        f.host->Release();   // the host buffer goes first, then the memory it was
        XMemFree(reinterpret_cast<void*>(f.title_va), f.attributes);
        const uint64_t n = ++g_shared_freed;
        if (log_every() || (n & (n - 1)) == 0) {
            char detail[200];
            std::snprintf(detail, sizeof(detail),
                          "memory of a released shared committed buffer (title_va=0x%llx) freed after its host buffer, %llu "
                          "submissions later; total=%llu",
                          static_cast<unsigned long long>(f.title_va), static_cast<unsigned long long>(kReleaseAfter),
                          static_cast<unsigned long long>(n));
            bx_log_emit(BX_LOG_INFO, "d3d12_xs", "committed_unified_freed", detail);
        }
    }
}

std::mutex g_target_lock;
std::unordered_map<uint64_t, ID3D12Resource*> g_target_views;   // host descriptor -> the resource its view shows (not referenced)
} // namespace

void bx_xbox_note_target_view(uint64_t handle, ID3D12Resource* host) {
    std::lock_guard<std::mutex> guard(g_target_lock);
    g_target_views[handle] = host;
}

void bx_xbox_note_target_bound(uint64_t handle) {
    ID3D12Resource* host = nullptr;
    {
        std::lock_guard<std::mutex> guard(g_target_lock);
        auto it = g_target_views.find(handle);
        if (it != g_target_views.end()) host = it->second;
    }
    // The pointer is only looked up, never dereferenced: a released resource is no longer in the table.
    bx_xbox_note_resource_use(host, 1);
}

void bx_xbox_placed_note_submission() {
    ++g_submissions;
    free_shared_committed();
    release_unmapped_heaps();
    retire_freed_copies();
    sweep_implicit();
    report_host_memory();
}

void bx_xbox_placed_forget(IUnknown* host) {
    Shadow gone{};
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i != SIZE_MAX) {
            gone = g_shadows[i];
            remove_at_locked(i);
        }
    }
    {
        std::lock_guard<std::mutex> guard(g_texture_lock);
        auto upload = g_texture_uploads.find(host);
        if (upload != g_texture_uploads.end()) {
            retire_locked(upload->second);
            g_texture_uploads.erase(upload);
        }
    }
    release_texture_memory(host);
    if (gone.title_attributes && gone.unified) {
        // The host buffer is this memory: it is freed only once the host buffer is released and
        // kReleaseAfter submissions have passed, so neither this layer nor the host can still
        // touch it when xmem hands it out again (free_shared_committed).
        gone.host->AddRef();
        std::lock_guard<std::mutex> guard(g_shared_free_lock);
        g_shared_frees.push_back({gone.host, gone.title_va, gone.title_attributes, g_submissions.load()});
    } else if (gone.title_attributes) {
        XMemFree(reinterpret_cast<void*>(gone.title_va), gone.title_attributes);
    }
}

D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE bx_xbox_resource_get_gpu_virtual_address(void* self) {
    BX_D3D_TRACE("XboxResource", "GetGPUVirtualAddress");
    auto* host = bx_xbox_host<ID3D12Resource>(self);
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i != SIZE_MAX) return g_shadows[i].title_va;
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

// Every page is present: committed, or mapped by xmem and not touched yet (#754). Checking maps
// nothing, so registering a pool of 100,000 pages does not map them.
bool fully_mapped(uint64_t address, uint64_t size) {
    return bx_title_memory_present(address, size);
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

namespace {

uint64_t now_us() {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    const uint64_t ticks = static_cast<uint64_t>(t.QuadPart), hz = static_cast<uint64_t>(f.QuadPart);
    return hz ? ticks / hz * 1000000ull + ticks % hz * 1000000ull / hz : 0;
}

/* The bytes of a buffer copy that title memory and the host buffer both hold. */
uint64_t synced_width(const Shadow& s) { return s.size < s.desc.Width ? s.size : s.desc.Width; }

/* The page hashes of buffer copy `s` made from title memory now. g_lock held. */
std::vector<uint64_t>& record_page_hashes_locked(const Shadow& s) {
    const uint64_t width = synced_width(s);
    std::vector<uint64_t>& hashes = g_page_hashes[s.host];
    hashes.resize(static_cast<size_t>((width + kSyncPage - 1) / kSyncPage));
    const auto* title = reinterpret_cast<const uint8_t*>(s.title_va);
    for (size_t p = 0; p < hashes.size(); ++p) {
        const uint64_t at = p * kSyncPage;
        hashes[p] = page_hash(title + at, static_cast<size_t>(width - at < kSyncPage ? width - at : kSyncPage));
    }
    return hashes;
}

/*
 * Pages of buffer copy `s` in [begin, end): a page the CPU wrote since its hash was recorded goes
 * to the host whole; with `read_back`, every other page's part in the range comes back from the
 * host (a Map's read range). The hashes are recorded again. Returns the bytes sent to the host.
 * g_lock held.
 */
uint64_t sync_pages_locked(const Shadow& s, std::vector<uint64_t>& hashes, uint64_t begin, uint64_t end, bool read_back,
                           uint64_t* pages = nullptr) {
    const uint64_t width = synced_width(s);
    if (end > width) end = width;
    if (!s.buffer || s.unified || end <= begin) return 0;
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};
    const D3D12_RANGE read{static_cast<SIZE_T>(begin), static_cast<SIZE_T>(end)};
    if (FAILED(s.host->Map(0, read_back ? &read : &none, &mapped)) || !mapped) return 0;
    auto* host = static_cast<uint8_t*>(mapped);
    auto* title = reinterpret_cast<uint8_t*>(s.title_va);
    uint64_t to_host = 0, from_host = 0, lo_written = width, hi_written = 0;
    for (uint64_t p = begin / kSyncPage; p * kSyncPage < end && p < hashes.size(); ++p) {
        const uint64_t page_lo = p * kSyncPage, page_hi = page_lo + kSyncPage < width ? page_lo + kSyncPage : width;
        const size_t bytes = static_cast<size_t>(page_hi - page_lo);
        const uint64_t now = page_hash(title + page_lo, bytes);
        if (now != hashes[p]) {   // written by the CPU since: title memory wins
            std::memcpy(host + page_lo, title + page_lo, bytes);
            to_host += bytes;
            lo_written = page_lo < lo_written ? page_lo : lo_written;
            hi_written = page_hi > hi_written ? page_hi : hi_written;
            hashes[p] = now;
            if (pages) ++*pages;
        } else if (read_back) {
            // The hash is taken over what the page holds once the host's bytes are in, built in a
            // local copy first: a CPU write by another thread after the copy into title memory
            // then still differs from the recorded hash and is sent at the next sync.
            const uint64_t lo = begin > page_lo ? begin : page_lo, hi = end < page_hi ? end : page_hi;
            uint8_t page[kSyncPage];
            std::memcpy(page, title + page_lo, bytes);
            std::memcpy(page + (lo - page_lo), host + lo, static_cast<size_t>(hi - lo));
            hashes[p] = page_hash(page, bytes);
            std::memcpy(title + lo, host + lo, static_cast<size_t>(hi - lo));
            from_host += hi - lo;
        } else {
            g_sync_kept += bytes;
        }
    }
    const D3D12_RANGE written{static_cast<SIZE_T>(hi_written > lo_written ? lo_written : 0),
                              static_cast<SIZE_T>(hi_written > lo_written ? hi_written : 0)};
    s.host->Unmap(0, &written);
    if (from_host) bx_title_copy_count(BxTitleCopy::MapRead, from_host);
    return to_host;
}

} // namespace

/*
 * Map on a resource that has title-visible memory (placed at a title address, or committed with
 * XMemAlloc memory) returns that memory, as on the console, where CPU and GPU share it. Other
 * resources map their host resource. Writes through the title pointer reach the host resource
 * only where this layer copies them (buffers at creation; mapped buffers at every submission and
 * at Map and Unmap, by the pages the CPU changed; texture contents when a translated draw reads
 * them, bx_xbox_texture_contents). A buffer shared with the title (unified_memory.h) is the title's
 * memory and copies nothing.
 */
extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_resource_map(void* self, UINT subresource, const D3D12_RANGE* read, void** data) {
    BX_D3D_TRACE("XboxResource", "Map");
    auto* host = bx_xbox_host<ID3D12Resource>(self);
    uint64_t title_va = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const size_t i = find_host_locked(host);
        if (i != SIZE_MAX) {
            Shadow& s = g_shadows[i];
            title_va = s.title_va;
            // Make GPU results visible: refresh the read range of title memory from the host,
            // except pages the CPU wrote since they were last copied (those go to the host).
            const uint64_t begin = read ? read->Begin : 0, end = read ? read->End : s.size;
            if (s.buffer && !s.unified) {
                auto known = g_page_hashes.find(s.host);
                if (known != g_page_hashes.end()) {
                    const uint64_t sent = sync_pages_locked(s, known->second, begin, end, true);
                    if (sent) bx_title_copy_count(BxTitleCopy::MappedSync, sent);
                } else {
                    if (end > begin) copy_buffer(s, false, begin, end < s.size ? end : s.size, BxTitleCopy::MapRead);
                    record_page_hashes_locked(s);   // from now on only pages the CPU changes are copied
                }
            }
            ++s.mapped;
            g_mapped_hosts.insert(s.host);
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
        const size_t i = find_host_locked(host);
        if (i != SIZE_MAX) {
            Shadow& s = g_shadows[i];
            // Hand the CPU's writes to the host resource (a null range means all of it): the pages
            // of the range the CPU changed, or the whole range when nothing is recorded.
            const uint64_t begin = written ? written->Begin : 0, end = written ? written->End : s.size;
            if (s.buffer && !s.unified && end > begin) {
                auto known = g_page_hashes.find(s.host);
                if (known != g_page_hashes.end()) {
                    const uint64_t sent = sync_pages_locked(s, known->second, begin, end, false);
                    if (sent) bx_title_copy_count(BxTitleCopy::UnmapWrite, sent);
                } else {
                    copy_buffer(s, true, begin, end < s.size ? end : s.size, BxTitleCopy::UnmapWrite);
                }
            }
            if (s.mapped > 0) --s.mapped;
            if (!s.mapped) g_mapped_hosts.erase(s.host);
            return;
        }
    }
    host->Unmap(subresource, written);
}

/*
 * Before a submission, buffers the title keeps mapped (persistent maps) send the pages the CPU
 * wrote since they were last copied to their host resources, whatever the buffer's size (#782;
 * this used to copy every such buffer whole up to 16 MiB and never copy a larger one). A buffer
 * shared with the title (unified_memory.h) has no copy and is skipped. Logged as
 * `title_memory_sync`: buffers scanned, bytes scanned, pages and bytes sent, bytes left alone, the
 * largest buffer and the time spent, all since the start.
 */
void bx_xbox_sync_mapped_buffers() {
    uint64_t scanned = 0, sent = 0;
    size_t buffers = 0;
    const uint64_t started = now_us();
    {
        std::lock_guard<std::mutex> guard(g_lock);
        for (const void* h : g_mapped_hosts) {
            const size_t i = find_host_locked(h);
            if (i == SIZE_MAX) continue;
            const Shadow& s = g_shadows[i];
            if (!s.mapped || !s.buffer || s.unified) continue;   // a shared buffer is the title's memory: nothing to copy
            auto known = g_page_hashes.find(s.host);
            std::vector<uint64_t>& hashes = known != g_page_hashes.end() ? known->second : record_page_hashes_locked(s);
            const uint64_t width = synced_width(s);
            uint64_t pages = 0;
            sent += sync_pages_locked(s, hashes, 0, width, false, &pages);
            g_sync_pages += pages;
            scanned += width;
            ++buffers;
            uint64_t largest = g_sync_largest.load();
            while (width > largest && !g_sync_largest.compare_exchange_weak(largest, width)) {
            }
        }
    }
    if (!buffers) return;
    if (sent) bx_title_copy_count(BxTitleCopy::MappedSync, sent);
    g_sync_scanned += scanned;
    g_sync_copied += sent;
    g_sync_us += now_us() - started;
    uint64_t n = 0;
    if (!sampled(g_sync_events, &n)) return;
    char detail[320];
    std::snprintf(detail, sizeof(detail),
                  "mapped buffer copies synced by changed pages: syncs=%llu scanned_bytes=%llu sent_pages=%llu sent_bytes=%llu "
                  "kept_bytes=%llu largest=%llu us=%llu",
                  static_cast<unsigned long long>(n), static_cast<unsigned long long>(g_sync_scanned.load()),
                  static_cast<unsigned long long>(g_sync_pages.load()), static_cast<unsigned long long>(g_sync_copied.load()),
                  static_cast<unsigned long long>(g_sync_kept.load()), static_cast<unsigned long long>(g_sync_largest.load()),
                  static_cast<unsigned long long>(g_sync_us.load()));
    bx_log_emit(BX_LOG_INFO, "d3d12_xs", "title_memory_sync", detail);
}
