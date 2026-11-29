// Synthetic check for bx_xmem_try_charge_external / bx_xmem_release_charge_external
// (#550): an external charge counts against the same title cap as XMem's own
// allocations, shows up in the reported stats, and an over-release is refused.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "bx_xmem_internal.h"

extern "C" {
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemGetWorkingSetStatistics(DWORD, PVOID);
}

namespace {
// XMEM_WORKING_SET_TITLE, and the title fields of the 120-byte XMEM_WORKING_SET_STATISTICS on
// x64 (authorized GDK header): GameLimit, GameUsed and GameUsedPeak are SIZE_Ts at these offsets.
constexpr DWORD kXMemWorkingSetTitle = 0x20000001;

struct TitleUsage {
    uint64_t limit;
    uint64_t used;
    uint64_t peak;
};

bool title_usage(TitleUsage& usage) {
    alignas(8) unsigned char statistics[120]{};
    if (!XMemGetWorkingSetStatistics(kXMemWorkingSetTitle, statistics)) return false;
    std::memcpy(&usage.limit, statistics + 0x00, sizeof(usage.limit));
    std::memcpy(&usage.used, statistics + 0x08, sizeof(usage.used));
    std::memcpy(&usage.peak, statistics + 0x58, sizeof(usage.peak));
    return true;
}
} // namespace

#define CHECK(condition)                                                          \
    do {                                                                          \
        if (!(condition)) {                                                       \
            std::fprintf(stderr, "xmem_external:%d: %s (Win32 error %lu)\n",      \
                         __LINE__, #condition,                                    \
                         static_cast<unsigned long>(GetLastError()));             \
            return 1;                                                             \
        }                                                                         \
    } while (false)

int main() {
    SYSTEM_INFO sys{};
    GetSystemInfo(&sys);
    const SIZE_T page = sys.dwPageSize;

    TitleUsage stats{};
    CHECK(title_usage(stats));
    const uint64_t used = stats.used;
    CHECK(used < stats.limit);
    // Only bookkeeping is charged; nothing of this size is allocated on the host.
    const uint64_t headroom = stats.limit - used;

    // Graphics-first order: an external charge fills the cap...
    CHECK(bx_xmem_try_charge_external(headroom) == 1);
    CHECK(bx_xmem_try_charge_external(1) == 0);

    // ...is visible in the reported usage, and peak never exceeds it...
    CHECK(title_usage(stats));
    CHECK(stats.used == stats.limit);
    CHECK(stats.peak <= stats.limit);
    bx_xmem_stats_t internal{};
    bx_xmem_get_internal_stats(&internal);
    CHECK(internal.committed_virtual_bytes + internal.allocated_physical_bytes == stats.used);

    // ...and a later XMem commit is refused against the same cap.
    SetLastError(0);
    CHECK(!XMemVirtualAlloc(nullptr, page, MEM_COMMIT | MEM_RESERVE, 0x1 /* XMEM_CPU */, PAGE_READWRITE));
    CHECK(GetLastError() == ERROR_NOT_ENOUGH_MEMORY);

    // An over-release is refused and leaves the outstanding charge in place.
    bx_xmem_release_charge_external(headroom + 1);
    CHECK(bx_xmem_try_charge_external(1) == 0);
    CHECK(title_usage(stats));
    CHECK(stats.used == stats.limit);

    // Releasing the real charge admits the same XMem commit again.
    bx_xmem_release_charge_external(headroom);
    CHECK(title_usage(stats));
    CHECK(stats.used == used);
    void* block = XMemVirtualAlloc(nullptr, page, MEM_COMMIT | MEM_RESERVE, 0x1 /* XMEM_CPU */, PAGE_READWRITE);
    CHECK(block != nullptr);
    CHECK(VirtualFree(block, 0, MEM_RELEASE));

    std::printf("PASS: test_xmem_external_charge\n");
    return 0;
}
