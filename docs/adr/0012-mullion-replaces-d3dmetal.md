# ADR 0012: Mullion replaces D3DMetal as the graphics layer

Status: **Accepted** (2026-12-03, by the repository owner). Supersedes the parts of [ADR 0005](0005-crossover-hybrid-direction.md) and [ADR 0011](0011-unified-title-memory.md) that name D3DMetal as the graphics layer or keep it as a supported host.

## Context

BetterXen ran the target build on CrossOver with Apple's D3DMetal 3.0 as the Direct3D 12 layer. Two things made it the wrong foundation:

- **It cannot wrap existing memory.** On the console a buffer a title places is the title's own memory. D3DMetal 3.0 has no way to make a resource over existing memory (#473), so every buffer had to be a copy, kept in step by rules that guess when to copy. On the target build that cost about 2 GB of a 16 GB machine and was a source of stale data (#824's first stall was a stale copy of indirect dispatch arguments).
- **It is closed and licence-bound.** Its behaviour could only be measured, never read, and several shim rules existed only to steer around what it did (pipelines it created and never ran, crashes instead of errors).

[Mullion](https://github.com/dttdrv/mullion) is an open-source Direct3D 12 layer on Metal (LGPL-2.1, built on DXMT) that installs into a CrossOver bottle. It implements `ID3D12Device13::OpenExistingHeapFromAddress1`, so a buffer can be the title's memory (ADR 0011). On it, with the host-neutral fixes ADR 0011 lists, the target build reaches the same screens as on D3DMetal, and the conformance suite gives the same results except `test_d3d12_presentx`, which draws its frames correctly and then crashes inside Mullion at swap-chain teardown. The research note [unified-memory-probes.md](../research/unified-memory-probes.md) records the measurements.

## Decision

1. **Mullion is the graphics layer.** Runs, tests and the run protocol use a CrossOver bottle Mullion is installed into (`bx-cli run --bottle <name> --backend dxmt`). `bx-cli preflight` requires one.
2. **D3DMetal is not supported.** The `d3dmetal` backend, the D3DMetal checks in `bx-cli`, the `d3dmetal-harness` crate and D3DMetal-only research notes are removed. Rules that only steered around D3DMetal are removed: the shader gate no longer refuses waves wider than 32 lanes or flags 64-bit atomics (#453, #591); the host reports what it cannot create.
3. **Unified title memory is on by default** where the host can wrap memory (`BX_UNIFIED_MEMORY=0` turns it off). The copy path stays as the fallback for what cannot be shared.
4. **DXIL that calls console-only `xbox.*` operations is always refused.** Metal's compiler cannot link it.
5. **Guards that any PC Direct3D 12 host needs stay**: console-only formats translated, null views for depth-stencil unordered access, malformed containers refused, title GPU addresses translated. They were found on D3DMetal but follow from the PC contract.
6. **Mullion stays an external install**, like CrossOver: never bundled, linked or modified. BetterXen names no layer in its code; capabilities are found by trying them.

## Consequences

- One graphics layer to measure, and one whose source can be read when a contract is unclear.
- Mullion is alpha software. A layer defect now blocks the title directly, with no second layer to compare against. Such defects are reported upstream with a synthetic reproduction.
- History keeps the name: CHANGELOG entries, earlier ADR bodies and dated research reports describe what was measured on D3DMetal at the time.
- Waves wider than 32 lanes and 64-bit atomics reach the host. Whether Mullion runs them is measured by `test_host_gpu_limits` and `test_host_translator_caps`.
