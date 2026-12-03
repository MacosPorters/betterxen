# Unified memory: what d3d12_xs copies today, and a copy-free path

> **Note (2026-12-03):** D3DMetal is no longer supported ([ADR 0012](../adr/0012-mullion-replaces-d3dmetal.md)). Its measurements are kept here as the comparison that decision rests on.

Apple Silicon, like the console, gives the CPU and GPU one pool of memory. A title therefore
expects the GPU to read the memory it writes, at the address it wrote it, with no copy. Under
D3DMetal this note covers four things:

- why `d3d12_xs` copies today;
- how much it copies, measured with the `title_copy_bytes` counters;
- what a copy-free path would look like;
- what that path would and would not save.

It is a design note for the Playable stage, which owns performance
([roadmap](../roadmap.md): "memory copies removed where the host allows"). Nothing here
changes behaviour.

## What D3DMetal allows (#473)

Three independent probes on M4 and M5 Macs, all CrossOver 26.3 with D3DMetal 3.0, found:

- **Title memory cannot be wrapped.** `OpenExistingHeapFromAddress` and
  `OpenExistingHeapFromFileMapping` return `E_NOTIMPL`. The adapter reports
  `UMA=0` and `CacheCoherentUMA=0`, even though the hardware is unified.
- **D3DMetal's own memory is shared.** CUSTOM heaps with `WRITE_BACK` or `WRITE_COMBINE` at
  `L0` are created. A persistent `Map` of them is coherent both ways after a fence.
  A 1 GiB heap grows the process footprint by 1 GiB once, and the GPU reading all of it
  makes no second copy.
- **Dirty pages cost nothing at submit.** Dirtying 0 or all 65,536 pages of a 256 MiB heap
  adds no measurable time to submit and fence (0.2–0.5 ms either way).
- **Textures stay opaque.** A texture with `UNKNOWN` layout has no CPU pointer.

So the only copy-free direction is **inverted ownership**: D3D12 allocates the memory, and the
title is handed a pointer into it. Copying from the title's own allocations cannot be avoided
for anything the title allocated before such a pool existed, nor for textures.

## Where d3d12_xs copies

Every path below goes through `shims/d3d12_xs`, and the `title_copy_bytes` counter named in
backticks counts it:

| Path | When | Counter |
|---|---|---|
| Placed or bound buffer gets a host copy (`make_shadow`) | once per resource or bound range | `shadow_create` |
| VB/IB/root ranges bound from title memory (`bx_xbox_refresh_bound_memory`) | every submit, whole range, no dirty check | `bound_refresh` |
| Persistently mapped buffers (`bx_xbox_sync_mapped_buffers`) | every submit, whole allocation, up to 16 MB | `mapped_sync` |
| `Map` read range, host to title | per `Map` | `map_read` |
| `Unmap` written range, title to host | per `Unmap` | `unmap_write` |
| Texture contents for translated draws (`bx_xbox_texture_contents`) | first use, then when a sampled hash changes | `texture_upload` |
| Constant buffers into the upload ring (`constant_copy`) | every submit, per descriptor entry | `constant_copy` |
| Rect-list vertices into the upload ring | every rect-list draw | `rect_list` |

Two related facts:

- **Committed resources are allocated twice.** Each one is a host resource plus an
  `XMemAlloc` the size of its console allocation. A mapped 4 KiB upload buffer is synced as
  its whole allocation: 64 KiB in `test_d3d12_title_copy_counters`.
- **Placed textures get one host texture each.** Lazy reserved textures
  (`BX_LAZY_TEXTURES`) already map memory only on first use.

## Measured on the target build

Apple M5, 32 GB, macOS 27.2.1, CrossOver 26.3, D3DMetal. `main` f0a45544 plus the
counters. Offline run protocol, Series X profile, `BX_CONSOLE_SHADERS=1`, no input, 120 s,
one run. The menu sets a 33.3 ms frame interval and holds 29–30 fps.

