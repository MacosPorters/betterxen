#include <windows.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "bx_log.h"
#include "bx_xmem_internal.h"
#include "xmem_accounting.h"

namespace {
constexpr SIZE_T heap_alignment = 64;

struct VirtualCommit {
    uintptr_t begin;
    uintptr_t end;
    PVOID allocation_base;
};

// The shim build disables exceptions. Grow the table before committing pages
// so a bookkeeping allocation failure leaves the Win32 allocation untouched.
struct CommitTable {
    VirtualCommit* entries = nullptr;
    size_t count = 0;
    size_t capacity = 0;

    CommitTable() = default;
    CommitTable(const CommitTable&) = delete;
    CommitTable& operator=(const CommitTable&) = delete;
    ~CommitTable() { std::free(entries); }

    VirtualCommit* begin() const { return entries; }
    VirtualCommit* end() const { return count ? entries + count : entries; }

    bool append(VirtualCommit commit) {
        if (count == capacity) {
            const size_t max_entries = std::numeric_limits<size_t>::max() / sizeof(commit);
            if (capacity > max_entries / 2) return false;
            const size_t next_capacity = capacity ? capacity * 2 : 8;
            auto* next = static_cast<VirtualCommit*>(
                std::realloc(entries, next_capacity * sizeof(commit)));
            if (!next) return false;
            entries = next;
            capacity = next_capacity;
        }
        entries[count++] = commit;
        return true;
    }

