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
 * starts `bias` bytes into it. Everything that names the title's buffer to the host adds the bias.
 *
 * The host call is ID3D12Device13::OpenExistingHeapFromAddress1(address, size) with a buffer placed
 * on the heap it returns. It takes the title's addresses as they are, whatever pool pages lie
 * behind them (a title maps pool pages to GPU addresses in any order). Whether the host has it is
 * found by trying it once on this layer's own memory, never by the host's name. D3DMetal 3.0
 * does not; Mullion does since its commit c34bbc3c0.
 *
 * A wrapped range is wrapped at the pages it shows at that moment: when the title maps other pages
 * there or releases them, xmem says so (bx_xmem_set_mapping_listener) and the buffer is dropped.
 *
 * BX_UNIFIED_MEMORY=1 turns this on where the host can do it. Off (the default until the target
 * build has been compared both ways), or on a host that cannot, every caller falls back to the
 * copy it made before, and says why in the `unified_memory` log event.
 */
#include <windows.h>
#include <d3d12.h>

#include <cstdint>

/* Once per host device: finds out whether the host can wrap memory, reads the switch, registers
   the mapping listener and logs the outcome. */
void bx_unified_init(ID3D12Device* host);

/* The switch is on and the host can wrap memory. */
bool bx_unified_enabled();

/* A host buffer of the caller's own over the title range [va, va + size). On success `*host` is a
   new buffer (one reference, the caller's) spanning the range's cover, and `*bias` is where the
   range starts in it. On failure nothing is returned and the reason is counted. */
bool bx_unified_buffer(uint64_t va, uint64_t size, D3D12_RESOURCE_FLAGS flags, ID3D12Resource** host, uint64_t* bias,
                       UINT element = 0);

/* A view counts whole elements from the start of the buffer it is made on, so a buffer made for a
   view of `element`-byte elements at `va` must start a whole number of elements before `va`. The
   host wraps memory from a 16 KiB host page boundary: the buffer starts at the 64 KiB page of `va`
   when that fits, and otherwise at the nearest earlier host page that does (bx_unified_buffer with
   `element`; the memory from there must be mapped). False when no start within 1 MiB fits: a
   stride with a factor of 32 or more at an address that is not a multiple of it. */
bool bx_unified_view_fits(uint64_t va, UINT element);

/* The host GPU address of title address `va`, for [va, va + size) bound by address (vertex, index
   and root buffers, constant buffers). The buffer behind it is kept here until the memory under
   it changes. False when the range cannot be wrapped. */
bool bx_unified_gpu_va(uint64_t va, uint64_t size, D3D12_GPU_VIRTUAL_ADDRESS* host);

/* Per queue submission: releases buffers dropped long enough ago and logs the counters. */
void bx_unified_note_submission();

/* placed_x.cpp: the title memory at [begin, end) changed under placed buffers made by
   bx_unified_buffer. Called from the mapping listener. */
extern "C" void bx_xbox_placed_mapping_changed(uint64_t begin, uint64_t end);
