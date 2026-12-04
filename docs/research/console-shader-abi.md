# Console compute shader entry ABI (probe results)

Recorded 2026-11-28 (CLAIM-XBOX-CS-ENTRY-ABI). This page lists facts derived from the assembly listing of Microsoft's Series X|S PIX shader compiler (its NewBE code generator), used under an authorization Microsoft gave the project for its GDK material (see "Provenance"). The compiler, its output and the GDK files are not in this repository. No listing, binary or documentation text is reproduced. Only the observations below are. It complements [RDNA 2 notes](rdna2.md), which cover AMD's public ISA, and [Shader containers](shader-containers.md).

What this is:
- **Measured:** what the compiler emitted for eleven compute shaders the project wrote (p00–p10 below), compiled on one host: Apple M5, macOS 27.2.1, CrossOver 26.3 (26.3.0.39832), GDK 2026.10 (10.0.26100.9661).
- **Inferred:** what each register holds. The interpretations below are read from the generated code. They agree with the user-SGPR, thread-group-ID and thread-ID fields of AMD's publicly documented `COMPUTE_PGM_RSRC2` register, which the compiler reports for each shader.

What this is not: a console run, a description of the ACCC/FSPX container, a description of the ACO backend that produces the code in ACCC containers (see "Root buffer access"), or anything about graphics stages. The compiler used here writes plain DXIL objects. The console code appears only in its assembly listing, so how that code is stored in an ACCC container is still unknown (CLAIM-XBOX-ISA-ABI).

## Method

Each probe is a `cs_6_5` compute shader (`cs_6_6` for the 64-bit atomic) with an explicit `[RootSignature]`. The compiler needs a root signature to generate console code. It reported "GFX10" for the target. The probes change one thing at a time:

| Probe | Root signature | Shader |
| --- | --- | --- |
| p00 | `SRV(t0), SRV(t1), UAV(u0)` | `o[i] = a[i] + b[i]`, 64 threads |
| p01 | `RootConstants(num32BitConstants=4, b0), UAV(u0)` | uses all four constants |
| p02 | `CBV(b0), UAV(u0)` | reads two constants |
| p03 | `DescriptorTable(SRV(t0, numDescriptors=2)), DescriptorTable(UAV(u0))` | p00 through tables |
| p04 | `DescriptorTable(SRV(t0)), DescriptorTable(Sampler(s0)), UAV(u0)` | `Texture2D.SampleLevel` |
| p05 | `UAV(u0), SRV(t0), SRV(t1)` | p00 with the parameters reordered |
| p06 | `UAV(u0)` | `[numthreads(8,8,1)]`, writes group and thread IDs |
| p07 | `SRV(t0), UAV(u0)` | `WaveActiveSum` |
| p08 | `SRV(t0), UAV(u0)` | 256 bytes of `groupshared` and a barrier |
| p09 | `UAV(u0)` | 64-bit `InterlockedAdd` |
| p10 | `RootConstants(num32BitConstants=20, b0), UAV(u0)` | sums all 20 constants |

## Observations

**Wave size.** Every probe was compiled for 64-lane waves: the compiler reported wave32 as disabled. In p07 `WaveActiveSum` became a full 64-lane reduction that combines the two 32-lane halves and uses a 64-bit execution mask. Apple GPUs run 32-lane SIMD groups; what the host layer does with a 64-lane request is measured by `test_host_gpu_limits`. None of the probes declares a wave size, so wave64 is what this compiler generates by default, and console-compiled compute code has to be treated as wave64 unless it declares otherwise, not only when a shader declares `WaveSize(64)`.

**Root arguments in registers.** Root-signature data starts at `s4`, in root-parameter order. p05 moves the registers with the parameters.
- A root constant takes one SGPR (p01: `s4`–`s7`).
- A root CBV, SRV or UAV takes two SGPRs, a 64-bit GPU address (p00: `s4:s5`, `s6:s7`, `s8:s9`).
- A descriptor table takes one SGPR, a 32-bit pointer. The shader clears the upper half itself (p03, p04).
- The thread-group IDs follow the root data, x before y (p00: `s10`; p06: `s6`, `s7`). Thread IDs arrive in `v0` (x) and `v1` (y), as the reported thread-ID count indicates.

