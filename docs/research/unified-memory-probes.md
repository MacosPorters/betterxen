# Unified memory probes (Milestone 0)

> **Note (2026-12-03):** D3DMetal is no longer supported ([ADR 0012](../adr/0012-mullion-replaces-d3dmetal.md)). Its measurements are kept here as the comparison that decision rests on.

Can title memory and GPU memory be the same pages under CrossOver and D3DMetal? These are the
results of six synthetic probes, which use no title and no GDK material, and of one measured run of
the target build (P4).

- **Host:** one Apple Silicon Mac with 16 GB, macOS 27.2, CrossOver 26.3 with D3DMetal 3.0,
  Rosetta 2, run on 2026-12-02 in a bottle with the `d3dmetal` backend.
- **Evidence class:** local implementer runs, not independently reproduced. They describe this
  host and these versions, not D3DMetal or macOS in general.
- **Sources:** `tools/probes/unified-memory/` (`build.sh`, `p1_alias.cpp`, `p2_heap.cpp`,
  `p3_tiles.cpp`, and the helper pair `bx_host.c` / `bx_host_unix.c`).
- **Target build:** P4 is one run of the target build; its figures are for that run only.

## How the probes run

`build.sh` builds a Wine builtin pair: `x86_64-windows/bx_host.dll` (mingw, stamped
`Wine builtin DLL` after the DOS header) and `x86_64-unix/bx_host.so` (x86_64 Mach-O exporting
`__wine_unix_call_funcs`). Two things are needed for Wine to load the native half:

- the directory holding both subdirectories is on `WINEDLLPATH` (CrossOver's `bin/wine` applies
  `--env` after it sets its own value, so the default entries must be repeated);
- a copy of the stamped DLL lies where the Windows search finds it (beside the program). Without
  a file there the loader never looks for a builtin: the first attempt failed with error 126.

```sh
tools/probes/unified-memory/build.sh
OUT=$PWD/target/unified-memory-probes; cp $OUT/x86_64-windows/bx_host.dll $OUT/
CX=/Applications/CrossOver.app/Contents/SharedSupport/CrossOver
$CX/bin/wine --bottle <bottle> --env "CX_GRAPHICS_BACKEND=d3dmetal \
  WINEDLLPATH=$OUT:$CX/lib/wine/x86_64-windows:$CX/lib/wine/i386-windows:$CX/lib/wine" $OUT/p1_alias.exe
```

## P1: one page, seen by the CPU at a title-style address and by the GPU

A 64 MiB heap (`CUSTOM`, `L0`, `WRITE_BACK`) with one placed buffer over it, mapped. A 64 KiB
section view is made the way `xmem` makes them (placeholder, `MapViewOfFile3`, commit), then the
native half maps a heap page over it with `mach_vm_remap` (shared, fixed, overwrite). 20 of 20
checks passed:

| Check | Result |
| --- | --- |
| Native half reached from a mingw DLL through Wine's unix call | yes |
| Process page size / host page size | 4 KiB / 16 KiB |
| Heap base alignment | 16 KiB (not 64 KiB) |
| `mach_vm_remap` over the view | success, read-write |
| CPU write through the view, then GPU copy out | same bytes, 8 of 8 rounds, no `Map`/`Unmap` |
| GPU copy in, then CPU read through the view | same bytes, 8 of 8 rounds |
| `ReadFile` into the view | succeeds; bytes are in the heap page |
| `VirtualProtect` to no access and back | honoured; bytes intact |
| `VirtualQuery` on the view | still a committed mapped view |
| A second view of the same heap page | shows the first view's writes |
| Cost of one overlay | 1.4 microseconds (10,000 overlays) |
| `UnmapViewOfFile2` preserving the placeholder | slot inaccessible again; heap page keeps its bytes |
| Mapping the section there again | shows the section's own bytes |

## P2: how heaps behave and what they cost

- **Placement granularity is 256 bytes.** A buffer placed at a heap offset that is a multiple of
  256 (tested 64 KiB, 4 KiB and 256 bytes past a 64 KiB boundary) reads the heap's bytes at that
  offset. Offsets of 16 and 4 bytes are accepted but the buffer does not start at those bytes.
