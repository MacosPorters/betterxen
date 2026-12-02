#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <limits>
#include <map>
#include <utility>
#include <vector>
#include <new>

#include "bx_log.h"
#include "bx_xmem_internal.h"
#include "xmem_accounting.h"

namespace {
constexpr SIZE_T small_page = 64 * 1024;

struct PageBlock;

struct Page {
    PageBlock* block;
    bool allocated;
    bool releasing;
    // Diagnostic (unified-memory measurements): who has touched the page since it was allocated.
    // 1: written through a span of its own (DirectStorage); 2: first touch by the title;
    // 4: by d3d12_xs; 8: by another module.
    unsigned char touched = 0;
};

// One XMemAllocatePhysicalPages call: a single pagefile-backed section holding all its pages,
// page i at offset i * 64 KB. One section per call, not per page, keeps a title that asks for
// gigabytes at once (about 100,000 pages) within the host's open-file limit. A freed page stays
// backed by the section until every page of its block is freed.
struct PageBlock {
    ULONG_PTR first_tag;
    SIZE_T count;
    SIZE_T size;
    SIZE_T live;
    HANDLE section;
    Page* entries;
    PageBlock* next;
};

ULONG64 page_offset(const Page* page) {
    return static_cast<ULONG64>(page - page->block->entries) * small_page;
}

// `pages` consecutive pages of one block (offsets page..page+pages-1), mapped as one view at
// `address`. Every view holds one 64 KB page (#729): a view cannot be split, so remapping some
// pages of a multi-page view would unmap the others for a moment, while the console's page-table
// update is atomic.
//
// In a reservation a view is recorded first and mapped when the slot is first touched (#754): each
// MapViewOfFile3 is a Wine server round trip whose cost grows with the number of views in the
// process, and a title maps far more pages than it touches (the target build: 135,040 pages
// mapped, fewer than 20,480 touched in two minutes). Until then the slot is still a placeholder, so a touch faults, and
// xmem's vectored exception handler maps the slot and resumes the instruction (lazy_fault).
struct View {
    Page* page;
    SIZE_T pages;
    BYTE* address;
    View* next;   // chains views being built, before publish() files them in `views`
    // Mapped into an XMEM_MAPPABLE reservation: unmapping restores the placeholder so the
    // range stays reserved and can be mapped again.
    bool preserve;
    bool mapped = true;      // false: recorded only, the slot is still a placeholder
    DWORD protect = PAGE_READWRITE;
};

uintptr_t view_begin(const View* view) { return reinterpret_cast<uintptr_t>(view->address); }
uintptr_t view_end(const View* view) { return view_begin(view) + view->pages * small_page; }
bool follows(const Page* before, const Page* after) {
    return after->block == before->block && after == before + 1;
}

// An XMemVirtualAlloc(MEM_RESERVE, XMEM_MAPPABLE) range, held as a placeholder.
struct Reservation {
    uintptr_t begin;
    uintptr_t end;
    SIZE_T page;
    DWORD protect;
    Reservation* next;
    // Slots already split out of the reservation's placeholder into one of their own (#754).
    std::vector<bool> split{};
};

SRWLOCK memory_lock = SRWLOCK_INIT;
PageBlock* blocks = nullptr;
// Every mapped view by its address. Views never overlap, so the view holding an address is the
// last one starting at or below it. With one view per page a title has about 100,000 of them,
// and d3d12_xs looks a pool page up for every page it maps (CopyPageMappingsBatchX), so lookups
// must not walk them all (#729).
using ViewMap = std::map<uintptr_t, View*>;
ViewMap views;
Reservation* reservations = nullptr;
// Page tags are physical page numbers, which count 4 KiB frames: a 64 KiB page's number is a
// multiple of 16. Titles rely on that: the target build keeps a page as the 21-bit `number >> 4`
// and rebuilds it with `<< 4`, so consecutive numbers per 64 KiB page made sixteen pages collapse
// into one. Each allocation also starts on a kTagAlignment boundary, so a title rounding its first
// number down to a large page stays inside it; 0 stays unused, and every number fits the 25 bits
// (21 + 4) the title keeps.
constexpr ULONG_PTR kFramesPerPage = small_page / 4096;   // 16
constexpr ULONG_PTR kTagAlignment = 0x1000;              // 256 pages = 16 MB, in frames
constexpr ULONG_PTR kTagLimit = ULONG_PTR{1} << 25;

// The first kTagAlignment-aligned number from which `frames` frames are free of every live block's
// numbers, or 0 when none is left below kTagLimit. A block's numbers stay taken until all its pages
// are freed (the block is deleted), so freed numbers are reused (#768).
ULONG_PTR find_free_tags(PageBlock* list, ULONG_PTR frames) {
    std::vector<std::pair<ULONG_PTR, ULONG_PTR>> taken;
    for (PageBlock* block = list; block; block = block->next) {
        taken.emplace_back(block->first_tag, block->first_tag + block->count * kFramesPerPage);
    }
    std::sort(taken.begin(), taken.end());
    ULONG_PTR candidate = kTagAlignment;
    for (const auto& [first, end] : taken) {
        if (candidate <= kTagLimit && frames <= kTagLimit - candidate && candidate + frames <= first) break;
        if (end > candidate) candidate = (end + kTagAlignment - 1) & ~(kTagAlignment - 1);
    }
    return candidate <= kTagLimit && frames <= kTagLimit - candidate ? candidate : 0;
}

// XMemAllocatePhysicalPages flags (authorized GDK documentation): 2 MB clusters, and the four
// memory-bandwidth values, which only the Series X Advanced memory mode uses.
// XMEM_2MB_CLUSTERS is MEM_2MB_PAGES; MEM_64K_PAGES is MEM_2MB_PAGES | MEM_PHYSICAL (authorized GDK
// headers). Public samples pass MEM_64K_PAGES for 64 KB pages, so both bits together mean 64 KB
// pages, and the 2 MB bit alone means 2 MB clusters.
constexpr uint64_t xmem_2mb_clusters = 0x20000000;
constexpr uint64_t mem_physical = 0x00400000;
constexpr uint64_t mem_64k_pages = xmem_2mb_clusters | mem_physical;
constexpr uint64_t xmem_bandwidth_bits = 0x380;

struct Lock {
    Lock() { AcquireSRWLockExclusive(&memory_lock); }
    ~Lock() { ReleaseSRWLockExclusive(&memory_lock); }
};

// Remapping a page unmaps it before the new page is mapped in its slot, a short
// gap in that slot only (other pages keep their own views). DirectStorage holds remap_lock shared
// while accessing title memory. Mapping and freeing take it exclusively during
// replacement. Acquire it before memory_lock to keep the lock order consistent.
SRWLOCK remap_lock = SRWLOCK_INIT;

struct RemapExclusive {
    RemapExclusive() { AcquireSRWLockExclusive(&remap_lock); }
    ~RemapExclusive() { ReleaseSRWLockExclusive(&remap_lock); }
};

// The mapping listener (bx_xmem_internal.h). The page calls collect the ranges they change while
// they hold memory_lock and tell the listener once that lock is released, still under remap_lock.
std::atomic<bx_xmem_mapping_listener_t> mapping_listener{nullptr};
using ChangedRanges = std::vector<std::pair<uintptr_t, uintptr_t>>;

void tell_listener(const ChangedRanges& ranges) {
    const auto listener = mapping_listener.load();
    if (!listener || ranges.empty()) return;
    const DWORD error = GetLastError();
    for (const auto& [begin, end] : ranges) listener(begin, end);
    SetLastError(error);
}

using ReservePlaceholder = PVOID (WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG,
                                           MEM_EXTENDED_PARAMETER*, ULONG);
using ReplacePlaceholder = PVOID (WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG,
                                           ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapPreserving = BOOL (WINAPI*)(HANDLE, PVOID, ULONG);

struct PlaceholderApi {
    HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
    ReservePlaceholder reserve = resolve<ReservePlaceholder>("VirtualAlloc2");
    ReplacePlaceholder replace = resolve<ReplacePlaceholder>("MapViewOfFile3");
    UnmapPreserving unmap = resolve<UnmapPreserving>("UnmapViewOfFile2");

    template<class Function>
    Function resolve(const char* name) const {
        return reinterpret_cast<Function>(reinterpret_cast<void*>(GetProcAddress(kernel, name)));
    }
};

const PlaceholderApi& placeholder_api() {
    static const PlaceholderApi api;
    return api;
}

// The reservation holding all of [begin, end), or nullptr.
Reservation* find_reservation(uintptr_t begin, uintptr_t end) {
    for (Reservation* r = reservations; r; r = r->next) {
        if (begin >= r->begin && end <= r->end && begin < end) return r;
    }
    return nullptr;
}

Page* find_page(ULONG_PTR tag) {
    for (PageBlock* block = blocks; block; block = block->next) {
        if (tag >= block->first_tag && (tag - block->first_tag) % kFramesPerPage == 0 &&
            (tag - block->first_tag) / kFramesPerPage < block->count) {
            Page* page = &block->entries[(tag - block->first_tag) / kFramesPerPage];
            return page->allocated ? page : nullptr;
        }
    }
    return nullptr;
}

ULONG_PTR page_tag(const Page* page) {
    return page->block->first_tag + static_cast<ULONG_PTR>(page - page->block->entries) * kFramesPerPage;
}

void delete_block(PageBlock* block) {
    if (block->section) CloseHandle(block->section);
    delete[] block->entries;
    delete block;
}

void destroy_views(View* first) {
    while (first) {
        View* next = first->next;
        delete first;
        first = next;
    }
}

bool valid_span(PVOID base, SIZE_T count, SIZE_T size) {
    const auto address = reinterpret_cast<uintptr_t>(base);
    return size && count && address % size == 0
        && count <= (std::numeric_limits<uintptr_t>::max() - address) / size;
}

// Unmaps and forgets the view at `at`; `at` then names the next view.
bool remove_view(ViewMap::iterator& at) {
    View* view = at->second;
    // A view only recorded, never touched, has nothing mapped: forgetting it is all (#754).
    const bool unmapped = !view->mapped ||
        (view->preserve ? placeholder_api().unmap(GetCurrentProcess(), view->address, MEM_PRESERVE_PLACEHOLDER) != 0
                        : UnmapViewOfFile(view->address) != 0);
    if (!unmapped) return false;
    at = views.erase(at);
    delete view;
    return true;
}

// Require every page slot in [base, base + count * size) to be actively mapped
// with matching page size before unmapping; empty or partial spans fail without
// modifying any existing views.
PVOID unmap_span(BYTE* base, SIZE_T count, SIZE_T size) {
    if (!base) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const auto begin = reinterpret_cast<uintptr_t>(base);
    const auto end = begin + count * size;

    SIZE_T matched = 0;
    for (auto at = views.lower_bound(begin); at != views.end() && at->first < end; ++at) {
        const View* view = at->second;
        if (view_end(view) <= end && view->page->block->size == size) matched += view->pages;
    }
    if (matched != count) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }

    for (auto at = views.lower_bound(begin); at != views.end() && at->first < end;) {
        const View* view = at->second;
        if (view_end(view) <= end && view->page->block->size == size) {
            if (!remove_view(at)) return nullptr;
        } else {
            ++at;
        }
    }
    return base;
}

// Builds one unlinked View per tag, in order, after checking that every tag names a live page.
bool build_views(const ULONG_PTR* tags, SIZE_T count, bool preserve, View** out) {
    View* first = nullptr;
    View** tail = &first;
    for (SIZE_T i = 0; i < count; ++i) {
        Page* page = find_page(tags[i]);
        if (!page) {
            destroy_views(first);
            SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        auto* view = new (std::nothrow) View{page, 1, nullptr, nullptr, preserve};
        if (!view) {
            destroy_views(first);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return false;
        }
        *tail = view;
        tail = &view->next;
    }
    *out = first;
    return true;
}

void publish(View* pending) {
    while (pending) {
        View* next = pending->next;
        pending->next = nullptr;
        views.emplace(view_begin(pending), pending);
        pending = next;
    }
}

void install_lazy_fault();

// Splits the slot at `at` out of the reservation's placeholder into a placeholder of its own,
// once, when the slot is first recorded: the first touch then only has to map it (map_view).
void split_slot(Reservation* reservation, uintptr_t at) {
    const SIZE_T index = (at - reservation->begin) / small_page;
    if (reservation->split.empty()) reservation->split.resize((reservation->end - reservation->begin) / small_page);
    if (reservation->split[index]) return;
    VirtualFree(reinterpret_cast<void*>(at), small_page, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    reservation->split[index] = true;
}

// Records the run [first, first + pages) at `address` inside a reservation: one view per 64 KB
// page (#729), so a later remap of some of these pages never touches the others, each in its own
// placeholder until its first touch maps it (#754). Returns the unlinked chain of views (through
// `next`) and its tail in *tail, or nullptr with the error set and nothing recorded.
View* map_run(Reservation* reservation, Page* first, SIZE_T pages, BYTE* address, DWORD protect,
              View** tail = nullptr) {
    const uintptr_t begin = reinterpret_cast<uintptr_t>(address);
    install_lazy_fault();
    View* head = nullptr;
    View** link = &head;
    View* last = nullptr;
    // One view per page, recorded only: the slot stays a placeholder until its first touch
    // (map_view, from lazy_fault). Nothing is asked of the host here.
    for (SIZE_T i = 0; i < pages; ++i) {
        auto* view = new (std::nothrow) View{first + i, 1, reinterpret_cast<BYTE*>(begin + i * small_page), nullptr, true};
        if (!view) {
            destroy_views(head);
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        view->mapped = false;
        view->protect = protect;
        split_slot(reservation, begin + i * small_page);
        *link = view;
        link = &view->next;
        last = view;
    }
    if (tail) *tail = last;
    return head;
}

bool allows(DWORD protect, ULONG_PTR access) {
    const DWORD p = protect & 0xFF;
    if (p == PAGE_NOACCESS || (protect & PAGE_GUARD)) return false;
    if (access == 1) return p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READWRITE ||
                            p == PAGE_EXECUTE_WRITECOPY;
    if (access == 8) return p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE ||
                            p == PAGE_EXECUTE_WRITECOPY;
    return true;
}

void log_slot_failure(const char* what, const void* address, DWORD error) {
    static LONG logged = 0;
    if (InterlockedIncrement(&logged) > 32) return;
    char detail[256];
    std::snprintf(detail, sizeof(detail), "%s at %p failed error=%lu", what, address, static_cast<unsigned long>(error));
    bx_log_emit(BX_LOG_WARN, "xmem", "lazy_map_failed", detail);
}

// Commits a view of a page section (SEC_RESERVE, see XMemAllocatePhysicalPages) with `protect`,
// once it is mapped.
bool commit_view(void* address, DWORD protect) {
    return VirtualAlloc(address, small_page, MEM_COMMIT, protect & 0xFF) != nullptr;
}

// Maps a recorded view's slot: replaces its placeholder with a view of the page's section, then
// commits it. Until the commit the slot is inaccessible, so a thread touching it meanwhile faults
// and waits for this mapping (lazy_fault) instead of seeing anything else. Called with
// memory_lock held.
bool map_view(View* view) {
    if (view->mapped) return true;
    if (!placeholder_api().replace(view->page->block->section, GetCurrentProcess(), view->address,
                                   page_offset(view->page), small_page, MEM_REPLACE_PLACEHOLDER, view->protect,
                                   nullptr, 0)) {
        log_slot_failure("mapping the page", view->address, GetLastError());
        return false;
    }
    if (!commit_view(view->address, view->protect)) {
        const DWORD error = GetLastError();
        log_slot_failure("committing the page", view->address, error);
        placeholder_api().unmap(GetCurrentProcess(), view->address, MEM_PRESERVE_PLACEHOLDER);
        SetLastError(error);
        return false;
    }
    view->mapped = true;
    return true;
}

// The view holding `address`, or nullptr. Called with memory_lock held.
View* view_at(uintptr_t address) {
    auto at = views.upper_bound(address);
    if (at == views.begin()) return nullptr;
    View* view = std::prev(at)->second;
    return address < view_end(view) ? view : nullptr;
}

LONG lazy_mapped = 0;   // slots mapped on first touch, logged every 4096

// Diagnostic (unified-memory measurements): pages by who touched them. Counted under memory_lock.
enum : unsigned char { kBySpan = 1, kByTitle = 2, kByD3D = 4, kByOther = 8 };
struct TouchCounts {
    LONG span = 0, title = 0, d3d = 0, other = 0;   // pages first touched this way
    LONG span_then_title = 0, span_then_d3d = 0, span_then_other = 0;
} touch_counts;

struct ModuleRange {
    uintptr_t begin = 0, end = 0;
    bool holds(uintptr_t at) const { return at >= begin && at < end; }
};
ModuleRange module_range(const wchar_t* name) {
    const HMODULE module = GetModuleHandleW(name);
    if (!module) return {};
    const auto base = reinterpret_cast<uintptr_t>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    return {base, base + nt->OptionalHeader.SizeOfImage};
}

// Which module the faulting instruction lies in. Resolved before memory_lock is taken.
unsigned char toucher_of(uintptr_t rip) {
    static ModuleRange title = module_range(nullptr);
    static ModuleRange d3d{};
    if (!d3d.end) d3d = module_range(L"d3d12_xs.dll");
    return title.holds(rip) ? kByTitle : d3d.holds(rip) ? kByD3D : kByOther;
}

// Records a first touch of `page` by `who`. Called with memory_lock held.
void note_touch(Page* page, unsigned char who) {
    if (page->touched & who) return;
    const bool by_span = (page->touched & kBySpan) != 0;
    const bool first = (page->touched & ~kBySpan) == 0;
    page->touched |= who;
    if (who == kBySpan) {
        ++touch_counts.span;
        return;
    }
    if (!first) return;   // counted for its first toucher only
    if (who == kByTitle) {
        ++touch_counts.title;
        if (by_span) ++touch_counts.span_then_title;
    } else if (who == kByD3D) {
        ++touch_counts.d3d;
        if (by_span) ++touch_counts.span_then_d3d;
    } else {
        ++touch_counts.other;
        if (by_span) ++touch_counts.span_then_other;
    }
}

// First touch of a recorded slot: map it and run the instruction again. Any instruction in the
// process takes this path, the title's or a shim's. A system call writing into the slot does not
// fault but fails, so those writers map the slot first: ReadFile through import_hooks.cpp, and
// XCRDAPI's own reads (read_bytes).
// A slot another thread mapped meanwhile is retried too, when its protection allows the access;
// every other fault is left to the next handler.
LONG CALLBACK lazy_fault(PEXCEPTION_POINTERS ep) {
    const EXCEPTION_RECORD& rec = *ep->ExceptionRecord;
    if (rec.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec.NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t address = rec.ExceptionInformation[1];
    const ULONG_PTR access = rec.ExceptionInformation[0];
    const DWORD saved_error = GetLastError();
    LONG verdict = EXCEPTION_CONTINUE_SEARCH;
    LONG touched = 0;
    size_t recorded = 0;
    const unsigned char who = toucher_of(static_cast<uintptr_t>(ep->ContextRecord->Rip));
    TouchCounts counts{};
    {
        Lock lock;
        recorded = views.size();
        View* view = view_at(address);
        if (view && view->preserve && allows(view->protect, access)) {
            if (view->mapped) {
                MEMORY_BASIC_INFORMATION region{};
                if (VirtualQuery(reinterpret_cast<void*>(address), &region, sizeof(region)) &&
                    region.State == MEM_COMMIT && allows(region.Protect, access)) {
                    verdict = EXCEPTION_CONTINUE_EXECUTION;
                }
            } else if (map_view(view)) {
                verdict = EXCEPTION_CONTINUE_EXECUTION;
                touched = InterlockedIncrement(&lazy_mapped);
                note_touch(view->page, who);
            }
        }
        counts = touch_counts;
    }
    if (touched % 4096 == 0 && touched) {
        char detail[96];
        std::snprintf(detail, sizeof(detail), "%ld slots mapped on first touch (%zu recorded)", touched, recorded);
        bx_log_emit(BX_LOG_INFO, "xmem", "lazy_map", detail);
        char who_detail[256];
        std::snprintf(who_detail, sizeof(who_detail),
                      "64 KiB pages: written through spans %ld; first touched by the title %ld (%ld of them span-written), "
                      "by d3d12_xs %ld (%ld span-written), by other modules %ld (%ld span-written)",
                      counts.span, counts.title, counts.span_then_title, counts.d3d, counts.span_then_d3d, counts.other,
                      counts.span_then_other);
        bx_log_emit(BX_LOG_INFO, "xmem", "page_touches", who_detail);
    }
    SetLastError(saved_error);
    return verdict;
}

// Installed on the first recorded mapping, after the runtime's own handlers, so it runs first.
void install_lazy_fault() {
    static const PVOID handle = [] {
        bx_xmem::hook_file_reads();
        return AddVectoredExceptionHandler(1, lazy_fault);
    }();
    (void)handle;
}

// Unmaps the pages of the view at `at` for which removed(page, page_address) is true. Every view
// holds one page (#729), so a view is removed whole or kept; a view is never split and mapped
// back, which would take pages out that the caller did not remove. On return `at` names the next
// view.
template <class Removed>
bool drop_pages(ViewMap::iterator& at, Removed removed) {
    View* view = at->second;
    SIZE_T gone = 0;
    for (SIZE_T i = 0; i < view->pages; ++i) gone += removed(view->page + i, view_begin(view) + i * small_page);
    if (gone == 0) {
        ++at;
        return true;
    }
    if (gone == view->pages) return remove_view(at);
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
}

// Unmaps every mapped page in [begin, end). Views in a reservation keep its placeholder.
bool unmap_range(uintptr_t begin, uintptr_t end) {
    auto at = views.upper_bound(begin);
    if (at != views.begin() && view_end(std::prev(at)->second) > begin) --at;
    while (at != views.end() && at->first < end) {
        if (!drop_pages(at, [&](const Page*, uintptr_t page_at) { return page_at >= begin && page_at < end; })) {
            return false;
        }
    }
    return true;
}

// Maps `count` pages (any order, duplicates allowed) at consecutive slots from `address`, one view
// per page. On failure nothing stays mapped and the error is set.
bool map_pages(Reservation* reservation, Page* const* pages, SIZE_T count, BYTE* address, DWORD protect) {
    View* done = nullptr;
    for (SIZE_T i = 0; i < count;) {
        SIZE_T j = i + 1;
        while (j < count && follows(pages[j - 1], pages[j])) ++j;
        View* view_tail = nullptr;
        View* view = map_run(reservation, pages[i], j - i, address + i * small_page, protect, &view_tail);
        if (!view) {
            const DWORD error = GetLastError();
            destroy_views(done);   // recorded only: nothing was mapped
            SetLastError(error);
            return false;
        }
        view_tail->next = done;
        done = view;
        i = j;
    }
    publish(done);
    return true;
}

// XMemMapPhysicalPages into an XMEM_MAPPABLE reservation. Pages already mapped in the range are
// unmapped first; a NULL `tags` only unmaps. Duplicate tags alias one page at several offsets.
PVOID map_reserved(Reservation* reservation, BYTE* base, SIZE_T count, const ULONG_PTR* tags) {
    if (reservation->page != small_page) {
        BX_STUB_LOG("xmem.dll", "XMemMapPhysicalPages(MEM_2MB_PAGES)");
        SetLastError(ERROR_NOT_SUPPORTED);
        return nullptr;
    }
    const auto begin = reinterpret_cast<uintptr_t>(base);
    Page** pages = nullptr;
    if (tags) {
        pages = new (std::nothrow) Page*[count];
        if (!pages) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return nullptr;
        }
        for (SIZE_T i = 0; i < count; ++i) {
            pages[i] = find_page(tags[i]);
            if (!pages[i]) {
                delete[] pages;
                SetLastError(ERROR_INVALID_PARAMETER);
                return nullptr;
            }
        }
    }
    if (!unmap_range(begin, begin + count * small_page)) {
        const DWORD error = GetLastError();
        delete[] pages;
        SetLastError(error);
        return nullptr;
    }
    if (pages) {
        const bool mapped = map_pages(reservation, pages, count, base, reservation->protect);
        const DWORD error = GetLastError();
        delete[] pages;
        if (!mapped) {
            SetLastError(error);
            return nullptr;
        }
    }
    return base;
}

// BetterXen extension, used by synthetic fixtures: with no address, reserve a fresh
// placeholder of `count` pages and map `tags` into it. Unmapping such a span frees it.
PVOID map_unreserved(SIZE_T count, const ULONG_PTR* tags) {
    const PlaceholderApi& api = placeholder_api();
    View* pending = nullptr;
    if (!build_views(tags, count, false, &pending)) return nullptr;

    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = small_page;
    MEM_EXTENDED_PARAMETER alignment{};
    alignment.Type = MemExtendedParameterAddressRequirements;
    alignment.Pointer = &requirements;
    auto* base = static_cast<BYTE*>(api.reserve(nullptr, nullptr, count * small_page,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &alignment, 1));
    if (!base) {
        const DWORD error = GetLastError();
        destroy_views(pending);
        SetLastError(error);
        return nullptr;
    }

    BYTE* cursor = base;
    SIZE_T remaining = count;
    View* view = pending;
    for (; view; view = view->next, cursor += small_page, --remaining) {
        const bool split = remaining > 1;
        if (split && !VirtualFree(cursor, small_page, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) break;
        if (!api.replace(view->page->block->section, GetCurrentProcess(), cursor, page_offset(view->page), small_page,
                         MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
            const DWORD error = GetLastError();
            if (split) VirtualFree(cursor + small_page, 0, MEM_RELEASE);
            SetLastError(error);
            break;
        }
        view->address = cursor;
        if (!commit_view(cursor, PAGE_READWRITE)) {
            const DWORD error = GetLastError();
            UnmapViewOfFile(cursor);
            if (split) VirtualFree(cursor + small_page, 0, MEM_RELEASE);
            SetLastError(error);
            break;
        }
    }

    if (view) {
        const DWORD error = GetLastError();
        VirtualFree(cursor, 0, MEM_RELEASE);
        for (View* completed = pending; completed != view; completed = completed->next) {
            UnmapViewOfFile(completed->address);
        }
        destroy_views(pending);
        SetLastError(error);
        return nullptr;
    }
    for (View* v = pending; v; v = v->next) note_touch(v->page, kBySpan);
    publish(pending);
    return base;
}

bool have_placeholder_api() {
    const PlaceholderApi& api = placeholder_api();
    if (api.reserve && api.replace && api.unmap) return true;
    BX_STUB_LOG("xmem.dll", "MapViewOfFile3");
    SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    return false;
}
} // namespace

namespace bx_xmem {

// Maps every recorded, untouched slot in [begin, begin + size), so a system call can write there
// (import_hooks.cpp). Returns how many slots it mapped.
size_t map_untouched(uintptr_t begin, size_t size) {
    if (!size) return 0;
    size_t mapped = 0;
    Lock lock;
    for (uintptr_t at = begin & ~(uintptr_t{small_page} - 1); at < begin + size; at += small_page) {
        View* view = view_at(at);
        if (view && view->preserve && !view->mapped && map_view(view)) ++mapped;
    }
    return mapped;
}

PVOID reserve_placeholder(PVOID address, SIZE_T size, uintptr_t highest) {
    const PlaceholderApi& api = placeholder_api();
    if (!have_placeholder_api()) return nullptr;
    const auto requested = reinterpret_cast<uintptr_t>(address);
    const uintptr_t begin = requested - requested % small_page;
    if (!size || size > std::numeric_limits<uintptr_t>::max() - requested - small_page) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    const uintptr_t end = (requested + size + small_page - 1) / small_page * small_page;
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = small_page;
    requirements.HighestEndingAddress = highest ? reinterpret_cast<PVOID>(highest) : nullptr;
    MEM_EXTENDED_PARAMETER parameter{};
    parameter.Type = MemExtendedParameterAddressRequirements;
    parameter.Pointer = &requirements;
    return api.reserve(GetCurrentProcess(), begin ? reinterpret_cast<PVOID>(begin) : nullptr, end - begin,
                       MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, begin ? nullptr : &parameter,
                       begin ? 0 : 1);
}

PVOID reserve_mappable(PVOID address, SIZE_T size, SIZE_T page, DWORD protect, bool adopt, uintptr_t highest) {
    const PlaceholderApi& api = placeholder_api();
    const auto requested = reinterpret_cast<uintptr_t>(address);
    if (!have_placeholder_api()) return nullptr;
    if (adopt && (!address || requested % page != 0 || size % page != 0)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (!size || size > std::numeric_limits<uintptr_t>::max() - requested - page) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    // A reservation's base rounds down to its page size and its end rounds up.
    const uintptr_t begin = requested - requested % page;
    const uintptr_t end = (requested + size + page - 1) / page * page;

    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.Alignment = page;
    requirements.HighestEndingAddress = highest ? reinterpret_cast<PVOID>(highest) : nullptr;
    MEM_EXTENDED_PARAMETER alignment{};
    alignment.Type = MemExtendedParameterAddressRequirements;
    alignment.Pointer = &requirements;
    auto* reservation = new (std::nothrow) Reservation{};
    if (!reservation) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    PVOID base = nullptr;
    if (adopt) {
        // MEM_REPLACE_PLACEHOLDER: the title split this range out of its own placeholder; it
        // stays as it is and becomes mappable.
        MEMORY_BASIC_INFORMATION region{};
        if (!VirtualQuery(address, &region, sizeof(region)) || region.State != MEM_RESERVE
            || reinterpret_cast<uintptr_t>(region.BaseAddress) != requested || region.RegionSize < size) {
            delete reservation;
            SetLastError(ERROR_INVALID_ADDRESS);
            return nullptr;
        }
        base = address;
    } else {
        base = api.reserve(GetCurrentProcess(), begin ? reinterpret_cast<PVOID>(begin) : nullptr,
                           end - begin, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                           begin ? nullptr : &alignment, begin ? 0 : 1);
    }
    if (!base) {
        delete reservation;
        return nullptr;
    }

    Lock lock;
    const auto b = reinterpret_cast<uintptr_t>(base);
    // A range the title released with VirtualFree may come back: drop stale records over it.
    for (Reservation** link = &reservations; *link;) {
        if ((*link)->begin < b + (end - begin) && b < (*link)->end) {
            Reservation* stale = *link;
            *link = stale->next;
            delete stale;
        } else {
            link = &(*link)->next;
        }
    }
    *reservation = {b, b + (end - begin), page, protect, reservations, {}};
    reservations = reservation;
    return base;
}

} // namespace bx_xmem

// Diagnostics (off unless BX_XMEM_TRACE=1): one line per map call (address, count, first and last
// tag; Scatter: first and last slot too), up to 4000 calls.
bool xmem_trace_on() {
    static const bool on = [] {
        char v[4];
        const DWORD n = GetEnvironmentVariableA("BX_XMEM_TRACE", v, sizeof(v));
        return n > 0 && n < sizeof(v) && v[0] == '1';
    }();
    return on;
}
void trace_map(const char* kind, const void* first_address, const void* last_address, ULONG_PTR count,
               const ULONG_PTR* tags) {
    static LONG traced = 0;
    if (!xmem_trace_on() || InterlockedIncrement(&traced) > 4000) return;
    char detail[200];
    std::snprintf(detail, sizeof(detail), "%s va=%p..%p count=%llu tags=%llx..%llx", kind, first_address, last_address,
                  static_cast<unsigned long long>(count), tags ? static_cast<unsigned long long>(tags[0]) : 0ull,
                  tags ? static_cast<unsigned long long>(tags[count - 1]) : 0ull);
    bx_log_emit(BX_LOG_INFO, "xmem", "map_trace", detail);
}

// Authorized GDK documentation: XMemAllocatePhysicalPages(XMemFlags, NumberOfPages,
// PageArray), in 64 KB pages. XMEM_2MB_CLUSTERS is not implemented.
extern "C" BOOL WINAPI XMemAllocatePhysicalPages(uint64_t flags, PULONG_PTR num_pages,
                                               PULONG_PTR page_array) {
    if ((flags & mem_64k_pages) == mem_64k_pages) flags &= ~mem_64k_pages;   // 64 KB pages: the default
    if ((flags & ~(xmem_2mb_clusters | xmem_bandwidth_bits)) != 0 || !num_pages || !page_array
        || !valid_span(nullptr, *num_pages, small_page)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (flags & xmem_2mb_clusters) {
        BX_STUB_LOG("xmem.dll", "XMemAllocatePhysicalPages(XMEM_2MB_CLUSTERS)");
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    const SIZE_T size = small_page;

    Lock lock;
    const SIZE_T count = *num_pages;
    const ULONG_PTR first_tag = count <= kTagLimit / kFramesPerPage ? find_free_tags(blocks, count * kFramesPerPage) : 0;
    if (!first_tag
        || count > std::numeric_limits<SIZE_T>::max() / sizeof(Page)
        || count > std::numeric_limits<uint64_t>::max() / size) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    const uint64_t total_bytes = static_cast<uint64_t>(count) * size;
    if (!bx_xmem::try_reserve_physical(total_bytes)) {
        char detail[128];
        std::snprintf(detail, sizeof(detail), "XMemAllocatePhysicalPages flags=0x%llx pages=%llu exceeds the physical budget",
                      static_cast<unsigned long long>(flags), static_cast<unsigned long long>(count));
        bx_log_emit(BX_LOG_WARN, "xmem", "physical_budget_exceeded", detail);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }

    auto* entries = new (std::nothrow) Page[count]{};
    if (!entries) {
        bx_xmem::release_physical(total_bytes);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    // SEC_RESERVE: a view of the section is mapped inaccessible and committed afterwards
    // (commit_view). Mapped over a placeholder, a committed (SEC_COMMIT) section's view is first
    // made accessible as the placeholder's zeroed memory and only then replaced with the section,
    // and a thread touching the slot in between reads zeros, or writes into memory that is then
    // discarded (#754, test_xmem_lazy_map). A reserved section's view goes straight over the
    // inaccessible placeholder; committing it afterwards changes only its protection.
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                              static_cast<DWORD>(total_bytes >> 32),
                                              static_cast<DWORD>(total_bytes & 0xFFFFFFFFu), nullptr);
    if (!section) {
        const DWORD error = GetLastError();
        char detail[128];
        std::snprintf(detail, sizeof(detail), "CreateFileMappingW for %llu pages failed error=%lu",
                      static_cast<unsigned long long>(count), static_cast<unsigned long>(error));
        bx_log_emit(BX_LOG_WARN, "xmem", "physical_pages_failed", detail);
        delete[] entries;
        bx_xmem::release_physical(total_bytes);
        SetLastError(error);
        return FALSE;
    }
    auto* block = new (std::nothrow) PageBlock{first_tag, count, size, count, section, entries, blocks};
    if (!block) {
        CloseHandle(section);
        delete[] entries;
        bx_xmem::release_physical(total_bytes);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    for (SIZE_T i = 0; i < count; ++i) entries[i] = {block, true, false};

    blocks = block;
    for (SIZE_T i = 0; i < count; ++i) page_array[i] = first_tag + i * kFramesPerPage;
    if (xmem_trace_on()) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "allocate flags=0x%llx count=%llu tags=%llx..%llx",
                      static_cast<unsigned long long>(flags), static_cast<unsigned long long>(count),
                      static_cast<unsigned long long>(first_tag),
                      static_cast<unsigned long long>(first_tag + (count - 1) * kFramesPerPage));
        bx_log_emit(BX_LOG_INFO, "xmem", "alloc_trace", detail);
    }
    return TRUE;
}

// XMemFreePhysicalPages(NumberOfPages, PageArray). The GDK declares PageArray _In_reads_, so it is
// never written. Unknown or duplicate tags fail with ERROR_INVALID_PARAMETER without changing
// live views.
static BOOL free_pages_locked(ULONG_PTR count, PULONG_PTR page_array, ChangedRanges* changed);

extern "C" BOOL WINAPI XMemFreePhysicalPages(ULONG_PTR count, PULONG_PTR page_array) {
    if (xmem_trace_on() && page_array && count) {
        char detail[160];
        std::snprintf(detail, sizeof(detail), "free count=%llu tags=%llx..%llx", static_cast<unsigned long long>(count),
                      static_cast<unsigned long long>(page_array[0]), static_cast<unsigned long long>(page_array[count - 1]));
        bx_log_emit(BX_LOG_INFO, "xmem", "free_trace", detail);
    }
    if (!page_array || !valid_span(nullptr, count, small_page)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    RemapExclusive remap;
    ChangedRanges changed;
    BOOL ok = FALSE;
    {
        Lock lock;
        ok = free_pages_locked(count, page_array, &changed);
    }
    tell_listener(changed);
    return ok;
}

// The body of XMemFreePhysicalPages, with memory_lock held. Every page slot it unmaps is added to
// `changed`.
static BOOL free_pages_locked(ULONG_PTR count, PULONG_PTR page_array, ChangedRanges* changed) {
    SIZE_T validated = 0;
    for (; validated < count; ++validated) {
        Page* page = find_page(page_array[validated]);
        if (!page || page->releasing) break;
        page->releasing = true;
    }
    if (validated != count) {
        for (SIZE_T i = 0; i < validated; ++i) find_page(page_array[i])->releasing = false;
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    for (auto at = views.begin(); at != views.end();) {
        const auto freed = [&](const Page* page, uintptr_t page_at) {
            if (page->releasing) changed->emplace_back(page_at, page_at + small_page);
            return page->releasing;
        };
        if (!drop_pages(at, freed)) {
            const DWORD error = GetLastError();
            for (SIZE_T i = 0; i < count; ++i) find_page(page_array[i])->releasing = false;
            SetLastError(error);
            return FALSE;
        }
    }

    for (SIZE_T i = 0; i < count; ++i) {
        Page* page = find_page(page_array[i]);
        page->allocated = false;
        --page->block->live;
    }
    for (PageBlock** link = &blocks; *link;) {
        PageBlock* block = *link;
        if (block->live) {
            link = &block->next;
        } else {
            *link = block->next;
            delete_block(block);
        }
    }
    bx_xmem::release_physical(static_cast<uint64_t>(count) * small_page);
    return TRUE;
}

// XMemMapPhysicalPages(VirtualAddress, NumberOfPages, PageArray). The address must lie in an
// XMemVirtualAlloc(MEM_RESERVE | MEM_64K_PAGES, XMEM_MAPPABLE) reservation. A NULL address is a
// BetterXen extension (see map_unreserved); a span mapped that way is unmapped as a whole.
extern "C" PVOID WINAPI XMemMapPhysicalPages(PVOID address, ULONG_PTR count, PULONG_PTR page_array) {
    if (count) trace_map("map", address, static_cast<BYTE*>(address) + (count - 1) * small_page, count, page_array);
    if (!valid_span(address, count, small_page)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return nullptr;
    }
    if (!have_placeholder_api()) return nullptr;
    RemapExclusive remap;
    auto* base = static_cast<BYTE*>(address);
    const auto begin = reinterpret_cast<uintptr_t>(address);
    PVOID result = nullptr;
    bool changed = false;   // the range may show other memory now, also when the call failed part way
    {
        Lock lock;
        if (address) {
            if (Reservation* reservation = find_reservation(begin, begin + count * small_page)) {
                changed = true;
                result = map_reserved(reservation, base, count, page_array);
            } else if (!page_array) {
                changed = true;
                result = unmap_span(base, count, small_page);
            } else {
                SetLastError(ERROR_INVALID_PARAMETER);
            }
        } else if (!page_array) {
            SetLastError(ERROR_INVALID_PARAMETER);
        } else {
            result = map_unreserved(count, page_array);
        }
    }
    if (changed) tell_listener({{begin, begin + count * small_page}});
    return result;
}

// XMemMapPhysicalPagesScatter(VirtualAddressArray, NumberOfPages, PageArray): parallel arrays of
// 64 KB slots in XMEM_MAPPABLE reservations and page tags. A NULL `page_array`, or a 0 tag,
// unmaps the slot. All entries are checked before any is changed.
static BOOL scatter_impl(PVOID* addresses, ULONG_PTR count, PULONG_PTR page_array);
static BOOL scatter_locked(PVOID* addresses, ULONG_PTR count, PULONG_PTR page_array, ChangedRanges* changed);

extern "C" BOOL WINAPI XMemMapPhysicalPagesScatter(PVOID* addresses, ULONG_PTR count,
                                                  PULONG_PTR page_array) {
    const BOOL ok = scatter_impl(addresses, count, page_array);
    if (!ok) {
        const DWORD error = GetLastError();
        static LONG logged = 0;
        if (InterlockedIncrement(&logged) <= 32) {
            // The first entry that is not a mappable 64 KB slot or names an unknown page.
            ULONG_PTR bad = count;
            for (ULONG_PTR k = 0; addresses && k < count; ++k) {
                const auto slot = reinterpret_cast<uintptr_t>(addresses[k]);
                Lock lock;
                const bool slot_ok = slot % small_page == 0 && find_reservation(slot, slot + small_page);
                const bool page_ok = !page_array || !page_array[k] || find_page(page_array[k]);
                if (!slot_ok || !page_ok) { bad = k; break; }
            }
            char detail[200];
            std::snprintf(detail, sizeof(detail), "scatter of %llu slots failed error=%lu; first bad entry %llu: slot %p tag 0x%llx",
                          static_cast<unsigned long long>(count), static_cast<unsigned long>(error),
                          static_cast<unsigned long long>(bad), bad < count ? addresses[bad] : nullptr,
                          bad < count && page_array ? static_cast<unsigned long long>(page_array[bad]) : 0ull);
            bx_log_emit(BX_LOG_WARN, "xmem", "scatter_failed", detail);
        }
        SetLastError(error);
    }
    return ok;
}

static BOOL scatter_impl(PVOID* addresses, ULONG_PTR count, PULONG_PTR page_array) {
    if (addresses && count) trace_map("scatter", addresses[0], addresses[count - 1], count, page_array);
    if (!addresses || !count) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }
    if (!have_placeholder_api()) return FALSE;
    RemapExclusive remap;
    ChangedRanges changed;
    BOOL ok = FALSE;
    {
        Lock lock;
        ok = scatter_locked(addresses, count, page_array, &changed);
    }
    tell_listener(changed);
    return ok;
}

// The body of the scatter call, with memory_lock held. Every run it touches is added to `changed`.
static BOOL scatter_locked(PVOID* addresses, ULONG_PTR count, PULONG_PTR page_array, ChangedRanges* changed) {
    for (ULONG_PTR i = 0; i < count; ++i) {
        const auto slot = reinterpret_cast<uintptr_t>(addresses[i]);
        Reservation* reservation = slot % small_page == 0 ? find_reservation(slot, slot + small_page) : nullptr;
        if (!reservation || (page_array && page_array[i] && !find_page(page_array[i]))) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        if (reservation->page != small_page) {
            BX_STUB_LOG("xmem.dll", "XMemMapPhysicalPagesScatter(MEM_2MB_PAGES)");
            SetLastError(ERROR_NOT_SUPPORTED);
            return FALSE;
        }
    }
    // Entries whose slots and pages both advance by one form a run, unmapped and mapped at once.
    for (ULONG_PTR i = 0; i < count;) {
        auto* slot = static_cast<BYTE*>(addresses[i]);
        const auto begin = reinterpret_cast<uintptr_t>(slot);
        const ULONG_PTR tag = page_array ? page_array[i] : 0;
        Reservation* reservation = find_reservation(begin, begin + small_page);
        ULONG_PTR j = i + 1;
        while (j < count && reinterpret_cast<uintptr_t>(addresses[j]) == begin + (j - i) * small_page &&
               find_reservation(begin, begin + (j - i + 1) * small_page) == reservation &&
               (tag ? page_array[j] == tag + (j - i) * kFramesPerPage && find_page(page_array[j]) &&
                          follows(find_page(page_array[j - 1]), find_page(page_array[j]))
                    : !(page_array && page_array[j]))) {
            ++j;
        }
        changed->emplace_back(begin, begin + (j - i) * small_page);
        if (!unmap_range(begin, begin + (j - i) * small_page)) return FALSE;
        if (tag) {
            View* view = map_run(reservation, find_page(tag), j - i, slot, reservation->protect);
            if (!view) return FALSE;
            publish(view);
        }
        i = j;
    }
    return TRUE;
}

namespace bx_xmem {

void notify_mapping_changed(uintptr_t begin, uintptr_t end) {
    if (end > begin) tell_listener({{begin, end}});
}

} // namespace bx_xmem

extern "C" void bx_xmem_set_mapping_listener(bx_xmem_mapping_listener_t listener) {
    mapping_listener.store(listener);
}

extern "C" uint64_t bx_xmem_map_range(uint64_t va, uint64_t size) {
    return bx_xmem::map_untouched(static_cast<uintptr_t>(va), static_cast<size_t>(size));
}

extern "C" void bx_xmem_remap_guard_enter(void) {
    AcquireSRWLockShared(&remap_lock);
}

extern "C" void bx_xmem_remap_guard_leave(void) {
    ReleaseSRWLockShared(&remap_lock);
}

extern "C" int bx_xmem_query_region(uint64_t va, bx_xmem_region_info_t* out_info) {
    if (!out_info) return 0;

    Lock lock;
    auto at = views.upper_bound(va);
    if (at != views.begin()) {
        const View* view = std::prev(at)->second;
        if (va < view_end(view)) {
            // Reported per 64 KB page, as when every page had its own view.
            const SIZE_T index = (va - view_begin(view)) / small_page;
            const uintptr_t base = view_begin(view) + index * small_page;
            const SIZE_T size = view->page->block->size;
            if (!view->mapped) {
                // Recorded, mapped on first touch: reported as the mapping it stands for.
                *out_info = {base, size, size, view->protect, MEM_MAPPED, page_tag(view->page + index)};
                return 1;
            }
            MEMORY_BASIC_INFORMATION region{};
            if (!VirtualQuery(reinterpret_cast<void*>(base), &region, sizeof(region))
                || region.AllocationBase != view->address || region.Type != MEM_MAPPED) {
                return 0;
            }
            *out_info = {base, size, size, region.Protect, region.Type, page_tag(view->page + index)};
            return 1;
        }
    }
    return 0;
}