**Overflow.** `s0`–`s3` come before the root data. When the root data does not fit in user SGPRs (p10: 20 constants and a UAV), only those four are passed, and `s0:s1` holds the address of the root data in memory. The shader loads the constants from offset 0 and the UAV address from offset `0x50`, which is root dword 20. Whether `s0:s1` points at the same data when the arguments also fit in registers was not tested.

**Root buffer access.** For a root SRV, UAV or CBV, the shader builds the buffer descriptor itself from the root address:
- **Stride:** in word 1, the `STRIDE` field (bits 29:16 in the public GFX10 layout), taken from the element type: 4 bytes for `uint`, 8 for `uint64_t`, 16 for the root CBV.
- **Record count:** `-1` (`NUM_RECORDS` = 0xFFFFFFFF). With the `OOB_SELECT` below, the only bounds check compares the index against `NUM_RECORDS`, so it never fires: accesses through root descriptors are effectively not bounds-checked.
- **Word 3:** the constant `0x11014fac` in every probe. Decoded with the public GFX10 buffer-descriptor layout (Mesa `src/amd/common/ac_descriptors.c` / `gfx10-rsrc.json`, LLVM `SIDefines.h`): destination swizzle X, Y, Z, W; `FORMAT` 20 (`32_UINT`); `RESOURCE_LEVEL` 1; `OOB_SELECT` 1 (the index is checked against `NUM_RECORDS`); `TYPE` 0 (buffer). These observations describe the NewBE path only. The ACO path (`xdxc`), which produces the code in the ACCC containers titles ship, generates different code for the same HLSL: its word 3 is `0x31016fac`, which decodes the same way except `FORMAT` 22 (`32_FLOAT`) and `OOB_SELECT` 3 (raw), two bits apart (`0x20002000`). Of these probes' facts, only the root UAV address in `s[4:5]` has been checked to agree on ACO. That comparison is recorded in the shader corpus PR [#650](https://github.com/MacosPorters/betterxen/pull/650) (open); until it lands, treat ACO agreement beyond that as unverified.

**Descriptor tables.** Descriptors are loaded from the table address:
- buffer descriptors 32 bytes apart (p03 loads at offsets `0` and `0x20`);
- a texture descriptor of 32 bytes and a sampler descriptor of 16 bytes (p04).

For each such load, the compiler also reported the instruction offset and the HLSL binding it came from: class, register, space and resource kind.

**Other.** p08 uses LDS (`ds_write_b32`, `ds_read_b32`), and its size shows in the reported LDS allocation. p09 is a native `buffer_atomic_add_x2`. The shader hash from the container's `HASH` part is embedded at the start of the generated code.

## Consequences

- **Branch D2** ([ADR 0008](../adr/0008-m2-shader-format-gate.md)) gains a candidate compute entry ABI: where root constants, root descriptors, table pointers and IDs are, and how buffer descriptors are formed, as the NewBE path generates them. It is not accepted for D2 until it is reproduced independently, and checked against the ACO code that ACCC containers carry.
- **Binding recovery** may not need data-flow analysis if ACCC containers carry the same per-load binding table. That depends on the container format, which is still unknown.
- **Wave64** is the default. The D1 path also needs to know whether a title's DXIL assumes 64 lanes.
- **Bounds:** out-of-range accesses through root descriptors are not discarded on the console the way bounds-checked descriptors would discard them.

## Graphics stages: root data in registers (ACO path)

Recorded 2026-11-30, for the translator's root-signature layout (#715). Unlike the probes above, these six were compiled with `xdxc`, whose ACO back end produces the code that ACCC containers carry, and read with the project's own disassembler (`cargo run -p gfx10-translate --example listing`). Same host and GDK as above. Each probe is a `vs_6_6` vertex shader (one is `ps_6_6`) of the project's own with an explicit `[RootSignature]`; every declared parameter is used, so none is optimised away.