- **Heaps come out of 256 MiB pools that are counted whole and not given back.** Ten 64 MiB heaps
  made in turn, each touched in full and used once by the GPU, moved the process footprint by
  +28, +28, +28, +285, +285, +285, +541, +541, +541, +797 MiB. Touching or using a heap changed
  nothing by itself. After releasing all ten the footprint was still +769 MiB.
- **A small committed buffer costs about 1.7 KiB.** 50,000 committed 240-byte buffers, each mapped
  and written, added 85 MiB. Releasing them left 26 MiB.

Not tested: shader views (`FirstElement`) on a heap-wide buffer, which need a shader.

## P3: texture tiles on a CPU-visible heap

The device reports `TiledResourcesTier` 2 and `ResourceHeapTier` 2.

| Check | Result |
| --- | --- |
| `UpdateTileMappings` of a reserved texture onto scattered, descending tiles of the CPU-visible heap | texels land in exactly the 16 named heap tiles, visible through the heap-wide buffer |
| Reserved buffer, 16 tiles mapped to scattered heap tiles | reads the bytes the CPU wrote into those tiles |
| A tile unmapped again | reads zero |
| **BC1**: how blocks lie in a 64 KiB tile | plain 8-byte blocks; each tile holds only its own 512x256 texels; order (0,0) (1,0) (0,1) (1,1) (2,0) ... (Morton, x in the low bit) |
| **BC1**: second reserved texture on the same heap tiles | reads the same blocks |
| **BC1**: one block written into the heap tile by the CPU | is what the texture reads there |
| **RGBA8**: how texels lie in a tile | not plain texels (no tile held only its own texels) |
| **RGBA8**: second reserved texture on the same heap tiles | does **not** read the same texels (all differ) |
| **RGBA8**: CPU overwrite of one heap tile | changes that tile of the texture and no other |
| 1024x1024 BC7, 11 mips | 256x256 tiles; mips 0 to 2 standard (16, 4, 1 tiles); 8 packed mips in 1 tile |
| 1024x1024 BC1, 11 mips | 512x256 tiles; mips 0 to 1 standard (8, 2 tiles); 9 packed mips in 1 tile |

Reading of the RGBA8 rows (an inference, not tested further): this host stores such textures in an
encoded form whose description is kept per texture, so their tiles cannot be shared or written as
plain texels. Block-compressed textures do not have that property.

## P5 and P6: what unused textures cost

A first version of this probe (`p5_small_textures.cpp`) created textures and read the footprint
without submitting any GPU work, and found a few KiB per texture. That was misleading: D3DMetal
makes the pools behind its allocations resident at the next GPU submission. `p6_targets.cpp` adds
one unrelated submission (a 16-byte buffer copy) and runs each case in a process of its own, since
pools are kept and reused. Textures are committed, created and never used:

| Never-used textures | Host-reported total | Footprint at creation | After one unrelated GPU submission |
| --- | --- | --- | --- |
| 30 x 3840x2160 render-target BGRA8 | 971 MiB | +0 MiB | +1,291 MiB |
| 30 x 3840x2160 unordered-access RGBA8 | 956 MiB | +0 MiB | +1,044 MiB |
| 30 x 3840x2160 depth D32 | 971 MiB | +0 MiB | +1,300 MiB |
| 30 x 3840x2160 plain RGBA8 | 971 MiB | +0 MiB | +1,281 MiB |
| 10,000 x 16x4 RGBA16F | 625 MiB | +25 MiB | +282 MiB |
| 10,000 x 128x128 BC1 | 625 MiB | +25 MiB | +281 MiB |
| 10,000 x 64x64 BC7 | 625 MiB | +25 MiB | +281 MiB |

A texture that is never used still costs its size once the GPU runs anything, rounded up to whole
256 MiB pools. Ten thousand small textures fit one pool, about 28 KiB each, less than the 64 KiB
the host reports for each. Releasing them returned nothing in the same process.

## P7: GPU-written textures as reserved resources

`p7_reserved_targets.cpp`, one case per process:

| Check | Render target BGRA8 | Depth D32 | Unordered access RGBA8 |
| --- | --- | --- | --- |
| 30 reserved, unmapped 3840x2160 textures after an unrelated GPU submission | -13 MiB | -12 MiB | -27 MiB |
| Reserved 1024x1024 texture created and all tiles mapped to a heap | yes | yes | yes |
| Written and read back, 1,048,576 texels | cleared as a target: all correct | cleared as depth: all correct | copied in and out: all correct |

Not tested: shader writes into a reserved unordered-access texture (the probe has no compute
shader), and drawing into the reserved render target with a pipeline.

## P4: measurements on the target build

One supervised run of the target build (Series S profile, `main` plus diagnostic counters, compute
pipelines not translated), sampled 180 s after its intro began. The counters are in
`shims/d3d12_xs/placed_x.cpp` (`host_memory_buffers`, `host_memory_textures`),
`shims/xcrdapi/xcrdapi.cpp` (`dstorage_delivered`) and `shims/xmem/physical_pages.cpp`
(`page_touches`). They are diagnostics on a local branch, not merged.

**Process footprint 8.6 GB:**

| Part | Size | What the map says |
| --- | --- | --- |
| Graphics, not CPU-mapped | 2.67 GB | 97 objects: textures in GPU-only storage |
| Graphics, CPU-mapped | 2.47 GB | 1,104 regions: buffers |
| Wine's anonymous memory | 2.67 GB dirty | 2.3 GB of it already compressed or swapped |
| Rosetta, allocator heaps, other | about 0.8 GB | |

**Host resources the shim made (its own count, sizes as asked for or as the host reports):**

| Kind | Count | Size | Note |
| --- | --- | --- | --- |
| Buffers for views of placed memory | 173,566 | 873 MiB | grew from 40 MiB to 725 MiB in 120 s |
| Buffers for placed resources | 4,203 | 761 MiB | flat after loading |
| Buffers, all: under 16 KiB / to 1 MiB / larger | 169,060 / 8,608 / 121 | 158 / 671 / 827 MiB | |
| GPU-written placed textures (render target, depth, unordered access) | 1,174 | 2,069 MiB | present from the menus on |
| GPU-written committed textures | 10 | 128 MiB | |
| Read-only textures under 64 KiB, committed | 19,077 | 1,217 MiB as reported | by P6, about 28 KiB each in whole pools: roughly 0.5 GB |
| Reserved read-only textures: live / memory mapped | 4,105 / 31 MiB | | 33 mappings made |

**Page pool and DirectStorage:**

- The pool is one 4.17 GB Wine section file (`tmpmap-*`), with three smaller ones (311, 231 and
  194 MB). The game process had 204 MB of those mappings resident.
- During the 205 s run the system counted 302,875 page-outs (about 4.6 GB at 16 KiB) and 45,948
  swap-outs. The run cannot say which file they went to.
- DirectStorage delivered 2,644 MiB zlib and 297 MiB BCPack into physical pages, and 5,870 MiB to
  memory addresses (cumulative, destinations are reused).
- First touches of 64 KiB pages: 34,429 written through DirectStorage spans; 2,638 first touched by
  the title's own code, **none of them span-written**; 60,228 first touched from other modules
  (the shims and the libraries they call), 5,665 of them span-written. Counts are cumulative over
  allocations, not live pages.

**Which GPU-written textures the title used** (second run, 4 minutes, `host_memory_written_use`).
A texture counts as used once the title binds it as a target, names it in a barrier, copies or
resolves to or from it, or a translated draw reads or writes it through a view:

| | Count | Size |
| --- | --- | --- |
| Used | 222 | 559 MiB |
| Never used | 962 | 1,655 MiB |
| First used in the last 30 s of the run | 10 | 6 MiB |

The largest never-used ones are 3840x2160 (32 to 41 MiB each). Not seen by this count: clears, and
all but the first view of a single-range target bind; compute pipelines are not translated on this
branch, so their views are not seen either. The never-used figure is therefore an upper bound.

**Pages under the buffers** (`host_memory_buffer_pages`, same run): the buffers placed in title
memory held 1,757 MiB of copies and covered 28,752 distinct 64 KiB pages of title addresses
(1,797 MiB); the ones made for views alone 988 MiB over 17,927 pages (1,120 MiB). Title addresses,
not physical pages, so the page figures are upper bounds.