    void swap(CommitTable& other) {
        std::swap(entries, other.entries);
        std::swap(count, other.count);
        std::swap(capacity, other.capacity);
    }
};

std::mutex usage_lock;
CommitTable virtual_commits;
uint64_t heap_bytes = 0;
uint64_t virtual_bytes = 0;
uint64_t physical_bytes = 0;
/* Bytes admitted through bx_xmem_try_charge_external() on behalf of other
 * DLLs (e.g. d3d12_xs private host heaps). Counted in can_commit so both
 * allocation orders (graphics-first or xmem-first) obey one title cap. */
uint64_t external_bytes = 0;
uint64_t peak_bytes = 0;

uint64_t title_limit() {
    const auto* config = bx_get_runtime_config();
    return config ? config->title_memory_limit_bytes : (8ULL << 30);
}

bool can_commit(uint64_t bytes) {
    const uint64_t limit = title_limit();
    const uint64_t used = heap_bytes + virtual_bytes + physical_bytes + external_bytes;
    return used <= limit && bytes <= limit - used;
}

void update_peak() {
    peak_bytes = std::max(peak_bytes, heap_bytes + virtual_bytes + physical_bytes + external_bytes);
}

// The accounting as the internal ABI reports it. The caller holds usage_lock.
bx_xmem_stats_t stats_locked() {
    return {title_limit(), heap_bytes + virtual_bytes + external_bytes, physical_bytes, peak_bytes};
}

// XMEM_WORKING_SET_STATISTICS as the authorized GDK header lays it out for x64: SIZE_T fields
// are 8 bytes and UINT32 fields 4, in declaration order with natural alignment.
struct WorkingSetStatistics {
    uint64_t game_limit;
    uint64_t game_used;
    uint64_t tools_limit;
    uint64_t tools_used;
    uint32_t stack_used;
    uint32_t game_allocated_physical_page_count;
    uint64_t gpu_optimal_bandwidth_limit;
    uint64_t gpu_optimal_bandwidth_used;
    uint64_t tools_gpu_optimal_bandwidth_limit;
    uint64_t tools_gpu_optimal_bandwidth_used;
    uint32_t kernel_pool_used;
    uint32_t kernel_pool_limit;
    uint32_t direct_storage_used;
    uint32_t frame_preserve_buffer_size;
    uint64_t game_used_peak;
    uint32_t gpu_page_table_size;
    uint32_t cpu_page_table_size;
    uint64_t reserved[2];
};
static_assert(offsetof(WorkingSetStatistics, stack_used) == 0x20);
static_assert(offsetof(WorkingSetStatistics, gpu_optimal_bandwidth_limit) == 0x28);
static_assert(offsetof(WorkingSetStatistics, kernel_pool_used) == 0x48);
static_assert(offsetof(WorkingSetStatistics, game_used_peak) == 0x58);
static_assert(offsetof(WorkingSetStatistics, reserved) == 0x68);
static_assert(sizeof(WorkingSetStatistics) == 0x78);

// XMEM_WORKING_SET_TITLE, _TOOLS, _STACK, _KERNEL_POOL and _CPU_PTE are 0x20000001, 0x20000002,
// 0x20000004, 0x20000008 and 0x20000010: a shared 0x20000000 bit and one bit per category.
constexpr DWORD working_set_marker = 0x20000000;
constexpr DWORD working_set_categories = 0x1F;

bool valid_working_set_flags(DWORD flags) {
    return (flags & working_set_marker) && (flags & working_set_categories)
        && !(flags & ~(working_set_marker | working_set_categories));
}

// Physical pages are always 64 KiB (physical_pages.cpp).
constexpr uint64_t physical_page_bytes = 64 * 1024;

uintptr_t region_end(const MEMORY_BASIC_INFORMATION& region) {
    return reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
}

// The export table has no XMemVirtualFree. Reconcile tracked ranges with
// Win32 when the guest releases or decommits pages using VirtualFree.
bool refresh_virtual_commits() {
    CommitTable live;
    uint64_t bytes = 0;
    for (const auto& commit : virtual_commits) {
        uintptr_t cursor = commit.begin;
        while (cursor < commit.end) {
            MEMORY_BASIC_INFORMATION region{};
            if (!VirtualQuery(reinterpret_cast<PVOID>(cursor), &region, sizeof(region))) {
                break;
            }
            const uintptr_t end = std::min(commit.end, region_end(region));
            if (end <= cursor) break;
            if (region.State == MEM_COMMIT && region.AllocationBase == commit.allocation_base) {
                if (!live.append({cursor, end, commit.allocation_base})) return false;
                bytes += end - cursor;
            }
            cursor = end;
        }
    }
    virtual_commits.swap(live);
    virtual_bytes = bytes;
    return true;
}

// XMEM_SET_ALLOCATION_HOOKS (xmem.h, authorized GDK documentation): the title exports
// `__XMemAllocationHooks__ = { AllocRoutine, FreeRoutine }`, and XMemAlloc / XMemFree call those
// routines instead of the default allocator. A hook usually handles the allocations it cares
// about and passes the rest to XMemAllocDefault / XMemFreeDefault.
struct AllocationHooks {
    PVOID (WINAPI* alloc)(SIZE_T size, ULONGLONG attributes);
    VOID (WINAPI* free)(PVOID address, ULONGLONG attributes);
};

const AllocationHooks& title_hooks() {
    static const AllocationHooks hooks = [] {
        AllocationHooks found{};
        const auto* exported = reinterpret_cast<const AllocationHooks*>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(nullptr), "__XMemAllocationHooks__")));
        if (exported) found = *exported;
        if (found.alloc || found.free) {
            char detail[96];
            std::snprintf(detail, sizeof(detail), "alloc=%d free=%d", found.alloc ? 1 : 0, found.free ? 1 : 0);
            bx_log_emit(BX_LOG_INFO, "xmem", "allocation_hooks", detail);
        }
        return found;
    }();
    return hooks;
}

SIZE_T page_size() {
    static const SIZE_T size = [] {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        return info.dwPageSize;
    }();
    return size;
}
} // namespace