| Probe | Root signature | Where the shader reads each parameter |
| --- | --- | --- |
| g0 (VS) | `SRV(t0)` | address in `s8` (low), `s9` (high) |
| g1 (VS) | `RootConstants(1, b0), SRV(t0)` | constant `s8`; address `s9`, `s10` |
| g2 (VS) | `DescriptorTable(CBV(b0)), SRV(t0), RootConstants(2, b1), CBV(b2)` | table pointer `s8`; SRV address `s9`, `s10`; constants `s11`, `s12`; CBV address `s13`, `s14` |
| g3 (PS) | the same as g2 | the same registers as g2 |
| g4 (VS) | `SRV(t0, visibility = PIXEL), SRV(t1)` | `t1` address in `s10`, `s11` |
| g5 (VS) | `DescriptorTable(CBV(b0)), DescriptorTable(CBV(b1)), SRV(t0)` | table pointers `s8`, `s9`; address `s10`, `s11` |

**Measured:**
- **Start and order.** Root data starts at `s8` in a vertex and in a pixel shader, in root-parameter order (g2 and g3 agree register for register).
- **Sizes.** A descriptor-table parameter takes one SGPR, a root constant one per 32-bit value, a root SRV or CBV two (low dword first).
- **No alignment.** A 64-bit address directly follows an odd number of one-SGPR parameters (g1: `s9`, `s10`). This answers the "SGPR alignment" question below for this path.
- **Visibility does not renumber.** A parameter the stage cannot see still occupies its registers (g4).
- **Table pointers are 32-bit.** The shader copies the next register away if it needs it, writes 0 to it, and loads through the pair (g2: `s_mov_b32 s9, 0`, then `s_load_dwordx4 s[0:3], s[8:9]`). For a table that is not first, it builds the pair in other registers (g5: `s2 = s9`, `s3 = 0`).
- **Root buffers.** For a root SRV or CBV the shader builds the buffer descriptor itself: word 0 the low address, word 1 the high address OR the stride in bits 16 and up (`0x100000` for a 16-byte element), word 2 `-1`, word 3 `0x11014fac`. A structured-buffer read is `buffer_load_dwordx4 ..., idxen` with the element index; a root CBV is read with `s_buffer_load_dwordx4` at a byte offset.

**The memory-based form.** Two more probes set root flags that the target build's root signatures also set (the compiler accepts them as `RootFlags(XBOX_FORCE_MEMORY_BASED_ABI)` and `XBOX_FORCE_COMPUTE_2_SPILL_AREA`):

| Probe | Root signature | Where the shader reads each parameter |
| --- | --- | --- |
| g6 (VS) | `RootFlags(XBOX_FORCE_MEMORY_BASED_ABI), SRV(t0)` | two dwords loaded from offset 0 of the root data in memory |
| g7 (VS) | both flags, then the parameters of g2 | table pointer at offset 0; SRV address at 4; constants at 0xC and 0x10; CBV address at 0x14 |

- The shader forms the address of the root data from `s0` (low dword) and the low 8 bits of `s1` (`s_and_b32 s3, s1, 0xff`), and reads every parameter from there with `s_load_dword` / `s_load_dwordx2`. No root data is read from `s8` and up.
- The offsets are four bytes per root dword, in the same packed parameter order as the registers: a parameter that would be in `s(8 + d)` is at byte `4 * d`.
- `s0:s1` as the address of the root data matches the overflow case seen on the other compiler path (p10 above).

**Inferred:** the layout is a function of the root parameter list alone: each parameter has a root dword index, read from `s(8 + d)` or, in the memory-based form, from byte `4 * d` of the root data. A translator that is given the list (type and number of 32-bit values per parameter) can tell which parameter a shader reads. Not probed: root UAVs in graphics stages, more root data than fits in registers without the flag, what the upper bits of `s1` hold, and the other graphics stages.

## Directly indexed descriptor heaps (SM 6.6, ACO path)

