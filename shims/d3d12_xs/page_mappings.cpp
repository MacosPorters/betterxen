// Console GPU page mappings: ID3D12CommandQueue CopyPageMappingsX, ClearPageMappingsX and
// CopyPageMappingsBatchX (authorized GDK documentation; layouts and semantics derived from it).
//
// A page pool is title memory registered with RegisterPagePoolX; these calls make the 64 KiB (or,
// with D3D12XBOX_PAGE_MAPPING_FLAG_2MB_PAGES, 2 MiB) pages at a destination GPU address show pool
// pages. GPU addresses are title addresses in BetterXen and pool pages are xmem physical pages, so
// each destination page is mapped onto the pool page's physical page with
// XMemMapPhysicalPagesScatter; xmem reports the physical page behind a pool address. Range types:
// incrementing pool pages, one constant pool page, null pages (unmapped) and skipped pages (left as
// they are). The remapping happens when the call is made, not in queue order.
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstdio>
#include <vector>

#include "bx_log.h"
#include "bx_xmem_internal.h"
#include "xbox_facade.h"

namespace {

struct PageMappingRange {
    UINT RangeType;
    UINT StartPageIndexInPool;
    UINT PageCount;
};
struct PageMappingBatch {
    D3D12_GPU_VIRTUAL_ADDRESS DestinationAddress;
    UINT RangeCount;
    const PageMappingRange* pRanges;
};
static_assert(sizeof(PageMappingRange) == 12, "D3D12XBOX_PAGE_MAPPING_RANGE");
static_assert(sizeof(PageMappingBatch) == 24, "D3D12XBOX_PAGE_MAPPING_BATCH");

enum : UINT { kIncrementing = 0, kConstant = 1, kNullPages = 2, kSkip = 3 };
constexpr UINT kFlag2MbPages = 2;
constexpr uint64_t kSmallPage = 64 * 1024;

using ScatterFn = BOOL(WINAPI*)(PVOID*, ULONG_PTR, PULONG_PTR);
using QueryFn = int (*)(uint64_t, bx_xmem_region_info_t*);

struct Xmem {
    ScatterFn scatter = nullptr;
    QueryFn query = nullptr;
    Xmem() {
        if (HMODULE m = GetModuleHandleA("xmem.dll")) {
            scatter = reinterpret_cast<ScatterFn>(reinterpret_cast<void*>(GetProcAddress(m, "XMemMapPhysicalPagesScatter")));
            query = reinterpret_cast<QueryFn>(reinterpret_cast<void*>(GetProcAddress(m, "bx_xmem_query_region")));
        }
    }
};
const Xmem& xmem() {
    static const Xmem api;
    return api;
}

void log_mapping(const char* what, const char* detail) {
    static LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 64) bx_log_emit(BX_LOG_INFO, "d3d12_xs", what, detail);
}

void log_failure(const char* detail) {
    static LONG logged = 0;
    if (InterlockedIncrement(&logged) <= 32) bx_log_emit(BX_LOG_WARN, "d3d12_xs", "page_mapping_failed", detail);
}

// Collects destination slots and physical pages (0: unmap), then maps them in one scatter call.
class Mapper {
public:
    Mapper(uint64_t pool, UINT pool_pages, UINT flags)
        : pool_(pool), pool_pages_(pool_pages), page_(flags & kFlag2MbPages ? 32 * kSmallPage : kSmallPage) {}

    // One destination page `dst_page` (index from `dst`) showing pool page `pool_page`, or none.
    bool add(uint64_t dst, uint64_t dst_page, bool null_page, UINT pool_page) {
        for (uint64_t sub = 0; sub < page_ / kSmallPage; ++sub) {
            ULONG_PTR tag = 0;
            if (!null_page) {
                if (pool_page >= pool_pages_) return fail("pool page index past the pool", dst, pool_page);
                bx_xmem_region_info_t info{};
                const uint64_t src = pool_ + uint64_t(pool_page) * page_ + sub * kSmallPage;
                if (!xmem().query || !xmem().query(src, &info) || !info.physical_tag) {
                    return fail("pool address has no xmem physical page", dst, pool_page);
                }
                tag = static_cast<ULONG_PTR>(info.physical_tag);
            }
            slots_.push_back(reinterpret_cast<PVOID>(static_cast<uintptr_t>(dst + dst_page * page_ + sub * kSmallPage)));
            tags_.push_back(tag);
        }
        return true;
    }