extern "C" {

PVOID WINAPI XMemAllocDefault(SIZE_T size, uint64_t /*attributes*/) {
    if (size == 0) size = 16;
    if (size > std::numeric_limits<SIZE_T>::max() - heap_alignment) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    std::lock_guard guard(usage_lock);
    if (!can_commit(size) && (!refresh_virtual_commits() || !can_commit(size))) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    auto* allocation = static_cast<unsigned char*>(_aligned_malloc(size + heap_alignment, heap_alignment));
    if (!allocation) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    std::memcpy(allocation, &size, sizeof(size));
    heap_bytes += size;
    update_peak();
    return allocation + heap_alignment;
}

VOID WINAPI XMemFreeDefault(PVOID address, uint64_t /*attributes*/) {
    if (!address) return;
    auto* allocation = static_cast<unsigned char*>(address) - heap_alignment;
    SIZE_T size;
    std::memcpy(&size, allocation, sizeof(size));

    std::lock_guard guard(usage_lock);
    _aligned_free(allocation);
    heap_bytes -= size;
}

PVOID WINAPI XMemAlloc(SIZE_T size, uint64_t attributes) {
    if (const auto alloc = title_hooks().alloc) return alloc(size, attributes);
    return XMemAllocDefault(size, attributes);
}

VOID WINAPI XMemFree(PVOID address, uint64_t attributes) {
    if (const auto free_routine = title_hooks().free) {
        free_routine(address, attributes);
        return;
    }
    XMemFreeDefault(address, attributes);
}

/*
 * XMemVirtualAlloc(BaseAddress, Size, AllocationType, XMemFlags, PageProtection), as the
 * authorized GDK documentation gives it. AllocationType may carry MEM_64K_PAGES (0x20400000) or
 * MEM_2MB_PAGES (0x20000000). An XMEM_MAPPABLE (0x20) reservation is a placeholder for
 * XMemMapPhysicalPages. The other XMemFlags (CPU, graphics, address-width limits) select
 * console memory types the host does not distinguish, so plain reservations and commits
 * ignore them.
 */
PVOID WINAPI XMemVirtualAlloc(PVOID address, SIZE_T size, DWORD alloc_type, uint64_t xmem_flags,
                              DWORD protect) {
    constexpr DWORD mem_64k_pages = 0x20400000;
    constexpr DWORD mem_2mb_pages = 0x20000000;
    constexpr DWORD mem_reserve_placeholder = 0x00040000;
    constexpr DWORD mem_replace_placeholder = 0x00004000;
    constexpr uint64_t xmem_mappable = 0x20;
    constexpr uint64_t xmem_graphics_32bit_address = 0x7;
    // PAGE_GRAPHICS_* bits (0x800 and up) set the GPU view, which the host does not have; the
    // CPU protection is the low byte.
    const DWORD cpu_protect = protect & 0xFF;
    const uintptr_t highest = (xmem_flags & xmem_graphics_32bit_address) == xmem_graphics_32bit_address
        ? 0xFFFFFFFFull : 0;
    if (xmem_flags & xmem_mappable) {
        const SIZE_T mappable_page = (alloc_type & mem_64k_pages) == mem_64k_pages ? 64 * 1024
            : (alloc_type & mem_2mb_pages) ? 2 * 1024 * 1024 : 0;
        if (!mappable_page || !(alloc_type & MEM_RESERVE) || (alloc_type & MEM_COMMIT)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        return bx_xmem::reserve_mappable(address, size, mappable_page, cpu_protect,
                                         (alloc_type & mem_replace_placeholder) != 0, highest);
    }
    // A GPU-only reservation of 64 KiB or 2 MiB pages (no CPU access, a PAGE_GRAPHICS_* bit set) is
    // a GPU address window the title fills with CopyPageMappingsX / CopyPageMappingsBatchX. It is
    // reserved as a mappable placeholder so the page-pool pages can be mapped into it; the views
    // are CPU readable and writable, since BetterXen works the GPU side through CPU addresses.
    const bool large_pages = (alloc_type & mem_64k_pages) == mem_64k_pages || (alloc_type & mem_2mb_pages);
    if (large_pages && (alloc_type & MEM_RESERVE) && !(alloc_type & (MEM_COMMIT | mem_replace_placeholder)) &&
        cpu_protect == PAGE_NOACCESS && (protect & ~0xFFu) != 0) {
        const SIZE_T window_page = (alloc_type & mem_64k_pages) == mem_64k_pages ? 64 * 1024 : 2 * 1024 * 1024;
        PVOID window = bx_xmem::reserve_mappable(address, size, window_page, PAGE_READWRITE, false, highest);
        char detail[200];
        std::snprintf(detail, sizeof(detail), "GPU window %p size=0x%llx page=0x%llx flags=0x%llx protect=0x%lx -> %p",
                      address, static_cast<unsigned long long>(size), static_cast<unsigned long long>(window_page),
                      static_cast<unsigned long long>(xmem_flags), static_cast<unsigned long>(protect), window);
        bx_log_emit(window ? BX_LOG_INFO : BX_LOG_WARN, "xmem", "gpu_window", detail);
        return window;
    }
    if (alloc_type & mem_reserve_placeholder) {
        if ((alloc_type & (MEM_COMMIT | mem_replace_placeholder)) || !(alloc_type & MEM_RESERVE)) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return nullptr;
        }
        return bx_xmem::reserve_placeholder(address, size, highest);
    }
    if (alloc_type & mem_replace_placeholder) {
        // Committing over a title-managed placeholder is not implemented (no caller seen yet).
        BX_STUB_LOG("xmem.dll", "XMemVirtualAlloc(MEM_REPLACE_PLACEHOLDER)");
        SetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    /* Strip console-only high bits before forwarding to standard Win32 VirtualAlloc. */
    DWORD win_alloc = alloc_type & (MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN);
    if (win_alloc == 0) win_alloc = MEM_COMMIT | MEM_RESERVE;
    const DWORD win_prot = protect & (0xFFu | PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE);
    /* MEM_RESET combined with MEM_COMMIT is rejected by Win32 VirtualAlloc, so returning
     * early here cannot commit pages outside the working-set budget. */
    if (!(win_alloc & MEM_COMMIT) || (win_alloc & MEM_RESET)) {
        PVOID result = VirtualAlloc(address, size, win_alloc, win_prot);
        if (size >= (SIZE_T{256} << 20)) {
            char detail[200];
            std::snprintf(detail, sizeof(detail), "reserve %p size=0x%llx type=0x%lx flags=0x%llx protect=0x%lx -> %p",
                          address, static_cast<unsigned long long>(size), static_cast<unsigned long>(alloc_type),
                          static_cast<unsigned long long>(xmem_flags), static_cast<unsigned long>(protect), result);
            bx_log_emit(BX_LOG_INFO, "xmem", "large_reservation", detail);
        }
        return result;
    }

    const uintptr_t requested = reinterpret_cast<uintptr_t>(address);
    const SIZE_T page = page_size();
    // Explicit reservations round down to allocation granularity.
    SIZE_T alignment = page;
    if (win_alloc & MEM_RESERVE) {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        alignment = info.dwAllocationGranularity;
    }
    const uintptr_t begin = requested - requested % alignment;
    constexpr uintptr_t max_address = std::numeric_limits<uintptr_t>::max();
    if (!size || requested > max_address - (page - 1)
        || size > max_address - requested - (page - 1)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uintptr_t end = (requested + size + page - 1) & ~(page - 1);

    std::lock_guard guard(usage_lock);
    if (!refresh_virtual_commits()) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    CommitTable next;
    for (const auto& commit : virtual_commits) {
        if (!next.append(commit)) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
    }

    uint64_t charge = end - begin;
    uintptr_t cursor = begin;
    if (address && !(win_alloc & MEM_RESERVE)) {
        for (const auto& commit : virtual_commits) {
            if (commit.end <= cursor) continue;
            if (commit.begin >= end) break;
            if (cursor < commit.begin && !next.append({cursor, commit.begin, nullptr})) {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return nullptr;
            }
            const uintptr_t overlap_end = std::min(end, commit.end);
            charge -= overlap_end - std::max(cursor, commit.begin);
            cursor = overlap_end;
        }
    }
    if ((cursor < end && !next.append({cursor, end, nullptr})) || !can_commit(charge)) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }

    PVOID allocation = VirtualAlloc(address, size, win_alloc, win_prot);
    if (!allocation || next.count == virtual_commits.count) return allocation;

    MEMORY_BASIC_INFORMATION region{};
    // A successful commit establishes a region containing the returned address.
    VirtualQuery(allocation, &region, sizeof(region));
    const uintptr_t relocation = address ? 0 : reinterpret_cast<uintptr_t>(allocation);
    for (size_t i = virtual_commits.count; i < next.count; ++i) {
        next.entries[i].begin += relocation;
        next.entries[i].end += relocation;
        next.entries[i].allocation_base = region.AllocationBase;
    }
    std::sort(next.begin(), next.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.begin < rhs.begin;
    });
    virtual_commits.swap(next);
    virtual_bytes += charge;
    update_peak();
    return allocation;
}

SIZE_T WINAPI XMemVirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION buf, SIZE_T len) {
    return VirtualQuery(address, buf, len);
}