Recorded 2026-11-30, from pixel shaders of the target build that index the sampler heap. Their root signature has the flag `0x800`, `D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED`, and their code reads a register past the root data. Probes of the project's own, compiled with `xdxc -T ps_6_6` and read with `cargo run -p gfx10-translate --example listing`:

| Probe | Root signature | What the code reads |
| --- | --- | --- |
| s0 | `DescriptorTable(SRV(t0)), RootConstants(2, b0), DescriptorTable(Sampler(s0, numDescriptors=8))` | texture descriptor from the SRV table `s8`; sampler `samplers[idx]` from the sampler table `s11`, at `idx << 4` (`idx` = constant `s9`) |
| s2 | `RootFlags(SAMPLER_HEAP_DIRECTLY_INDEXED), DescriptorTable(SRV(t2, space=1)), RootConstants(2, b500)` | texture descriptor from the table `s8`; `SamplerDescriptorHeap[idx]` from `s11`, at `idx << 4` |
| s3 | `RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED \| SAMPLER_HEAP_DIRECTLY_INDEXED), RootConstants(2, b500)` | `ResourceDescriptorHeap[other]` from `s10` at `other << 5`; `SamplerDescriptorHeap[idx]` from `s11` at `idx << 4`; `m0` from `s12` |

**Measured:**
- **Heap pointers follow the root data**, one register each: the resource heap (`CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED`, `0x400`) first, then the sampler heap (`SAMPLER_HEAP_DIRECTLY_INDEXED`, `0x800`). With the root data of s2 (`s8`, `s9`, `s10`) the sampler heap is `s11`; with that of s3 (`s8`, `s9`) the resource heap is `s10` and the sampler heap `s11`. A pixel shader's `m0` value follows them (`s12` in s3).
- They are **32-bit pointers**, like table pointers: the shader writes 0 to the next register and loads through the pair (`s_mov_b32 s11, 0` then `s_load_dwordx8 s[0:7], s[10:11], s0`), or copies the pointer away first (`s14 = s11`, `s15 = 0`).
- **Strides:** a resource descriptor is 32 bytes (`s_lshl_b32 s0, s9, 5`, then `s_load_dwordx8`), a sampler descriptor 16 bytes (`s_lshl_b32 ..., 4`, then `s_load_dwordx4`), the same sizes as table entries.
- The target build's shaders with this flag have exactly s2's code at their start (the sampler from `s11` at a root constant times 16), so this is the form ACCC containers carry for `SamplerDescriptorHeap[i]`.
- With a sampler table instead of the flag (s0), the code is the same; only what `s11` points at differs.