Reading (inference): the two graphics rows of the footprint match the kinds below them: GPU-only
storage is mostly the 2.2 GB of GPU-written textures, and the CPU-mapped part is the buffer copies
(1.66 GB of data, about 0.3 GB of per-buffer overhead at P2's 1.7 KiB, and pool rounding).

## What this decides

- The native helper and the page overlay work on this host: a page of a D3D12 heap can be the
  memory behind a title address, for the CPU, Windows calls and the GPU alike.
- Heap memory should be asked for in few, large steps: D3DMetal accounts 256 MiB at a time and
  keeps it.
- Packing small buffers saves about 1.7 KiB per buffer, not a memory page per buffer.
- For block-compressed textures, tiles can be taken from chosen pages of a CPU-visible heap and
  shared between textures. For plain RGBA8 they cannot be shared.
- On the target build, host copies of streamed textures are not where the memory is (31 MiB mapped):
  it is in GPU-written textures (about 2.2 GB) and in buffer copies (about 2.4 GB, and growing
  through buffers made for views).
- The title's own code did not touch any page DirectStorage had written into, in this run.
- About 1.65 GB of GPU-written textures were never used in four minutes, an unused texture costs
  its full size (P6), and reserved render-target and depth textures cost nothing until mapped and
  work once mapped (P7). Giving GPU-written textures their memory at first use, as read-only
  textures already get it, is the largest saving measured here.
- Sharing pages for buffers saves little footprint by itself: the buffers' own pages (up to
  1.8 GB) are about as large as the copies (1.76 GB plus overhead). Its value is that the title-side
  pages stop being a second copy, the copies stop growing, and GPU writes reach the title.

## The same probes on Mullion (evaluation, 2026-12-02)

Mullion (`dttdrv/mullion`, LGPL-2.1, release `v0.5-alpha.4`) is an open-source Direct3D 12 to Metal
layer built on DXMT. Its release was installed into a fresh bottle only, by its own installer, which
gives the bottle a CrossOver root of its own and leaves CrossOver and other bottles unchanged. No
licence or provenance review has been recorded yet and nothing in BetterXen depends on it. Run the
probes with `CX_ROOT=<that root> BX_PROBE_BACKEND=dxmt`.

