/*
 * XCRDAPI.dll stores into a title's memory on worker threads while the title remaps neighbouring
 * pages of the same XMemMapPhysicalPages window (handoff #668: an access violation in
 * XCRDAPI.dll, writing to memory that is not mapped). Windows and Wine cannot replace a mapped
 * view in one step, so XCRDAPI.dll brackets its stores with xmem.dll's remap guard
 * (bx_xmem_remap_guard_enter / _leave) and the remapping calls wait for it. Memory requests that
 * span the window are queued while the window is remapped over and over; without the guard a
 * store lands in a gap and the process dies in an access violation.
 */
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dstorage_mingw.h"

extern "C" {
PVOID WINAPI XMemVirtualAlloc(PVOID, SIZE_T, DWORD, uint64_t, DWORD);
BOOL WINAPI XMemAllocatePhysicalPages(uint64_t, PULONG_PTR, PULONG_PTR);
PVOID WINAPI XMemMapPhysicalPages(PVOID, ULONG_PTR, PULONG_PTR);
}

namespace {

constexpr SIZE_T kPage = 64 * 1024;
constexpr UINT32 kSlots = 4;                       // one request spans four 64 KB slots
constexpr UINT32 kRequestBytes = kSlots * kPage;
constexpr DWORD kMem64KPages = 0x20400000;
constexpr uint64_t kXMemCpu = 0x1;
constexpr uint64_t kXMemMappable = 0x20;

#define CHECK(condition)                                                                   \
    do {                                                                                   \
        if (!(condition)) {                                                                \
            std::fprintf(stderr, "xcrdapi remap guard:%d: %s (Win32 error %lu)\n", __LINE__, \
                         #condition, static_cast<unsigned long>(GetLastError()));          \
            return 1;                                                                      \
        }                                                                                  \
    } while (false)

template <class Interface>
struct Com {
    Interface* value = nullptr;
    ~Com() {
        if (value) value->Release();
    }
    Interface* operator->() const { return value; }
    void** out() { return reinterpret_cast<void**>(&value); }
};

}  // namespace

int main() {
    // Eight pages: four in the window under test, four to swap in and out of it.
    ULONG_PTR count = 8;
    ULONG_PTR pages[8]{};
    CHECK(XMemAllocatePhysicalPages(0, &count, pages) && count == 8);
    auto* base = static_cast<BYTE*>(XMemVirtualAlloc(nullptr, kSlots * kPage, MEM_RESERVE | kMem64KPages,
                                                     kXMemMappable | kXMemCpu, PAGE_READWRITE));
    CHECK(base);
    CHECK(XMemMapPhysicalPages(base, kSlots, pages) == base);

    Com<IDStorageFactory> factory;
    CHECK(DStorageGetFactory(__uuidof(IDStorageFactory), factory.out()) == S_OK && factory.value);
    DSTORAGE_QUEUE_DESC desc{};
    desc.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    desc.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
    desc.Priority = DSTORAGE_PRIORITY_NORMAL;
    Com<IDStorageQueue1> queue;
    CHECK(factory->CreateQueue(&desc, __uuidof(IDStorageQueue1), queue.out()) == S_OK);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    CHECK(done);

    std::vector<unsigned char> source(kRequestBytes, 0xA5);
    DSTORAGE_REQUEST request{};
    request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_MEMORY;
    request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_MEMORY;
    request.Source.Memory.Source = source.data();
    request.Source.Memory.Size = kRequestBytes;
    request.Destination.Memory.Buffer = base;
    request.Destination.Memory.Size = kRequestBytes;

    // Slots 1 and 2 of the window are remapped between two page pairs; slots 0 and 3 keep theirs.
    ULONG_PTR swap_a[2] = {pages[1], pages[2]};
    ULONG_PTR swap_b[2] = {pages[5], pages[6]};
    const DWORD start = GetTickCount();
    int batches = 0;
    int remaps = 0;
    while (GetTickCount() - start < 3000) {
        for (int i = 0; i < 4; ++i) queue->EnqueueRequest(&request);
        queue->EnqueueSetEvent(done);
        queue->Submit();
        // Remap under the requests while they run: the title does this between requests.
        for (int i = 0; i < 4; ++i) {
            CHECK(XMemMapPhysicalPages(base + kPage, 2, (remaps & 1) ? swap_b : swap_a) == base + kPage);
            ++remaps;
        }
        CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
        ++batches;
    }
    CHECK(WaitForSingleObject(queue->GetErrorEvent(), 0) == WAIT_TIMEOUT);
    std::printf("batches=%d remaps=%d\n", batches, remaps);
    CHECK(batches > 10 && remaps > 40);
    CloseHandle(done);
    std::puts("test_xcrdapi_remap_guard: passed");
    return 0;
}