**Memory-based pixel form (#715).** A new probe combines both heap flags with
`XBOX_FORCE_MEMORY_BASED_ABI` and two root constants. The compiler loads four
consecutive dwords from the root-data address in `s0` and the low byte of `s1`.
The constants occupy bytes 0 and 4, and the resource and sampler heap pointers
occupy bytes 8 and 12. The shader zero-extends those pointers and uses the same
32- and 16-byte descriptor strides. In this probe `m0` comes from `s8`.
The original both-heap and sampler-only register layouts were also reproduced.

**Not probed:** vertex shaders, compute (where root data starts at `s4`), and
whether a heap pointer can be absent from user data when a stage does not index
that heap.

## Compute stage: entry registers (ACO path)

Recorded 2026-11-30, for compute translation (#746). Compiled with `xdxc -T cs_6_6` (its ACO back end, the code ACCC containers carry) and read with `cargo run -p gfx10-translate --example listing`. Same host and GDK as the graphics probes. Shaders of the project's own:

| Probe | Root signature | `[numthreads]` | What the code reads |
| --- | --- | --- | --- |
| corpus `groupid` | `RootConstants(4, b0), SRV(t0), UAV(u0)` | 8, 8, 1 | constant 0 `s4`; UAV address `s10`, `s11`; group ID x `s12`, y `s13`; thread ID x `v0`, y `v1` |
| c0 | `UAV(u0)` | 4, 4, 4 | UAV address `s4`, `s5`; group ID z `s8` (x, y unused); thread ID x `v0`, y `v1`, z `v2` |
| c1 | `UAV(u0)` | 64, 1, 1 | UAV address `s4`, `s5`; group ID x `s6`, y `s7`, z `s8` |
| c2 | `DescriptorTable(CBV(b0)), UAV(u0), DescriptorTable(UAV(u1))` | 8, 8, 1 | table pointers `s4`, `s7`; UAV address `s5`, `s6`; group ID x `s8`, y `s9`; a `RWTexture2D` written with `image_store ... dim:2D` |
| c3 | `RootFlags(XBOX_FORCE_MEMORY_BASED_ABI), RootConstants(2, b0), UAV(u0)` | 8, 8, 1 | root data at `s0` + (`s1` & 0xff): constants at bytes 0 and 4, UAV address at 8; group ID x `s4`, y `s5`, z `s6` |

**Measured:**
- **Root data starts at `s4`** in a compute shader (at `s8` in a vertex or pixel shader), with the same packing: one register per table pointer or constant, two per root CBV, SRV or UAV, in parameter order.
- **Group IDs follow the root data**: x, y and z in the next three registers, all three present even when the shader reads only one (c0 reads z at `s4 + 2 + 2`). With the memory-based form, no root data is in registers and the group IDs are in `s4`, `s5`, `s6`.
- **Thread IDs within the group** are in `v0`, `v1`, `v2`.
- `SV_DispatchThreadID` and `SV_GroupIndex` are computed by the code from these (`v_lshl_add_u32 v2, s12, 3, v0` for x with 8 threads).
- **`[numthreads]`** is not in the console code. It is in the container's `PSV0` part (`PSVRuntimeInfo2`, three `uint32` at byte 36 of the runtime info), which the target build's compute containers also carry; the corpus kernel's values read back as 8, 8, 1.

**Not probed:** what `s0`–`s3` hold in the register form, scratch and LDS setup, wave32 code (`[WaveSize(32)]`), and compute shaders that use more root data than fits in registers without the flag.

## Mesh stage: entry registers and outputs

Recorded 2026-12-03, for mesh shader translation (#814). The list below was first **inferred from the target build's own mesh shaders** (AGENTS.md section 6), read with the project's own disassembler from a local corpus of 1,569 mesh shader containers. Probes of the project's own, compiled the same day, confirm the entry registers and outputs (below the list).

- **Shape.** Every one of them has `PSV0` mesh information of 128 output vertices, 128 output primitives, triangle topology and `[numthreads(128, 1, 1)]`. The code runs as 64-lane waves (`s_mov_b64 exec, -1`, 64-bit masks).
- **Thread index.** Every one computes it as `v_mbcnt_lo/hi` (lane in the wave) plus 64 times bits 27:24 of `s3` (`s_bfe_u32 sN, s3, 0x40018`). No other bit of `s3` is read on entry.
- **Group index.** Every one reads `v5` only as `v_readfirstlane_b32` followed by `s_lshr_b32 ..., 7`; no other VGPR is read on entry by the common prologue.
- **Root data.** `s16` and `s17` are 32-bit table pointers (the shader writes 0 to the next register and loads through the pair, as with `s8` in a vertex shader), and 64-bit root addresses follow. Root data is inferred to start at `s16`.
- **Outputs.** One thread (thread 0) sends `s_sendmsg 9` (GS_ALLOC_REQ) with `m0 = primitives << 12 | vertices`; a group with no vertices or primitives sends 1 and 1 and exports one null primitive. Thread i exports vertex i (`exp pos0`, `exp paramN`) and primitive i (`exp prim`: indices in bits 8:0, 18:10 and 28:20, bit 31 a null primitive), as in AMD's public description of primitive export.

**Probes (2026-12-03).** Two mesh shaders of the project's own were compiled with the Series X|S compiler (`-T ms_6_5`, root signature in the source, listing with `-Fc`), run under Wine in a scratch prefix. Both listings say `dx_shader_stage: MESH`, NGG pipeline, wave64 (`enable_wave32: 0`).

| Probe | Root signature | `[numthreads]` |
| --- | --- | --- |
| P1 | `DescriptorTable(SRV(t0)), RootConstants(num32BitConstants=2, b0), CBV(b1)` | 128, 1, 1 |
| P2 | `RootConstants(num32BitConstants=3, b0)` | 64, 1, 1 |

What they show (observed in the listings):
- **Root data starts at `s16`, in root-parameter order, with no padding.** P1: the table pointer is `s16` (loaded through `s[16:17]` after `s17` is zeroed), the two constants are `s17` and `s18`, and the root CBV's address is `s19:s20` (an odd first register: a 64-bit root address is not aligned). P2: the constants are `s16`, `s17`, `s18`. This confirms the inference above for both register layouts.
- **Thread index:** `v_mbcnt_lo/hi` plus `(s3 bits 27:24) << 6` (`s_bfe_u32 sN, s3, 0x40018`, then `v_lshl_add_u32`), as inferred.
- **Group index:** `v_readfirstlane_b32 sN, v5` and `s_lshr_b32 sN, sN, 7` give `SV_GroupID.x`, as inferred.
- **Output counts:** `SetMeshOutputCounts(k0, k1)` becomes one `s_sendmsg 9` (GS_ALLOC_REQ) by thread 0 with `m0 = k1 << 12 | k0`. Counts of 0 or above the declared maximum are replaced by 1 and 1, and that thread then exports one null primitive (`exp prim` of `0x80000000`) and an empty `exp pos0`, as the corpus shows.
- **Exports:** after a barrier, thread i exports primitive i if i is below the primitive count, and vertex i (`exp pos0 ... done`, then `exp paramN`) if i is below the vertex count. A primitive is packed with its indices at bits 0, 10 and 20. The compiler reads each index back as a 10-bit field and replaces the primitive with a null one (bit 31) when an index is not below the vertex count. The translator unpacks 9-bit fields (AMD's public NGG layout, whose bits 9, 19 and 29 are edge flags) and also makes such a primitive degenerate, so the two agree for the counts D3D12 allows (at most 256 vertices).

Evidence class: the same as the sections above (class U: an authorized observation of the licensed compiler, not reproducible from public sources). The listings stay local.

## Open

- **Graphics stages:** root data is probed above; vertex and pixel inputs and exports are not.
- **ACCC-only output:** `xdxc` emits containers that keep DXIL and add ACCC. Which compiler or option emits ACCC-only (DXIL-stripped) containers, like those in the target workload's upscaler component (see the [roadmap](../roadmap.md) scan entry), is open.
- **ACO agreement:** which of these NewBE facts hold for the ACO code (see "Root buffer access").
- **SGPR alignment:** every probe placed its 64-bit root addresses after an even number of SGPRs. Whether an odd count of one-SGPR parameters before a root descriptor inserts a padding SGPR is untested.
- **Overflow threshold:** the probes jump from 6 root dwords to 22. The exact cutoff, and whether overflow is always all-or-nothing, are unmeasured.
- **`s0`–`s3`:** what they hold when root data fits in registers.
- **One compiler build, one host:** a different GDK version may differ.

## Provenance

- **Source:** facts were read from listings that Microsoft's licensed Series X|S shader compiler produced for shaders the project wrote. That compiler is not public, so none of this can be checked against a public source, except the descriptor decode above.
- **Authorization:** the maintainer (@atesahmet0) has stated that Microsoft's authorization for the project's use of its GDK material covers publishing derived observations like these in this repository. The material itself (the compiler, its listings and binaries, and the GDK documentation) is never committed. The authorization record is held privately (the process is proposed in [#661](https://github.com/MacosPorters/betterxen/pull/661)).
- **Reproduction:** only a contributor with the same authorization can reproduce these observations. The descriptor heap probes were rechecked as described above. The claims remain class U because the console compiler observations lack public sources.
