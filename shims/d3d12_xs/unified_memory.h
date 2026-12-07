#pragma once

/*
 * Unified title memory (#817): a host buffer for title memory that IS that memory.
 *
 * On the console a buffer a title places at an address is the memory at that address: the GPU
 * reads what the CPU wrote and the CPU reads what the GPU wrote, with no copy. Under translation
 * by copy (ADR 0009, placed_x.cpp) each such buffer is a second copy, made at creation and kept
 * in step by rules that guess when to copy. Where the host can wrap existing memory in a buffer,
 * this module does that instead.
 *
 * The cover. A host that wraps memory does so in whole pages, and a title's buffers are small and
 * start anywhere (on the target build: a median of 1 KiB, at 16-byte boundaries). So a host
 * buffer spans the cover of the title's range, the 64 KiB pages it touches, and the title's range
 * starts some bytes into it. Everything that names the title's range to the host adds that offset.
 *
 * The host call is ID3D12Device13::OpenExistingHeapFromAddress1(address, size) with a buffer placed
 * on the heap it returns. It takes the title's addresses as they are, whatever pool pages lie
 * behind them (a title maps pool pages to GPU addresses in any order). Whether the host has it is
 * found by trying it once on this layer's own memory, never by the host's name. Mullion has it
 * since its commit c34bbc3c0.
 *
 * Two kinds of host buffer are made:
 *   - one of its own for each buffer the title places (bx_unified_buffer): the title's resource
 *     object is that host buffer, and it lives as long as the title keeps the resource;
 *   - covers kept here (bx_unified_cover), for views of memory and for memory bound by address.
 *     A title makes views of the same memory over and over, with other shapes and from other
 *     addresses, and never says when it has finished with one. A cover is therefore shared by
 *     every view and binding that lies in it and is kept until the memory under it changes:
 *     making another view never takes a buffer away from an earlier one.
 *
 * A wrapped range is wrapped at the pages it shows at that moment: when the title maps other pages
 * there or releases them, xmem says so (bx_xmem_set_mapping_listener) and the buffer is dropped.
 *
 * On by default where the host can do it; BX_UNIFIED_MEMORY=0 turns it off. Off, or on a host
 * that cannot, every caller falls back to the copy it made before, and says why in the
 * `unified_memory` log event.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>

/* Once per host device: finds out whether the host can wrap memory, reads the switch, registers
   the mapping listener and logs the outcome. */
void bx_unified_init(ID3D12Device* host);

/* The switch is on and the host can wrap memory. */
bool bx_unified_enabled();

/* A host buffer of the caller's own over the title range [va, va + size), spanning the 64 KiB
   pages the range touches. `keep` is called with the new buffer and where the range starts in it,
   while the title's mappings of the range cannot change (xmem's remap guard is held): what it
   records there is told of every later change by bx_xbox_placed_mapping_changed. It must not call
   XMem functions; when it returns false the buffer is released. The host calls that make the
   buffer run without the guard (#879); when the title's mapping of the range changes meanwhile,
   the buffer is not kept and this fails like any refusal. Returns true when `keep` took the
   buffer (one reference, the caller's). On failure the reason is counted and logged. */
using bx_unified_keep_t = bool (*)(void* context, ID3D12Resource* host, uint64_t bias);
bool bx_unified_buffer(uint64_t va, uint64_t size, D3D12_RESOURCE_FLAGS flags, bx_unified_keep_t keep, void* context);

/* A view counts whole elements from the start of the buffer it is made on, so a buffer for a view
   of `element`-byte elements at `va` must start a whole number of elements before `va`. The host
   wraps memory from a 16 KiB host page: such a buffer starts at the 64 KiB page of `va` when that
   fits, and otherwise at the nearest earlier host page that does. False when no start within
   1 MiB fits: an element size with a factor of 32 or more at an address that is not a multiple
   of that factor. */
bool bx_unified_view_fits(uint64_t va, UINT element);

/* A buffer kept by this module that holds [va, va + size) and starts a whole number of
   `element`-byte elements before `va` (anywhere when `element` is 0): for a view of the memory, or
   for memory bound by address. `*host` is the buffer and `*offset` is where `va` lies in it. The
   caller takes no reference: the buffer is kept here until the title maps other pages under the
   range or frees it, and is released some submissions after that. `earlier_start` false: only a
   buffer that starts at a 64 KiB page will do. False when the range cannot be wrapped (counted and
   logged) or no start fits the element size. A copy may exclude its other operand so that the
   two roles are represented by distinct host resources. */
bool bx_unified_cover(uint64_t va, uint64_t size, UINT element, bool earlier_start, ID3D12Resource** host, uint64_t* offset,
                      ID3D12Resource* exclude = nullptr);

/* The host GPU address of title address `va`, for [va, va + size) bound by address (vertex, index
   and root buffers): bx_unified_cover without an element size. */
bool bx_unified_gpu_va(uint64_t va, uint64_t size, D3D12_GPU_VIRTUAL_ADDRESS* host);

/* The host GPU address of `va` in a buffer this module already keeps, if there is one. Makes none. */
bool bx_unified_find_gpu_va(uint64_t va, D3D12_GPU_VIRTUAL_ADDRESS* host);

/* Per queue submission: releases buffers dropped long enough ago and logs the counters. */
void bx_unified_note_submission();

/* placed_x.cpp: the title memory at [begin, end) changed (remapped, unmapped or freed): placed
   buffers made by bx_unified_buffer over it are marked stale, and the range is recorded so that
   copies of memory the title has freed are released. Called from the mapping listener, which is
   registered whether or not unified memory is on; it must not call XMem functions. */
extern "C" void bx_xbox_placed_mapping_changed(uint64_t begin, uint64_t end);
