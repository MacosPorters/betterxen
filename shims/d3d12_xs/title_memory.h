// Whether title memory can be read or written, for checks made before d3d12_xs copies from or
// into it.
//
// xmem maps a page of an XMEM_MAPPABLE reservation when it is first touched (#754): until then
// the page is still the reservation's placeholder, and VirtualQuery reports it reserved, not
// committed. Any instruction that reads or writes it, d3d12_xs's own copies included, faults into
// xmem's handler, which maps the page and resumes. So a page counts as present when it is
// committed with a fitting protection, or when xmem reports it mapped (bx_xmem_query_region).
// These checks map nothing: the copy that follows maps only what it touches.
#pragma once

#include <cstdint>

// Every byte of [address, address + size) is present and readable (or, with `write`, writable).
bool bx_title_memory_present(uint64_t address, uint64_t size, bool write = false);

// How many bytes from `address` are present and readable, up to `limit`, within the one region
// (or xmem page) that holds `address`.
uint64_t bx_title_memory_readable_extent(uint64_t address, uint64_t limit);

// Bytes d3d12_xs moves between title memory and host resources, one counter per path. They show
// what the copy-free path saves (unified_memory.h): on a host that cannot wrap title memory, or
// for a range it cannot share, every byte the GPU reads from it goes through one of these).
enum class BxTitleCopy : unsigned {
    ShadowCreate,   // a placed or bound buffer's host copy, filled once when it is made
    BoundRefresh,   // VB/IB/root ranges bound from title memory, copied again at every submit
    MappedSync,     // pages the CPU changed in buffers the title keeps mapped, at every submit and Map
    MapRead,        // host to title, for the read range of a Map
    UnmapWrite,     // title to host, for the written range of an Unmap
    TextureUpload,  // texture contents read from title memory for a translated draw
    ConstantCopy,   // constant buffers copied into the upload ring at submit
    RectList,       // rect-list vertices expanded into the upload ring, per draw
    Count,
};

void bx_title_copy_count(BxTitleCopy path, uint64_t bytes);

// Called once per ExecuteCommandLists. Logs `title_copy_bytes` (running totals) at submissions
// 1, 2, 4, ... 1024 and every 1024th after that.
void bx_title_copy_note_submission();
