/*
 * XMemGetWorkingSetStatistics(WorkingSetFlags, Statistics), as the authorized GDK header declares
 * it: a DWORD of XMEM_WORKING_SET_* flags, then a pointer to the statistics structure.
 *
 * The flag values and the structure layout below are written out from that header for x64
 * (SIZE_T is 8 bytes, UINT32 is 4, fields in declaration order with natural alignment), not taken
 * from xmem.dll. Fields are read at these literal byte offsets, so a shim that lays the structure
 * out differently, or writes past it, fails here.
 *
 * What xmem.dll reports (BetterXen's inference, recorded in shims/xmem/xmem.cpp):
 *   - GameLimit is the title memory cap, GameUsed everything the cap counts (XMem heap, virtual
 *     commits, physical pages, external charges), GameUsedPeak the highest GameUsed, and
 *     GameAllocatedPhysicalPageCount the 64 KiB physical pages allocated;
 *   - tools memory is unavailable (XMemIsToolsMemAvailable is FALSE), so the tools fields are 0;
 *   - the counters the host does not track (stack, GPU-optimal bandwidth, kernel pool,
 *     DirectStorage, frame-preserve buffer, page tables) and the reserved words are 0;
 *   - every field is written whichever flags are passed, and flags outside the five
 *     XMEM_WORKING_SET_* values are refused.
 */
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "bx_log.h"
#include "bx_xmem_internal.h"

extern "C" {
BOOL WINAPI XMemGetWorkingSetStatistics(DWORD, PVOID);
BOOL WINAPI XMemIsToolsMemAvailable();
PVOID WINAPI XMemAllocDefault(SIZE_T, uint64_t);
VOID WINAPI XMemFreeDefault(PVOID, uint64_t);
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR, PULONG_PTR);
}

namespace {

// XMEM_WORKING_SET_* flags.
constexpr DWORD kTitle = 0x20000001;
constexpr DWORD kTools = 0x20000002;
constexpr DWORD kStack = 0x20000004;
constexpr DWORD kKernelPool = 0x20000008;
constexpr DWORD kCpuPte = 0x20000010;
constexpr DWORD kAll = kTitle | kTools | kStack | kKernelPool | kCpuPte;

// XMEM_WORKING_SET_STATISTICS byte offsets on x64.
constexpr size_t kGameLimit = 0x00;                     // SIZE_T
constexpr size_t kGameUsed = 0x08;                      // SIZE_T
constexpr size_t kToolsLimit = 0x10;                    // SIZE_T
constexpr size_t kToolsUsed = 0x18;                     // SIZE_T
constexpr size_t kStackUsed = 0x20;                     // UINT32
constexpr size_t kGameAllocatedPhysicalPageCount = 0x24; // UINT32
constexpr size_t kGpuOptimalBandwidthLimit = 0x28;      // SIZE_T
constexpr size_t kGpuOptimalBandwidthUsed = 0x30;       // SIZE_T
constexpr size_t kToolsGpuOptimalBandwidthLimit = 0x38; // SIZE_T
constexpr size_t kToolsGpuOptimalBandwidthUsed = 0x40;  // SIZE_T
constexpr size_t kKernelPoolUsed = 0x48;                // UINT32
constexpr size_t kKernelPoolLimit = 0x4C;               // UINT32
constexpr size_t kDirectStorageUsed = 0x50;             // UINT32
constexpr size_t kFramePreserveBufferSize = 0x54;       // UINT32
constexpr size_t kGameUsedPeak = 0x58;                  // SIZE_T
constexpr size_t kGpuPageTableSize = 0x60;              // UINT32
constexpr size_t kCpuPageTableSize = 0x64;              // UINT32
constexpr size_t kReserved0 = 0x68;                     // SIZE_T reserved1[0]
constexpr size_t kReserved1 = 0x70;                     // SIZE_T reserved1[1]
constexpr size_t kStatisticsSize = 0x78;

// XMEM_CPU (XMemVirtualAlloc) and the physical page size, from the same documentation.
constexpr uint64_t kXMemCpu = 0x1;
constexpr uint64_t kPhysicalPage = 64 * 1024;

constexpr unsigned char kFill = 0xCC;
constexpr size_t kGuard = 32;

// The structure sits between two guard bands; the shim may write only the structure.
struct Probe {
    alignas(16) unsigned char bytes[kGuard + kStatisticsSize + kGuard];

