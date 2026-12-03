# ADR 0011: Unified title memory: a host buffer that is the title's own memory

Status: **Proposed** (2026-12-03). The decision is asked for in #817. The evidence is from local runs on one 16 GB Apple Silicon Mac by the implementer, recorded in [unified-memory-probes.md](../research/unified-memory-probes.md).

## Context

On the console a buffer a title places at an address is the memory at that address. The CPU and the GPU read and write the same bytes, at any time, with no copy and no call in between.

BetterXen translates by copy (ADR 0009): each buffer in title memory gets a host buffer of its own, filled when it is created and kept in step by rules that guess when to copy (at `Map` and `Unmap`, at every submission for mapped and bound ranges, by a hash for indirect arguments). On the target build that costs memory (1.76 GB of copies four minutes in, growing, in 170,000 host buffers), time on the submitting thread, and correctness: what the GPU writes reaches the title only when the title calls `Map`.

D3DMetal 3.0 cannot wrap existing memory in a resource (#473). Two mechanisms that can share memory were measured:

- **Import.** `ID3D12Device13::OpenExistingHeapFromAddress1(address, size)` and a buffer placed on the heap it returns. The buffer is the memory, whatever physical pages lie behind the addresses. Mullion (an open-source Direct3D 12 layer on Metal, LGPL-2.1, installed into a CrossOver bottle like any other layer) implements it since its commit `c34bbc3c0`.
- **Overlay.** A native helper loaded by Wine maps pages of a CPU-visible D3D12 heap under the title's addresses, and a reserved host buffer takes its tiles from those pages. This works on D3DMetal and on Mullion. It needs a native guest component, which BetterXen does not have today.

The title's buffers are small and start anywhere: a median of 1 KiB, 2.6 % on a 64 KiB boundary, all on a 16-byte one. And the title maps pool pages to GPU addresses in any order, so a range of addresses is not one stretch of the pool.

## Decision (proposed)

1. **Where the host can wrap memory, a buffer in title memory is that memory.** The host buffer spans the 64 KiB pages the title's range touches (its cover); the title's range starts some bytes into it (its bias); every call that names the buffer to the host with an offset adds the bias. Nothing is copied for such a buffer, at creation or later. A placed buffer has a host buffer of its own. Views of buffer memory and memory bound by address use host buffers kept per memory range, each shared by every view and binding that lies in it and kept until the memory under it changes: a title never says when it has finished with a view, and views of other shapes over the same memory are all valid at once. A view counts whole elements from the start of its buffer, so a kept buffer may start some 16 KiB host pages before the view's page.
2. **The capability is found by trying, never by a layer's name.** At device creation `d3d12_xs` asks the host for a heap over a block of its own memory and a buffer on it, and checks that the buffer maps to that memory.
3. **The import mechanism is the one adopted.** It needs no native code of ours. On a host without it everything behaves as before.
4. **xmem tells d3d12_xs when title memory changes** (`bx_xmem_set_mapping_listener`): a wrapped range is wrapped at the pages it shows at that moment, so a remap or a free under it drops the host buffer, and it is made again at the next use.
5. **The copy path stays**, as the fallback for whatever cannot be shared (a range that is not all mapped, a view whose element size fits no host page start, a host that refuses) and as the default until the switch `BX_UNIFIED_MEMORY=1` has been compared on the target build to the maintainers' satisfaction. Every fallback is counted and logged by reason.
6. **The shims run on a host that follows the PC Direct3D 12 contract**, not only on D3DMetal: the host is asked for PC interface IDs, copies stay inside the host buffer, unsigned translated shaders are announced through experimental shader models, and DXIL that calls console-only operations can be kept from the host (`BX_GATE_XBOX_DXIL=refuse`).
7. **Mullion is an external install**, like CrossOver: never bundled, linked or modified, and entered in the upstream registry before anything depends on it. BetterXen names no layer in its code.
8. **The overlay mechanism is not adopted now.** It is recorded as feasible. Adopting it would add the first native guest component and needs a decision of its own.

## Consequences

- With the switch on, on Mullion, the target build's placed buffers, the buffers made for views that fit, and vertex, index and root-buffer memory are shared: in one run 78,614 buffers over 1.45 GB of title memory, none refused, and the process footprint 30 s into the intro was 6.1 GB against 8.2 GB with copies. One run each; see the research note for what was and was not compared.
- The footprint falls by the size of the copies because the title's page pool is a file mapping, which the footprint does not count. The pool pages under shared buffers are pinned while the buffers exist; system-wide wired memory was about the same in both runs.
- GPU writes into shared buffers are in title memory when the GPU has run, as on the console. The rules that guess when to copy are not used for shared buffers.
- Views whose element size fits no host page start (strides of 32 or 64 bytes at addresses that are 16 mod 32; about 7 % of the target build's views) keep a copy, with the copy path's rule that an overlapping view of another shape replaces it. Constant buffers are still copied into the upload ring at submission. Committed buffers still have a host buffer and separate title memory.
- Unified buffers need a layer that implements the import call. D3DMetal 3.0 does not.
- #817's proposal, a pool of D3D12-owned memory that xmem allocates from, remains compatible: it is another way for a range to have a host buffer that is its memory, for memory the runtime allocates, on a host without the import call.

## Open points for the maintainers

- Whether Mullion becomes a supported graphics layer for the target build, and which layer the run protocol uses.
- The default of `BX_GATE_XBOX_DXIL`. Refusing such shaders is required on Mullion; its effect on D3DMetal has not been compared.
- The default of `BX_UNIFIED_MEMORY` once the comparison is accepted.
- Textures. The Mac GPU cannot sample console-layout texture data in place, so a texture is rewritten once into a host texture; holding the data once (not writing the title-side copy at all) is a separate change.