BOOL WINAPI XMemTransferMemory(PVOID dst, LPCVOID src, SIZE_T bytes, uint64_t /*flags*/) {
    if (bytes == 0) return TRUE;
    if (!dst || !src) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    std::memmove(dst, src, bytes);
    return TRUE;
}

/*
 * XMemGetWorkingSetStatistics(WorkingSetFlags, Statistics), as the authorized GDK header declares
 * it. The whole structure is written, whichever categories the flags select, from xmem's own
 * accounting:
 *   - GameLimit: the title memory cap.
 *   - GameUsed: everything the cap counts (XMem heap, virtual commits, physical pages and
 *     external charges); GameUsedPeak is its highest value so far.
 *   - GameAllocatedPhysicalPageCount: the 64 KiB physical pages allocated.
 *   - Tools fields: 0, since tools memory is unavailable (XMemIsToolsMemAvailable).
 *   - Every other field: 0. The host has no console kernel pool, GPU or CPU page tables,
 *     frame-preserve buffer or separate GPU-optimal memory, and xmem does not count thread
 *     stacks or DirectStorage buffers.
 * A NULL Statistics, or flags outside the five XMEM_WORKING_SET_* values, is refused.
 */
BOOL WINAPI XMemGetWorkingSetStatistics(DWORD flags, PVOID statistics) {
    if (!statistics || !valid_working_set_flags(flags)) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "refused flags=0x%lx statistics=%p",
                      static_cast<unsigned long>(flags), statistics);
        bx_log_emit(BX_LOG_WARN, "xmem", "working_set_statistics", detail);
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    bx_xmem_stats_t stats;
    {
        std::lock_guard guard(usage_lock);
        if (!refresh_virtual_commits()) {
            bx_log_emit(BX_LOG_ERROR, "xmem", "working_set_statistics",
                        "refresh_virtual_commits failed; statistics not reported");
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return FALSE;
        }
        stats = stats_locked();
    }
    WorkingSetStatistics out{};
    out.game_limit = stats.title_limit_bytes;
    out.game_used = stats.committed_virtual_bytes + stats.allocated_physical_bytes;
    out.game_used_peak = stats.peak_committed_bytes;
    out.game_allocated_physical_page_count = static_cast<uint32_t>(std::min<uint64_t>(
        stats.allocated_physical_bytes / physical_page_bytes, std::numeric_limits<uint32_t>::max()));
    std::memcpy(statistics, &out, sizeof(out));
    return TRUE;
}