    void fill() { std::memset(bytes, kFill, sizeof(bytes)); }
    void* statistics() { return bytes + kGuard; }
    uint64_t u64(size_t offset) const {
        uint64_t value;
        std::memcpy(&value, bytes + kGuard + offset, sizeof(value));
        return value;
    }
    uint32_t u32(size_t offset) const {
        uint32_t value;
        std::memcpy(&value, bytes + kGuard + offset, sizeof(value));
        return value;
    }
    bool guards_intact() const {
        for (size_t i = 0; i < kGuard; ++i) {
            if (bytes[i] != kFill || bytes[kGuard + kStatisticsSize + i] != kFill) return false;
        }
        return true;
    }
    bool untouched() const {
        for (unsigned char byte : bytes) {
            if (byte != kFill) return false;
        }
        return true;
    }
    // Fields xmem.dll does not account for are written as zero, whatever the flags.
    bool untracked_fields_zero() const {
        return u64(kToolsLimit) == 0 && u64(kToolsUsed) == 0 && u32(kStackUsed) == 0
            && u64(kGpuOptimalBandwidthLimit) == 0 && u64(kGpuOptimalBandwidthUsed) == 0
            && u64(kToolsGpuOptimalBandwidthLimit) == 0 && u64(kToolsGpuOptimalBandwidthUsed) == 0
            && u32(kKernelPoolUsed) == 0 && u32(kKernelPoolLimit) == 0 && u32(kDirectStorageUsed) == 0
            && u32(kFramePreserveBufferSize) == 0 && u32(kGpuPageTableSize) == 0
            && u32(kCpuPageTableSize) == 0 && u64(kReserved0) == 0 && u64(kReserved1) == 0;
    }
};

// A shim that reads the flags as an address writes through them. Report that as a failure
// instead of an unexplained crash; the handler acts only while the export is running.
volatile LONG g_in_call = 0;

LONG CALLBACK fault_in_call(EXCEPTION_POINTERS* info) {
    if (g_in_call && info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        std::fprintf(stderr, "FAIL: test_xmem_working_set: access violation inside "
                             "XMemGetWorkingSetStatistics (write=%llu address=0x%llx)\n",
                     static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[0]),
                     static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
        std::fflush(stderr);
        ExitProcess(1);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

BOOL get_statistics(DWORD flags, void* statistics) {
    InterlockedExchange(&g_in_call, 1);
    const BOOL ok = XMemGetWorkingSetStatistics(flags, statistics);
    InterlockedExchange(&g_in_call, 0);
    return ok;
}

} // namespace

#define CHECK(condition)                                                              \
    do {                                                                              \
        if (!(condition)) {                                                           \
            std::fprintf(stderr, "xmem working set:%d: %s (Win32 error %lu)\n",       \
                         __LINE__, #condition, static_cast<unsigned long>(GetLastError())); \
            return 1;                                                                 \
        }                                                                             \
    } while (false)

int main() {
    CHECK(AddVectoredExceptionHandler(1, fault_in_call) != nullptr);
    SYSTEM_INFO sys{};
    GetSystemInfo(&sys);
    const SIZE_T page = sys.dwPageSize;
    const auto* config = bx_get_runtime_config();
    CHECK(config && config->title_memory_limit_bytes != 0);
    const uint64_t limit = config->title_memory_limit_bytes;

    Probe probe{};

    // The shape a tools-memory path uses: tools and kernel pool, no title bit.
    probe.fill();
    SetLastError(0);
    CHECK(get_statistics(kTools | kKernelPool, probe.statistics()));
    CHECK(probe.guards_intact());
    CHECK(probe.untracked_fields_zero());
    CHECK(!XMemIsToolsMemAvailable());
    CHECK(probe.u64(kGameLimit) == limit);

    // Title usage at start.
    probe.fill();
    CHECK(get_statistics(kTitle, probe.statistics()));
    CHECK(probe.guards_intact());
    CHECK(probe.untracked_fields_zero());
    CHECK(probe.u64(kGameLimit) == limit);
    const uint64_t used0 = probe.u64(kGameUsed);
    const uint32_t pages0 = probe.u32(kGameAllocatedPhysicalPageCount);
    const uint64_t peak0 = probe.u64(kGameUsedPeak);
    CHECK(used0 < limit && peak0 >= used0);
    CHECK(uint64_t{pages0} * kPhysicalPage <= used0);

    // Every kind of charge counts in GameUsed: XMem heap, a virtual commit, two physical
    // pages and an external charge made on behalf of another DLL.
    void* heap = XMemAllocDefault(4096, 0);
    CHECK(heap != nullptr);
    void* block = XMemVirtualAlloc(nullptr, 3 * page, MEM_COMMIT | MEM_RESERVE, kXMemCpu, PAGE_READWRITE);
    CHECK(block != nullptr);
    ULONG_PTR count = 2;
    ULONG_PTR physical[2]{};
    CHECK(XMemAllocatePhysicalPages(0, &count, physical) && count == 2);
    constexpr uint64_t external = 1 << 20;
    CHECK(bx_xmem_try_charge_external(external) == 1);
    const uint64_t expected_used = used0 + 4096 + 3 * page + 2 * kPhysicalPage + external;

    probe.fill();
    CHECK(get_statistics(kTitle, probe.statistics()));
    CHECK(probe.guards_intact());
    CHECK(probe.untracked_fields_zero());
    CHECK(probe.u64(kGameLimit) == limit);
    CHECK(probe.u64(kGameUsed) == expected_used);
    CHECK(probe.u32(kGameAllocatedPhysicalPageCount) == pages0 + 2);
    const uint64_t peak1 = probe.u64(kGameUsedPeak);
    CHECK(peak1 >= expected_used && peak1 >= peak0);

    // XMEM_WORKING_SET_ALL reports the same title figures.
    probe.fill();
    CHECK(get_statistics(kAll, probe.statistics()));
    CHECK(probe.guards_intact());
    CHECK(probe.untracked_fields_zero());
    CHECK(probe.u64(kGameUsed) == expected_used);
    CHECK(probe.u32(kGameAllocatedPhysicalPageCount) == pages0 + 2);

    // Releasing everything returns GameUsed to where it started; the peak stays.
    bx_xmem_release_charge_external(external);
    CHECK(XMemFreePhysicalPages(2, physical));
    CHECK(VirtualFree(block, 0, MEM_RELEASE));
    XMemFreeDefault(heap, 0);
    probe.fill();
    CHECK(get_statistics(kTitle, probe.statistics()));
    CHECK(probe.guards_intact());
    CHECK(probe.u64(kGameUsed) == used0);
    CHECK(probe.u32(kGameAllocatedPhysicalPageCount) == pages0);
    CHECK(probe.u64(kGameUsedPeak) == peak1);

    // A NULL structure, or flags outside the five XMEM_WORKING_SET_* values, is refused and
    // nothing is written.
    SetLastError(0);
    CHECK(!get_statistics(kTitle, nullptr));
    CHECK(GetLastError() == ERROR_INVALID_PARAMETER);
    const DWORD bad_flags[] = {0, 0x1, 0x20000000, 0x20000020, kTitle | 0x100};
    for (DWORD flags : bad_flags) {
        probe.fill();
        SetLastError(0);
        CHECK(!get_statistics(flags, probe.statistics()));
        CHECK(GetLastError() == ERROR_INVALID_PARAMETER);
        CHECK(probe.untouched());
    }

    std::printf("PASS: test_xmem_working_set\n");
    return 0;
}