    bool add_range(uint64_t dst, uint64_t& cursor, const PageMappingRange& range) {
        switch (range.RangeType) {
            case kSkip:
                cursor += range.PageCount;
                return true;
            case kIncrementing:
            case kConstant:
            case kNullPages:
                for (UINT i = 0; i < range.PageCount; ++i) {
                    const UINT pool_page = range.RangeType == kIncrementing ? range.StartPageIndexInPool + i
                                                                            : range.StartPageIndexInPool;
                    if (!add(dst, cursor + i, range.RangeType == kNullPages, pool_page)) return false;
                }
                cursor += range.PageCount;
                return true;
            default:
                return fail("unknown range type", dst, range.RangeType);
        }
    }

    HRESULT commit() {
        if (slots_.empty()) return S_OK;
        for (PVOID slot : slots_) bx_xbox_survey_remap(reinterpret_cast<uintptr_t>(slot));   // diagnostic
        if (!xmem().scatter) {
            log_failure("xmem.dll!XMemMapPhysicalPagesScatter not available");
            return E_NOTIMPL;
        }
        if (!xmem().scatter(slots_.data(), slots_.size(), tags_.data())) {
            char detail[160];
            std::snprintf(detail, sizeof(detail), "XMemMapPhysicalPagesScatter of %zu pages at %p failed error=%lu",
                          slots_.size(), slots_.front(), static_cast<unsigned long>(GetLastError()));
            log_failure(detail);
            return E_INVALIDARG;
        }
        return S_OK;
    }

    size_t pages() const { return slots_.size(); }

private:
    bool fail(const char* why, uint64_t dst, UINT value) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "%s (destination 0x%llx, value %u)", why,
                      static_cast<unsigned long long>(dst), value);
        log_failure(detail);
        return false;
    }

    uint64_t pool_;
    UINT pool_pages_;
    uint64_t page_;
    std::vector<PVOID> slots_;
    std::vector<ULONG_PTR> tags_;
};

HRESULT map_batches(UINT count, const PageMappingBatch* batches, uint64_t pool, UINT pool_pages, UINT flags,
                    const char* method) {
    if (count && !batches) return E_INVALIDARG;
    Mapper mapper(pool, pool_pages, flags);
    for (UINT b = 0; b < count; ++b) {
        if (batches[b].RangeCount && !batches[b].pRanges) return E_INVALIDARG;
        uint64_t cursor = 0;
        for (UINT r = 0; r < batches[b].RangeCount; ++r) {
            if (!mapper.add_range(batches[b].DestinationAddress, cursor, batches[b].pRanges[r])) return E_INVALIDARG;
        }
    }
    const HRESULT hr = mapper.commit();
    char detail[192];
    std::snprintf(detail, sizeof(detail), "%s batches=%u first_destination=0x%llx pool=0x%llx pool_pages=%u flags=0x%x pages=%zu hr=0x%08lx",
                  method, count, count ? static_cast<unsigned long long>(batches[0].DestinationAddress) : 0ull,
                  static_cast<unsigned long long>(pool), pool_pages, flags, mapper.pages(), static_cast<unsigned long>(hr));
    log_mapping("page_mappings", detail);
    return hr;
}

}  // namespace

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_queue_copy_page_mappings_batch_x(void*, UINT batch_count, const void* batches,
                                                                             D3D12_GPU_VIRTUAL_ADDRESS pool, UINT pool_pages,
                                                                             UINT flags) {
    BX_D3D_TRACE("XboxCommandQueue", "CopyPageMappingsBatchX");
    return map_batches(batch_count, static_cast<const PageMappingBatch*>(batches), pool, pool_pages, flags,
                       "CopyPageMappingsBatchX");
}

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_queue_copy_page_mappings_x(void*, D3D12_GPU_VIRTUAL_ADDRESS destination,
                                                                       UINT range_count, const void* ranges,
                                                                       D3D12_GPU_VIRTUAL_ADDRESS pool, UINT pool_pages,
                                                                       UINT flags) {
    BX_D3D_TRACE("XboxCommandQueue", "CopyPageMappingsX");
    const PageMappingBatch batch{destination, range_count, static_cast<const PageMappingRange*>(ranges)};
    return map_batches(1, &batch, pool, pool_pages, flags, "CopyPageMappingsX");
}

extern "C" HRESULT STDMETHODCALLTYPE bx_xbox_queue_clear_page_mappings_x(void*, D3D12_GPU_VIRTUAL_ADDRESS destination,
                                                                        UINT page_count, UINT flags) {
    BX_D3D_TRACE("XboxCommandQueue", "ClearPageMappingsX");
    const PageMappingRange range{kNullPages, 0, page_count};
    const PageMappingBatch batch{destination, 1, &range};
    return map_batches(1, &batch, 0, 0, flags, "ClearPageMappingsX");
}