| Probe | D3DMetal 3.0 | Mullion v0.5-alpha.4 |
| --- | --- | --- |
| P1 page overlay with the native helper | 20 of 20 | 20 of 20 |
| P2 heap memory | 256 MiB pools, kept after release | counted as used; a touched 64 MiB heap and ten more all returned on release |
| P2 placed buffer offsets | any multiple of 256 bytes | multiples of 64 KiB only (`E_INVALIDARG` otherwise) |
| P2 50,000 small committed buffers | 1.7 KiB each | 3.5 KiB each |
| P3 tiled resources | tier 2; RGBA8 tiles cannot be shared | tier 3; RGBA8 and BC1 tiles shared, 0 failed |
| P6 30 never-used 3840x2160 textures | +1,044 to +1,300 MiB, kept | +956 to +972 MiB, returned on release |
| P6 10,000 never-used 128x128 BC1 | +281 MiB | +187 MiB |
| P7 reserved GPU-written textures | cost nothing unmapped; work mapped | the same |
| P8 `OpenExistingHeapFromFileMapping`, committed section of 1 GiB | not implemented (`E_NOTIMPL`, #473) | succeeds; +0 MiB; +1 MiB after one page is used |
| P8 a buffer placed on that heap, against two views of the section | | GPU writes show in the views, view writes are read by the GPU with no `Map`, `ReadFile` into the view works, a page first written by the GPU shows in a view mapped later |
| P8 the same with a reserved section (`SEC_RESERVE`) | | refused, `E_INVALIDARG` |
| P8 `OpenExistingHeapFromAddress` on `VirtualAlloc` memory | not implemented | succeeds, both directions coherent |
| P8 tiles of a reserved texture mapped to the imported heap | | `UpdateTileMappings` never returns (process idle) |

`p8_import.cpp` holds the import checks. Not run on that release: the conformance suite, the shims
and the target build.

## P9: wrapping title memory by its address (Mullion `main`)

The target build maps pool pages to GPU addresses in scattered order, so a range of GPU addresses is
not one stretch of the pool's file mapping and cannot be a placed buffer on a heap opened from that
mapping. `ID3D12Device13::OpenExistingHeapFromAddress1(address, size)` takes the range by address
instead. In Mullion the size is honoured since commit `c34bbc3c0` (2026-11-28); release
v0.5-alpha.4 ignores it and wraps the one allocation at the address. P9 therefore ran on the CI build
of `main` at `2f023cc05` (archive SHA-256
`8fab29463a7296eaef05a8b5e7949d5f02955ba684611cf22e1fb40827c2cab1`), installed by its own installer
into a bottle of its own. Launching through CrossOver's own `bin/wine --bottle <that bottle>` uses it: the
bottle's settings name its root.

`p9_import_address.cpp` lays memory out as xmem does for a title: a placeholder reservation, two
reserved sections, one view per 64 KiB page, pool pages in shuffled order from both sections.

| Check | Result |
| --- | --- |
| 16 such slots opened as one heap, a buffer placed on it at offset 0 | yes |
| A GPU write across five page boundaries, at a 16-byte-aligned offset | the memory shows it |
| A CPU write to the memory, read by the GPU with no `Map` | yes |
| Another address of one of the pool pages | same bytes, both ways |
| A 1,040-byte range written through a one-page alias | seen by the memory and by the 16-page alias |
| A buffer with `ALLOW_UNORDERED_ACCESS` on such a heap | created |
| A heap starting 16 KiB into a slot | created, same bytes |
| One slot remapped to another pool page under a live alias | the old alias keeps reading and writing the OLD page; an alias made afterwards reads the new one |
| Four slots unmapped under a live alias, then the alias used and released | no failure |
| A range with an uncommitted part | refused, `E_INVALIDARG` |
| A committed stretch inside an ordinary allocation | opened, both directions coherent |
| Read-only slots | opened; the GPU reads them correctly (GPU writes not tried) |

Costs (4,096 slots of untouched memory, 256 MiB):

| Measure | Result |
| --- | --- |
| One alias of one page (heap and buffer) | 18 to 23 microseconds |
| 4,096 single-page aliases live, memory untouched | footprint +9 MiB, resident +9 MiB: the pages are not brought in |
| About 10,000 aliases live (several per page) | footprint +24 MiB, about 2.4 KiB each |
| One alias of 16 / 256 / 2,048 pages | 0.7 / 5.9 / 69 ms to make |
| After releasing all of them | footprint back below the starting figure |

What follows from it: a host buffer can be the title's own memory at its own address, whatever pool
pages lie behind it; an alias must be made again when a page under it is remapped; an alias is cheap
enough to make per page range. Not shown by this probe: shader reads and writes through views of
such a buffer, and anything on the target build.

On this `main` build probe P3's RGBA8 tile-sharing check fails as it does on D3DMetal (the tiles are
stored encoded); the BC1 and reserved-buffer checks pass.

## P10: a reserved buffer as a stretch of GPU address space (both layers)

The other route to shared buffers does not need the host to wrap title memory. A page the GPU must
see lives in a CPU-visible heap; the native helper of P1 lays that heap page under the title's
address; and a reserved host buffer takes its 64 KiB tiles from those heap pages, so any stretch of
title addresses is one contiguous host buffer whatever pages lie behind it, and a page remap is a
tile update. `p10_mirror.cpp`:

| Check | D3DMetal 3.0 | Mullion `main` |
| --- | --- | --- |
| Reserved buffer of 1 GiB | created, +0 MiB | created, +0 MiB |
| 16 consecutive tiles mapped to scattered heap pages | yes | yes |
| A CPU write into a heap page after the mapping, read by the GPU through the buffer | yes | yes |
| A GPU write across three tiles | lands in the three scattered heap pages | the same |
| A second reserved buffer over the same heap page | same bytes | same bytes |
| A tile mapped to another heap page | reads that page | reads that page |
| A tile never mapped | reads zeros | reads zeros |
| A tile unmapped again | reads other bytes (not zeros) | reads zeros |
| A heap page laid under a title-style address by the helper | both directions coherent with the buffer | the same |
| Reserved buffers of 16 / 64 / 256 GiB | created in 0.4 / 1.1 / 4.6 ms, footprint +4 / +16 / +64 MiB, last tile usable | not run |
| Reserved buffer of 1,024 GiB | the process ends (exit 5) | not run |
| 1,000 single-tile updates | 25 microseconds each to call, 47 until in place | 218 each |
| One update of 1,024 consecutive / scattered tiles | 0.10 / 3.8 ms | 1.4 / 1.9 ms |
| Footprint with about 3,000 tiles mapped onto a 64 MiB heap | +134 MiB | +4 MiB |

The last D3DMetal row is not explained: the heap itself is 64 MiB. It needs a measurement of its
own before this route is sized. Not shown: a reserved buffer bound as vertex, index or constant
data, or read by a shader.

## A second graphics layer: what running on Mullion took

Run with `tools/probes/unified-memory/suite.sh` (all 78 conformance tests of `main` f0a45544, with
the GDK libraries staged) and then with the target build, same shims on both layers.

**Conformance suite, shims unchanged:** 61 tests pass on both layers; 6 fail on both (see below);
11 pass on D3DMetal and fail on Mullion. The 11 had four causes, all in the shims:

| Cause | Seen as | Change |
| --- | --- | --- |
| `Map`, `Unmap` and the per-submission sync of a committed buffer copied its allocation size (64 KiB-rounded), not its width | a page fault in the copy: Mullion maps exactly the buffer | copies stop at the buffer's width |
| Translated shaders are unsigned DXIL | `E_INVALIDARG` from pipeline creation: Mullion checks the container hash, as Windows does | experimental shader models enabled before the first device |
| The host was asked for Xbox interface IDs | `E_NOINTERFACE` from `CreateCommandListX` on the target build | the host is asked for the PC interface the Xbox table forwards to |
| The Xbox heap needed `ID3D12Heap1` | `CreateHeap` refused | hosted on `ID3D12Heap` |

With them 10 of the 11 pass on Mullion. `test_d3d12_presentx` presents its 12 frames with every
checked pixel right and then faults inside Mullion while its swap chain is released.

Failing on both layers in this setup, unrelated to the layer: `test_d3d12_console_formats`,
`test_d3d12_rect_list` and `test_d3d12_unbacked_buffers` (each counts a log line it expects once
and finds twice), `test_veh_clwb` (#815), `test_xcrdapi_xbox` (expects no GDK BCPack library) and
`test_veh_unhandled` (exit 29).

**Target build.** With those changes it creates its device and command lists, and Mullion's shader
converter then ends the process on one of the title's own DXIL compute shaders (an assertion in
its LLVM while converting a call of `xbox.TypedLoad`). 44 of the title's 53 DXIL compute shaders
declare functions named `xbox.`: console-only DXIL operations. D3DMetal creates those pipelines;
what it runs for them was not measured. With such shaders refused at the shader gate
(`BX_GATE_XBOX_DXIL=refuse`; the caller gets the null pipeline) the build runs on Mullion as it does
on D3DMetal:

| | D3DMetal 3.0 | Mullion `main` 2f023cc05 |
| --- | --- | --- |
| Menus and loading screens | drawn | drawn, the same picture by eye |
| 1,024 / 2,048 frames presented after | 43 s / 78 s | 43 s / 78 s |
| Intro begins after (fresh bottle, same saved settings) | 147 s | 143 s |
| Footprint 100 s after launch | 7,533 MB | 7,398 MB |
| Footprint 30 s / 90 s / 180 s into the intro | 8,101 / 8,541 / 8,641 MB | 8,219 / 8,713 MB / (see next line) |
| Ends by itself in the intro | in some runs (one at +133 s, one not by +180 s) | in one run of two, at about +170 s |

One run each per row unless said; the picture comparison is by eye on dumped frames, not a pixel
comparison.

