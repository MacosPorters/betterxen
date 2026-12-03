# Parallel Track Architecture

BetterXen is organized so several contributors and coding agents can work at the same time without merge conflicts: the code is split into tracks, each with its own directories, around one frozen `abi/` contract.

This page describes the layout. The rules themselves are in [AGENTS.md](../../AGENTS.md) (Sections 0, 2 and 7), and [docs/process/working-method.md](../process/working-method.md) explains the method behind them. Where this page and those disagree, they are right.

## Tracks and directories

| Directory | Track | Language / build | Purpose |
| --- | --- | --- | --- |
| `abi/` | ABI gate | C headers, `.def` | Cross-DLL contracts (`bx_log.h`, `bx_config.h`, `bx_xmem_internal.h`, `bx_shader_bridge.h`) and the canonical export list of every shim DLL |
| `launcher/` | A | Rust (`aarch64-apple-darwin`) | `bx-cli` (setup, preflight, run, report), `bx-probe` (PE32+ import classifier), `bx-telemetry` (JSONL trace aggregator) |
| `shims/runtime_veh/` | A | C++20 (`mingw-w64`) | `bx_runtime_veh.dll`: traps for instructions Rosetta 2 lacks, structured logging, fault diagnostics, the retry for faults on pages being remapped |
| `shims/win32_bridge/` | A | C++20 (`mingw-w64`) | PSM AppNotify stubs and `ext-ms-win-rtcore-ntuser-*` forwarders; not loaded for static imports under CrossOver ([ADR 0007](../adr/0007-api-set-shims-under-crossover.md)) |
| `shims/xmem/` | B | C++20 (`mingw-w64`) | `xmem.dll`: Xbox virtual and physical memory APIs, physical page mapping, the Lockhart memory budget |
| `shims/xcrdapi/` | B | C++20 (`mingw-w64`) | `XCRDAPI.dll`: DirectStorage factory, queues, zlib and BCPack requests |
| `shims/d3d12_xs/` | C | C++20 (`mingw-w64`) | `d3d12_xs.dll`: Xbox-layout Direct3D 12 objects over the host's Direct3D 12 ([ADR 0009](../adr/0009-xbox-layout-d3d12-objects.md)), `PresentX`, resources in title memory, console pipelines translated at first draw |
| `shims/xg_xs/` | C | C++20 (`mingw-w64`) | `xg_xs.dll`: BetterXen's texture-layout shim. For the target build `bx-cli run` stages the GDK's own library in its place ([ADR 0010](../adr/0010-gdk-texture-libraries.md)) |
| `shims/ffx_bvh_hooks/` | C | C++20 (`mingw-w64`) | Reserved for upscaler and BVH work |
| `shader-transpiler/` | D | Rust | `gfx10-translate` (RDNA 2 decoder and translator to HLSL), `dxbc-accc` (container classifier and the C interface, built for Windows as `bx_shader_bridge.dll`) |
| `shims/xgameruntime/` | E | C++20 (`mingw-w64`) | `xgameruntime.dll`: offline GDK runtime (task queues, async, users, saves, packages) |
| `shims/gameinput/`, `shims/audio/` | E | C++20 (`mingw-w64`) | `GameInput.dll`, and `AcpHal.dll`, `xapu.dll`, `chad.dll` |
| `tests/conformance/`, `docs/` | F | C++20 (`mingw-w64`), Markdown | Synthetic test programs, one folder each (`test_<name>/`), discovered automatically; documentation |

The earlier native-first workspace was retired from `main` by [ADR 0006](../adr/0006-retire-in-tree-native-workspace.md) and is preserved at the Git tag `native-first-final`.

## How the tracks stay apart

- **One blocker, one pull request.** Work is found by running the target build and taking the first thing it stops on. A draft pull request titled with the blocker's signature is the claim; open pull requests are checked first, and a pull request that already covers the problem is worked on, not duplicated.
- **Stay in the track's directories.** A fix touches only the directories its blocker needs. Maintainer-directed startup and compatibility work may cross tracks, without overlapping anyone's open claim.
- **ABI first.** A new cross-DLL helper or export starts as a small `[ABI]` pull request that touches only `abi/`, so the provider and the consumer can be written in parallel. The header carries the contract; the `.def` line arrives with the implementation, because the build verifies every export.
- **Tests never collide.** A conformance test is its own folder, `tests/conformance/test_<name>/` with a `CMakeLists.txt` and a `main.cpp`. Nothing shared is edited to add one.
- **Branches.** `track-<a..f>/<slug>` from `origin/main`, in the contributor's own worktree and their own CrossOver bottle.

## Stages, not milestones

The first three milestones (M0 to M2) were defined by subsystems and synthetic tests, and are history. Since then progress is measured in stages of what the target build does: Boot, Picture, Menus, World, Fidelity, Playable. [docs/roadmap.md](../roadmap.md) is the single authoritative roadmap and names the current stage.

## Verification before a pull request

The commands are in [AGENTS.md](../../AGENTS.md) Section 8: the Rust checks, `scripts/build-shims.sh` (which also verifies every DLL's exports), the live conformance tests under CrossOver, and the documentation check.
