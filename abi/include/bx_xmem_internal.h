#ifndef BETTERXEN_BX_XMEM_INTERNAL_H
#define BETTERXEN_BX_XMEM_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Internal cross-DLL contract between Track B (xmem.dll) and Track C (d3d12_xs.dll).
 * Allows d3d12_xs placed-resource and virtual-memory translation to query allocations
 * created through XMemVirtualAlloc / XMemAllocatePhysicalPages / XMemMapPhysicalPages.
 */

typedef struct bx_xmem_region_info {
    uint64_t base_va;
    uint64_t size_bytes;
    uint64_t page_size_bytes;
    uint32_t protect_flags;
    uint32_t mem_type_flags;
    uint64_t physical_tag;
} bx_xmem_region_info_t;

typedef struct bx_xmem_stats {
    uint64_t title_limit_bytes;
    uint64_t committed_virtual_bytes;
    uint64_t allocated_physical_bytes;
    uint64_t peak_committed_bytes;
} bx_xmem_stats_t;

/* Query the XMem region covering `va`. Returns 1 if tracked, 0 otherwise. */
int bx_xmem_query_region(uint64_t va, bx_xmem_region_info_t* out_info);

/* Snapshot current XMem usage against the active Lockhart/Anaconda cap.
 * committed_virtual_bytes includes bytes admitted through
 * bx_xmem_try_charge_external(), so committed + physical is everything the
 * cap counts and peak_committed_bytes never exceeds what was reported. */
void bx_xmem_get_internal_stats(bx_xmem_stats_t* out_stats);

/* Admit `bytes` against the combined title cap, counting every owner.
 * Returns 1 on success, 0 when the cap would be exceeded or xmem's own
 * bookkeeping could not be refreshed (logged as external_charge). On success the
 * caller owns the charge and must release it exactly once with
 * bx_xmem_release_charge_external(). Never silently succeeds on failure. */
int bx_xmem_try_charge_external(uint64_t bytes);

/* Release a charge previously admitted by bx_xmem_try_charge_external().
 * Releasing more than is outstanding is refused: the counter is left
 * unchanged and an external_charge error is logged. */
void bx_xmem_release_charge_external(uint64_t bytes);

/* The remap guard protects BetterXen reads and writes to title memory while
 * XMemMapPhysicalPages, XMemMapPhysicalPagesScatter or XMemFreePhysicalPages
 * replaces mapped views. Those operations wait for active guards and block
 * new guards until the remap completes.
 *
 * Pair each enter with one leave on the same thread. Keep the guard short,
 * avoid nesting it, and release it before calling an XMem function.
 * Consumers that resolve the helpers dynamically must resolve both or
 * call neither. */
void bx_xmem_remap_guard_enter(void);
void bx_xmem_remap_guard_leave(void);

/* Mapping changes (unified title memory, #817). A consumer that holds host objects over title
 * memory (d3d12_xs wraps a range of it in a host buffer where the host allows) must drop the ones
 * that overlap a range whose memory changes. xmem calls the listener with [begin, end) after
 * XMemMapPhysicalPages or XMemMapPhysicalPagesScatter has mapped, replaced or unmapped pages
 * there and after XMemFreePhysicalPages has unmapped freed pages, and before XMemFree releases
 * memory there. Memory a title releases itself with VirtualFree is not seen.
 *
 * One listener at a time; NULL removes it. It is called on the thread that changes the mapping,
 * for the page calls while xmem's remap lock is held exclusively (so no remap guard is held by
 * anyone else at that moment). It must not call an XMem function or the remap guard, and should
 * only record what it was told. */
typedef void (*bx_xmem_mapping_listener_t)(uint64_t begin, uint64_t end);
void bx_xmem_set_mapping_listener(bx_xmem_mapping_listener_t listener);

/* Maps every page slot of [va, va + size) that XMemMapPhysicalPages has recorded and that has not
 * been touched yet (#754), so that a system call or a host can use the whole range as committed
 * memory. Returns the number of slots it mapped. Hold the remap guard around this call and the
 * use that follows it. */
uint64_t bx_xmem_map_range(uint64_t va, uint64_t size);

#ifdef __cplusplus
}
#endif

#endif /* BETTERXEN_BX_XMEM_INTERNAL_H */