## Shared buffers on the target build (Mullion, `BX_UNIFIED_MEMORY=1`)

`shims/d3d12_xs/unified_memory.cpp`: a buffer in title memory gets a host buffer that is that memory
(`OpenExistingHeapFromAddress1` over the 64 KiB pages the range touches, the title's range at a bias
inside it). First stage: buffers placed with `CreatePlacedResourceX*` and vertex, index and
root-buffer memory bound by address. Second stage: buffers made for views of placed memory, when
the view's stride divides the bias.

Survey of the title's buffer views (one run, copy path): 253,255 raw, 421,526 structured, 8,799
typed. 80 % start a whole number of elements into their 64 KiB page; 12 % would only with a host
buffer starting some 16 KiB pages earlier; 7.5 % in neither case (strides of 32, 48 and 64 bytes at
addresses aligned to 16). Constant buffers at 256-byte-aligned addresses: 6.6 % of those created.
Of 113,902 pages remapped by `CopyPageMappings`, 13 lay under a live placed buffer and 18,657 under
a buffer made for a view.

Target build on Mullion `main` 2f023cc05, `BX_GATE_XBOX_DXIL=refuse`, same input script, one run per
column (16 GB Mac; other processes were running, so system figures are rough):

| | Copies (today) | Placed buffers and bound memory shared | Views shared too |
| --- | --- | --- | --- |
| Footprint 100 s after launch | 7,398 MB | 6,726 MB | 5,527 MB |
| Footprint 30 s into the intro | 8,219 MB | 7,615 MB | 6,095 MB |
| 90 s into the intro | 8,713 MB | 8,071 MB | 6,466 MB |
| 180 s into the intro | (run ended by itself at about +170 s) | 8,430 MB | 6,664 MB |
| Graphics memory in the map, 100 s after launch | 1.7 GiB | 1.1 GiB | 0.25 GiB |
| System wired memory, 30 s into the intro | 7,369 MB | 7,576 MB | 7,429 MB |
| Intro begins after | 143 s | 140 s | 154 s |
| Frames presented in the run (dumped every 300) | 3,300 in 317 s | 3,600 in 335 s | 4,200 in 347 s |

For comparison, D3DMetal 3.0 with copies in the same bottle setup: 7,533 MB at 100 s, 8,101 / 8,541 /
8,641 MB at 30 / 90 / 180 s into the intro, 3,600 frames in 340 s.

Counters of the last column at the end of the run: 253,446 buffers made as the title's memory
(counted at creation), 97 covers live for memory bound by address with 44,141 reuses, 4 covers
dropped after a remap or free, 1 range the host refused (copied), 152 MiB of view buffers still
copies (views whose stride does not divide the bias), 22 MiB of committed buffers.

Reading (inference): the footprint falls by the copies and by the host's bookkeeping for 100,000 and
more small buffers. It does so because the title's page pool is a file mapping, which the footprint
does not count; the pool pages under shared buffers are pinned while the buffers exist, and the
system's wired memory did not fall. The loading screens were the same by eye in all three. Not
compared: pixels, anything past the intro's first three minutes, and frame times (the frame counts
above are whole-run totals under different loads).

**Conformance suite with the final shims** (81 tests: the 78 of `main` and `test_dxil_names`,
`test_xmem_mapping_listener`, `test_d3d12_unified_buffer`; `suite.sh`, GDK libraries staged):

| | Pass | Skip | Fail |
| --- | --- | --- | --- |
| D3DMetal 3.0 | 74 | 1 (`test_d3d12_unified_buffer`: the host cannot wrap memory) | 6, the same six as before the changes |
| Mullion `main` | 74 | 0 | 7: those six and `test_d3d12_presentx` (the fault in Mullion at teardown) |
| Mullion, `BX_UNIFIED_MEMORY=1` for every test | 72 | 0 | 9: those seven, and two tests that count the words "not mapped" in the log, which a line of the new `unified_memory` summary contained; both pass with the line reworded |