| Counter | Total at 112 s | Steady state (78–112 s) |
|---|---|---|
| `shadow_create` | 1,119.5 MB, all within the first 27 s | 0 |
| `bound_refresh` | 4,634.7 MB | 47.4 MB/s, about 1.6 MB per frame, 0.79 MB per submit |
| `unmap_write` | 200.9 MB | 2.0 MB/s |
| `map_read` | 60.3 MB | 0.6 MB/s |
| `constant_copy` | 61.0 MB | 0.6 MB/s |
| `rect_list` | 0.6 MB | under 0.1 MB/s |
| `mapped_sync` | 0 | 0 |
| `texture_upload` | 0 | 0 (the textures these draws read are render targets, which are not copied) |

**What this says:**

- **Bandwidth is not the menu's problem.** Steady-state copying is about 50 MB/s, a tiny
  fraction of what an M-series memory system moves, and the menu already runs at the rate it
  asks for.
- **Memory footprint is the larger cost.** 1.12 GB of host copies duplicate title memory that
  stays allocated. Committed resources are doubled too. The World stage's memory gate
  (16 GB tier) is where this matters first.
- **The work runs on the submitting thread.** `bound_refresh` copies whole ranges at every
  submit, so its cost grows with what a scene binds, not with what it changes.

These numbers are for one run of the menus only. Gameplay may bind far more.

## Copy-free path, in phases

Each phase is its own pull request with a conformance test, and is measured with these
counters before and after.

1. **Shared pool in d3d12_xs.**
   - `d3d12_xs` keeps a pool of CUSTOM `WRITE_BACK` `L0` heaps, each with one persistently
     mapped buffer; `vmem.cpp` already does this for its backing heap (#464).
   - It exports `bx_d3d12_alloc_shared` and `bx_d3d12_free_shared` through an `[ABI]` pull
     request.
   - xmem serves GPU-visible title allocations from that pool when it exists, selected by
     their `XALLOC` attributes. Before the device exists, or when the pool is exhausted, it
     falls back to today's path.
2. **No refresh for pool memory.**
   - `make_shadow` and `bx_xbox_bind_title_memory` recognise an address inside the pool and
     use its buffer and offset directly. No host copy is made.
   - `bx_xbox_refresh_bound_memory` and `bx_xbox_sync_mapped_buffers` skip such ranges. The
     title's writes are already in the memory the GPU reads.
   - Committed buffers on UPLOAD and READBACK heaps can take their console allocation from the
     pool instead of a second `XMemAlloc`.
3. **Dirty tracking for the rest** (ADR 0009). Ranges outside the pool are copied only when
   write-watch reports a written page. Write-watch sees CPU writes at 4 KiB, but not GPU
   writes, since `IsolatedMMU=0`.

**Constraints to carry into phase 1:**

- **Alignment.** The CPU address of a mapped heap may miss 64 KiB alignment, while console
  allocations assume it, so the pool has to sub-allocate at aligned offsets.
- **Retained memory.** D3DMetal keeps a 256 MiB internal pool and holds freed memory after
  `Release`, so the pool should grow in large heaps and reuse them, not free them back.
- **Physical page aliasing stays on today's path.** xmem's physical pages
  (`XMemMapPhysicalPages`, one file-mapping section per call, mapped at several addresses)
  cannot come from a D3D12 heap.
- **Textures keep their copies.** Only linear (`layout 0x100`) placed textures could in
  principle read from a buffer, and that is out of scope here.

**What it would not change:** frame rate in today's menus, texture uploads, and anything the
title allocates before the device is created.

## Open questions for a maintainer

- Whether xmem may depend on `d3d12_xs` at all. Today it does not, and the pool would need a
  late-bound hook rather than an import.
- Which `XALLOC` memory types should come from the pool: all GPU-visible ones, or only those
  the title marks for CPU write and GPU read.
- Whether phase 1 should wait for gameplay measurements, where binding volume may be very
  different from the menus.