BOOL WINAPI XMemIsToolsMemAvailable(void) {
    return FALSE;
}

void bx_xmem_get_internal_stats(bx_xmem_stats_t* out_stats) {
    if (!out_stats) return;
    std::lock_guard guard(usage_lock);
    // The internal ABI has no error return. If refreshing runs out of bookkeeping memory, the
    // tracked commits are left as they were and the most recent snapshot is reported.
    (void)refresh_virtual_commits();
    *out_stats = stats_locked();
}

int bx_xmem_try_charge_external(uint64_t bytes) {
    std::lock_guard guard(usage_lock);
    if (!can_commit(bytes)) {
        if (!refresh_virtual_commits()) {
            // Bookkeeping ran out of memory: not a budget decision, so say so.
            bx_log_emit(BX_LOG_ERROR, "xmem", "external_charge",
                        "refresh_virtual_commits failed; charge refused without a budget check");
            return 0;
        }
        if (!can_commit(bytes)) {
            return 0;
        }
    }
    external_bytes += bytes;
    update_peak();
    return 1;
}

void bx_xmem_release_charge_external(uint64_t bytes) {
    std::lock_guard guard(usage_lock);
    if (bytes > external_bytes) {
        // Refuse: zeroing would also drop other owners' outstanding charges.
        bx_log_emit(BX_LOG_ERROR, "xmem", "external_charge",
                    "release exceeds outstanding external charge; counter left unchanged");
        return;
    }
    external_bytes -= bytes;
}

} // extern "C"

namespace bx_xmem {

bool try_reserve_physical(uint64_t bytes) {
    std::lock_guard guard(usage_lock);
    if (!can_commit(bytes) && (!refresh_virtual_commits() || !can_commit(bytes))) {
        return false;
    }
    physical_bytes += bytes;
    update_peak();
    return true;
}

void release_physical(uint64_t bytes) {
    std::lock_guard guard(usage_lock);
    physical_bytes = physical_bytes >= bytes ? physical_bytes - bytes : 0;
}

} // namespace bx_xmem
