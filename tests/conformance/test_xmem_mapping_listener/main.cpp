/*
 * Conformance test: xmem's mapping listener and bx_xmem_map_range (bx_xmem_internal.h, #817).
 *
 * Contract (the header): the listener is called with the range whose memory changes: after
 * XMemMapPhysicalPages or XMemMapPhysicalPagesScatter mapped, replaced or unmapped pages there,
 * after XMemFreePhysicalPages unmapped freed pages, and before XMemFree releases memory there.
 * bx_xmem_map_range maps the page slots of a range that are recorded and not yet touched and
 * returns how many it mapped. NULL removes the listener.
 *
 * Expected ranges are the arguments this test passes; the listener only records what it is told.
 */
#include <windows.h>

#include <cstdint>
#include <cstdio>

#include "bx_xmem_internal.h"

extern "C" {
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemMapPhysicalPages(PVOID, ULONG_PTR, PULONG_PTR);
BOOL WINAPI XMemMapPhysicalPagesScatter(PVOID*, ULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemAlloc(SIZE_T, uint64_t);
VOID WINAPI XMemFree(PVOID, uint64_t);
}

namespace {

constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1, kXMemMappable = 0x20;

int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                                                    \
    do {                                                                                    \
        ++g_checks;                                                                         \
        if (!(cond)) {                                                                      \
            ++g_failed;                                                                     \
            std::printf("FAIL: test_xmem_mapping_listener:%d: ", __LINE__);                 \
            std::printf(__VA_ARGS__);                                                       \
            std::printf("\n");                                                              \
        }                                                                                   \
    } while (0)

struct Told {
    uint64_t begin, end;
    bool committed;   // the first byte of the range was committed memory when the listener ran
};
Told g_told[64];
int g_count = 0;

void listener(uint64_t begin, uint64_t end) {
    MEMORY_BASIC_INFORMATION region{};
    const bool committed = VirtualQuery(reinterpret_cast<void*>(static_cast<uintptr_t>(begin)), &region, sizeof(region)) &&
                           region.State == MEM_COMMIT;
    if (g_count < 64) g_told[g_count] = {begin, end, committed};
    ++g_count;
}

bool told(uintptr_t begin, uintptr_t end) {
    for (int i = 0; i < g_count && i < 64; ++i) {
        if (g_told[i].begin == begin && g_told[i].end == end) return true;
    }
    return false;
}
// Every byte of [begin, end) lies in a range the listener was told.
bool covered(uintptr_t begin, uintptr_t end) {
    for (uintptr_t at = begin; at < end; at += kPage) {
        bool in = false;
        for (int i = 0; i < g_count && i < 64; ++i) in = in || (g_told[i].begin <= at && at + kPage <= g_told[i].end);
        if (!in) return false;
    }
    return true;
}

} // namespace

int main() {
    ULONG_PTR count = 8;
    ULONG_PTR pages[8] = {};
    CHECK(XMemAllocatePhysicalPages(0, &count, pages) && count == 8, "eight physical pages");
    auto* base = static_cast<BYTE*>(XMemVirtualAlloc(nullptr, 4 * kPage, MEM_RESERVE | kMem64KPages, kXMemMappable | kXMemCpu, PAGE_READWRITE));
    CHECK(base != nullptr, "a mappable reservation of four slots");
    if (!base || count != 8) return 1;
    const auto b = reinterpret_cast<uintptr_t>(base);

    bx_xmem_set_mapping_listener(listener);

    // Mapping into the reservation.
    g_count = 0;
    CHECK(XMemMapPhysicalPages(base, 4, pages) == base, "four pages mapped");
    CHECK(g_count == 1 && told(b, b + 4 * kPage), "mapping four slots is told as that range, once (%d calls)", g_count);

    // bx_xmem_map_range: the slots are recorded, not mapped, until they are touched.
    MEMORY_BASIC_INFORMATION region{};
    VirtualQuery(base, &region, sizeof(region));
    CHECK(region.State != MEM_COMMIT, "an untouched slot is not committed memory yet");
    g_count = 0;
    CHECK(bx_xmem_map_range(b + 100, 2 * kPage) == 3, "a range that touches three untouched slots maps three");
    VirtualQuery(base, &region, sizeof(region));
    CHECK(region.State == MEM_COMMIT, "the first slot is committed memory afterwards");
    VirtualQuery(base + 3 * kPage, &region, sizeof(region));
    CHECK(region.State != MEM_COMMIT, "a slot outside the range is left as it was");
    CHECK(bx_xmem_map_range(b, 3 * kPage) == 0, "mapping the same slots again maps none");
    CHECK(g_count == 0, "mapping recorded slots changes no memory: the listener is not told (%d calls)", g_count);
    base[0] = 1;
    base[2 * kPage] = 3;

    // Replacing two of the pages.
    g_count = 0;
    CHECK(XMemMapPhysicalPages(base + kPage, 2, pages + 4) == base + kPage, "two slots mapped to other pages");
    CHECK(g_count == 1 && told(b + kPage, b + 3 * kPage), "the remap is told as the two slots (%d calls)", g_count);
    CHECK(base[0] == 1 && base[2 * kPage] == 0, "the remapped slot shows the other page");

    // Scatter: two slots that are not neighbours.
    g_count = 0;
    PVOID slots[2] = {base + 3 * kPage, base};
    ULONG_PTR tags[2] = {pages[6], pages[7]};
    CHECK(XMemMapPhysicalPagesScatter(slots, 2, tags), "scatter of two slots");
    CHECK(g_count == 2 && told(b + 3 * kPage, b + 4 * kPage) && told(b, b + kPage), "each scattered slot is told (%d calls)", g_count);

    // Unmapping.
    g_count = 0;
    CHECK(XMemMapPhysicalPages(base, 4, nullptr) == base, "four slots unmapped");
    CHECK(g_count == 1 && told(b, b + 4 * kPage), "the unmap is told as that range (%d calls)", g_count);

    // Freeing pages that are mapped.
    CHECK(XMemMapPhysicalPages(base, 2, pages) == base, "two pages mapped again");
    g_count = 0;
    CHECK(XMemFreePhysicalPages(2, pages), "the two mapped pages freed");
    CHECK(g_count >= 1 && covered(b, b + 2 * kPage), "freeing mapped pages is told for both slots (%d calls)", g_count);

    // Allocated memory: told before it is released.
    void* block = XMemAlloc(2 * kPage, 1ull << 14);   // XALLOC_ATTRIBUTES.PageSize = 64 KB
    CHECK(block != nullptr, "XMemAlloc of two pages");
    if (block) {
        static_cast<BYTE*>(block)[0] = 7;
        g_count = 0;
        XMemFree(block, 1ull << 14);
        const auto at = reinterpret_cast<uintptr_t>(block);
        bool found = false, was_committed = false;
        for (int i = 0; i < g_count && i < 64; ++i) {
            if (g_told[i].begin == at && g_told[i].end >= at + 2 * kPage) {
                found = true;
                was_committed = g_told[i].committed;
            }
        }
        CHECK(found, "XMemFree is told for the block (%d calls)", g_count);
        CHECK(was_committed, "and told while the memory is still there");
    }

    // No listener.
    bx_xmem_set_mapping_listener(nullptr);
    g_count = 0;
    CHECK(XMemMapPhysicalPages(base + 2 * kPage, 1, pages + 2) == base + 2 * kPage, "one more mapping");
    CHECK(g_count == 0, "a removed listener is not called (%d calls)", g_count);

    if (g_failed) {
        std::printf("FAIL: test_xmem_mapping_listener (%d of %d checks passed)\n", g_checks - g_failed, g_checks);
        return 1;
    }
    std::printf("PASS: test_xmem_mapping_listener (%d of %d checks passed)\n", g_checks, g_checks);
    return 0;
}