**Views: one kept buffer per memory range, not one per view.** The second stage first made one
host buffer per view (address and shape) and kept the copy path's rule (#782) that a view's buffer
is released when a view of another address or shape overlaps it. Extended to views that fit only
from an earlier host page, that version stalled the title's GPU work 85 to 105 s into the intro in
4 runs of 4 (two with all such views, one each with only the read and only the written ones); 2
runs of 2 without those views and 1 with all views as copies did not stall. `test_d3d12_unified_views`
shows the mechanism: the views read and write the right elements, but after views of other shapes
were made over the same memory and 80 submissions passed, the first views read zeros and their
writes were lost. The title does this all the time (140,000 such replacements in four minutes).
Views now use buffers `unified_memory.cpp` keeps per memory range, shared by all views and
bindings in the range and dropped only when xmem reports a change under what is read through
them. One run with that version: no stall in 180 s of intro; footprint 5,631 MB 100 s after launch
and 5,876 / 6,213 / 6,569 MB at 30 / 90 / 180 s into the intro; at the end 10,988 kept buffers
live (24,270 made, 13,282 dropped after remaps or frees) had served 1,635,068 views and 43,018
bindings; 117,689 views fitted no host page start and got copies (17 MiB live). Inference, not
shown: that the stall was the released buffers; the runs agree with it and the test shows the
defect, but which GPU work stopped was not identified.

With shared buffers on, `test_d3d12_title_memory_geometry` (vertex and index data in plain title
memory, changed between recording and submission) and `test_d3d12_placed` pass their pixel and byte
checks through the shared path.


## What is and is not unified after the buffer work

State on branch `unified-memory`, with `BX_UNIFIED_MEMORY=1` on a host that can wrap memory
(Mullion `main`); off by default at the time, on by default since ADR 0012.

| | State |
| --- | --- |
| Buffers the title places, vertex, index and root-buffer memory, buffer views that fit a host page start (about 93 % of views) | The title's own memory, in both directions, nothing copied |
| Buffer views that fit no host page start (about 7 %), constant buffers, committed buffers (about 22 MiB) | Copies, as before |
| Textures | Copied and converted, as before (below) |
| Everything on D3DMetal 3.0 | Copies: it cannot wrap existing memory. The overlay route (P10) is proven by a probe and not built |

Limits of the evidence: the final version has one target-build run, through the first three
minutes of the intro; the full conformance suite was last run on the version before the per-range
buffers.

## Textures: why not in place, and what can be done

**Why a texture cannot be the title's memory.** A buffer is plain bytes; a texture is not.

- Layout: the console stores texels in a tiled order of its own GPU. The Mac GPU has its own
  order and takes no other. The same texels lie at other byte positions.
- Compression: many of the title's textures arrive BCPack-compressed, which no Mac GPU reads.
- Metal makes a texture over existing memory only when it is linear, uncompressed and has one mip
  level.

So each texture is rewritten once into a host texture. This is a property of the GPU and of
Metal, not of the layer above them: Mullion and D3DMetal both end in a Metal texture. A layer
could only move the rewrite into itself, or have every shader compute console addresses itself
and sample a buffer, which gives up hardware filtering and mip mapping and would decode block
formats per pixel. Neither is proposed.

**Where the copies are today.** Under our shims, on either layer, a texture's data is held twice:
the console-format bytes in the title's page pool, written by the DirectStorage shim, and the
converted host texture. A third copy, the upload buffer, exists only while the texture is
uploaded. The duplicate is the first one, and it is ours. Not measured: Mullion's own cost per
texture (its texture code was not read; its buffer and heap import code was).

**What it costs (upper bounds from one run, not measured savings).**

- Up to about 2.9 GiB of pool pages written with texture data. In that run the title's own code
  first touched none of those pages.
- GPU-written textures (render targets and the like) get their memory at creation, not at first
  use: up to about 1.6 GB.

**What can be done.** Hold each texture once: the DirectStorage shim records where a texture's
data comes from instead of writing it into the pool, and the data is decoded straight into the host
texture at first draw. It needs no host capability, so it works on both layers. Estimate: one to
two weeks (DirectStorage shim, page pool, texture upload path). Giving GPU-written textures their
memory at first use is a separate small change. Risk: the first-touch measurement covers the intro
only; pages the title does read must still be filled on demand, which the design keeps.
