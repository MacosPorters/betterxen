/*
 * The remap guard (bx_xmem_remap_guard_enter / _leave): Windows and Wine cannot replace a mapped
 * view in one step, so remapping a range leaves its pages unmapped for a moment and a store from
 * another thread into that window faults. A writer that brackets its stores with the guard must
 * never see that gap, and XMemMapPhysicalPages, XMemMapPhysicalPagesScatter and
 * XMemFreePhysicalPages must wait for it. Observed on the target build (handoff #668): worker
 * threads of XCRDAPI.dll storing into a window the title was remapping.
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
}

namespace {

constexpr SIZE_T kPage = 64 * 1024;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1;
constexpr uint64_t kXMemMappable = 0x20;

#define CHECK(condition)                                                                   \
    do {                                                                                   \
        if (!(condition)) {                                                                \
            std::fprintf(stderr, "xmem remap guard:%d: %s (Win32 error %lu)\n", __LINE__,   \
                         #condition, static_cast<unsigned long>(GetLastError()));          \
            return false;                                                                  \
        }                                                                                  \
    } while (false)

struct Holder {
    HANDLE entered;
    HANDLE release;
};

DWORD WINAPI hold_guard(void* arg) {
    auto* holder = static_cast<Holder*>(arg);
    bx_xmem_remap_guard_enter();
    SetEvent(holder->entered);
    WaitForSingleObject(holder->release, 10000);
    bx_xmem_remap_guard_leave();
    return 0;
}

enum class Call { map, scatter, free_pages };

struct Remap {
    Call call;
    BYTE* base;
    ULONG_PTR* pages;
    bool ok;
};

DWORD WINAPI do_remap(void* arg) {
    auto* remap = static_cast<Remap*>(arg);
    switch (remap->call) {
        case Call::map:
            remap->ok = XMemMapPhysicalPages(remap->base, 2, remap->pages) == remap->base;
            break;
        case Call::scatter: {
            PVOID slots[2] = {remap->base, remap->base + kPage};
            remap->ok = XMemMapPhysicalPagesScatter(slots, 2, remap->pages) != FALSE;
            break;
        }
        case Call::free_pages:
            remap->ok = XMemFreePhysicalPages(2, remap->pages) != FALSE;
            break;
    }
    return 0;
}

// While one thread holds the guard, the call must not finish; once released, it must.
bool blocks_until_released(Call call, BYTE* base, ULONG_PTR* pages) {
    Holder holder{CreateEventW(nullptr, TRUE, FALSE, nullptr), CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    CHECK(holder.entered && holder.release);
    HANDLE guard_thread = CreateThread(nullptr, 0, hold_guard, &holder, 0, nullptr);
    CHECK(guard_thread);
    CHECK(WaitForSingleObject(holder.entered, 5000) == WAIT_OBJECT_0);

    Remap remap{call, base, pages, false};
    HANDLE remap_thread = CreateThread(nullptr, 0, do_remap, &remap, 0, nullptr);
    CHECK(remap_thread);
    CHECK(WaitForSingleObject(remap_thread, 300) == WAIT_TIMEOUT);   // waits for the open guard

    SetEvent(holder.release);
    CHECK(WaitForSingleObject(remap_thread, 5000) == WAIT_OBJECT_0);  // and goes on once it is gone
    CHECK(remap.ok);
    WaitForSingleObject(guard_thread, 5000);
    CloseHandle(remap_thread);
    CloseHandle(guard_thread);
    CloseHandle(holder.entered);
    CloseHandle(holder.release);
    return true;
}

struct Writer {
    BYTE* stable;      // a slot that keeps its page
    BYTE* neighbour;   // a slot that is remapped all the time
    volatile LONG stop;
    volatile LONG stores;
};

DWORD WINAPI write_under_guard(void* arg) {
    auto* writer = static_cast<Writer*>(arg);
    while (!writer->stop) {
        bx_xmem_remap_guard_enter();
        for (int i = 0; i < 64; ++i) {
            writer->stable[i * 8] = static_cast<BYTE>(i);
            writer->neighbour[i * 8] = static_cast<BYTE>(i);
        }
        bx_xmem_remap_guard_leave();
        InterlockedIncrement(&writer->stores);
    }
    return 0;
}

bool check_remap_guard() {
    ULONG_PTR count = 8;
    ULONG_PTR pages[8]{};
    CHECK(XMemAllocatePhysicalPages(0, &count, pages) && count == 8);
    auto* base = static_cast<BYTE*>(XMemVirtualAlloc(nullptr, 8 * kPage, MEM_RESERVE | kMem64KPages,
                                                     kXMemMappable | kXMemCpu, PAGE_READWRITE));
    CHECK(base);
    CHECK(XMemMapPhysicalPages(base, 4, pages) == base);

    // 1. Each call that unmaps or maps views waits for an open guard.
    ULONG_PTR other[2] = {pages[5], pages[6]};
    CHECK(blocks_until_released(Call::map, base + 2 * kPage, other));
    CHECK(blocks_until_released(Call::scatter, base + 2 * kPage, pages + 2));
    CHECK(blocks_until_released(Call::free_pages, base, pages + 6));

    // 2. A writer that brackets its stores never faults while its neighbours are remapped as
    // often (without the guard the process dies in an access violation).
    CHECK(XMemMapPhysicalPages(base, 4, pages) == base);
    Writer writer{base, base + kPage, 0, 0};
    HANDLE thread = CreateThread(nullptr, 0, write_under_guard, &writer, 0, nullptr);
    CHECK(thread);
    ULONG_PTR a[2] = {pages[1], pages[2]};
    ULONG_PTR b[2] = {pages[2], pages[1]};
    const DWORD start = GetTickCount();
    int remaps = 0;
    while (GetTickCount() - start < 1500) {
        CHECK(XMemMapPhysicalPages(base + kPage, 2, (remaps & 1) ? b : a) == base + kPage);
        ++remaps;
        Sleep(1);   // a title remaps between requests; SRW locks are not fair to a loop with no gap
    }
    InterlockedExchange(&writer.stop, 1);
    CHECK(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0);
    CloseHandle(thread);
    std::printf("remaps=%d guarded writer batches=%ld\n", remaps, static_cast<long>(writer.stores));
    CHECK(remaps > 10 && writer.stores > 10);
    return true;
}

}  // namespace

int main() {
    if (!check_remap_guard()) return 1;
    std::puts("test_xmem_remap_guard: passed");
}
