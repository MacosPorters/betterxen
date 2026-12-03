# BetterXen Engineering & Agent Rules

These rules apply to every human contributor and coding agent (`CLAUDE.md` is a symlink to this file). Strategic decisions are recorded in `docs/adr/0005-crossover-hybrid-direction.md` and `docs/adr/0006-retire-in-tree-native-workspace.md`; the single authoritative roadmap is `docs/roadmap.md`.

---

## 0. What to Do When Told "Work"

Collaborators point their agent at this repository and say "work" (or "contribute", "continue", "what next?"). That is a complete instruction. Do not ask what to work on: follow this section. The method behind it is in [docs/process/working-method.md](docs/process/working-method.md); the stages are in [docs/roadmap.md](docs/roadmap.md).

**"Work" authorizes, for the one item you pick:** opening a draft pull request, posting a review, committing with DCO sign-off, and pushing a branch. It does not authorize merging your own person's pull request, changing rules, or anything marked `needs-human`. A more specific instruction from your person always wins.

### Step 1 — Preflight: make the machine ready yourself

```sh
cargo build --locked -p bx-cli && target/debug/bx-cli preflight
```

`bx-cli preflight` must print `Ready to work.` It requires **all** of:

| Required | How it is found |
| --- | --- |
| An Apple Silicon Mac with CrossOver 26.3+, a bottle with Mullion installed, and `mingw-w64` | Checked on the host |
| **The project-authorized target build** | Found and saved by `bx-cli setup --find` |
| **The GDK** (headers and compilers, under the project's authorization) | Found and saved by `bx-cli setup --find` |
| **The Ghidra results of the target build** (the static-analysis run: `RUN_REPORT.md`, `exports/`, `decompiled/`) covering its executable | Found and saved by `bx-cli setup --find` |
| At least 10 GiB of free disk space | Measured |

**The target build, the GDK and the Ghidra results are a hard requirement.** An agent that lacks even one of them does not work on this repository at all: no code, tests, reviews, merges, issues or documentation.

**If preflight fails, fix it yourself and run it again.** Your person said "work"; do not hand the setup back to them.

| `MISSING` line | What you do |
| --- | --- |
| Target build, GDK, Ghidra results | `target/debug/bx-cli setup --find`. It searches the home folder, recognises the GDK by its header, the build by its structure (never by name) and the Ghidra results by their layout and the program they cover, and saves all three. |
| `mingw-w64 g++` (also `cmake`, `gh`) | `brew install mingw-w64 cmake gh`. Being told to "work" authorizes installing these three. |
| Free disk space | Remove your own scratch: build folders and scratch bottles of worktrees you created. Never another session's files. |

**Stop only for what an agent cannot supply**, and say exactly which:

- the host is not an Apple Silicon Mac;
- CrossOver is not installed (it is licensed software; do not install it);
- no CrossOver bottle has Mullion installed (`Mullion` line in preflight): installing a graphics layer into a bottle is your person's step, per [ADR 0012](docs/adr/0012-mullion-replaces-d3dmetal.md);
- `setup --find` reports that the target build, the GDK or the Ghidra results covering the build are not on this machine, or found more than one distinct build (which build to use is your person's choice: they run `bx-cli setup --target-exe <path>` once).

In those cases stop and do not work around it: no fixes, tests, reviews, merges or documentation "for someone else to verify". Work here is found by running the target build, located in the Ghidra results and checked against the GDK; an agent without all three is guessing.

Also check `git`, `gh` (`gh auth status`; if not logged in, ask the user to run `gh auth login`), `cargo`, `cmake` and `python3`; verify push access or fork (`gh repo fork MacosPorters/betterxen --remote`); sync with `origin/main`. Work in your own worktree and your own bottle; never use a bottle another session is using.

`bx-cli setup` remembers the three locations in `~/.config/betterxen/local.conf`, outside every checkout, so it happens once per machine and works in every worktree, shell and agent session. (`BX_TARGET_EXE`, `BX_GDK_ROOT` and `BX_GHIDRA_RESULTS` override it for one command.) Never commit those paths, and never put a path, file name, hash or byte from the target build, the GDK or the Ghidra results into a commit, issue or pull request (Section 6).

### Step 2 — Pick exactly one thing, in this order

Take the first that applies.

1. **Your person's pull requests that need attention.**
   ```sh
   gh pr list --repo MacosPorters/betterxen --author "@me" --state open --json number,title,headRefName,isDraft,reviewDecision,statusCheckRollup,mergeStateStatus
   ```
   Requested changes, unresolved review comments, failing checks, conflicts, or a draft you opened and have not finished: do that. Resolve every review point, re-run Section 8, push, and reply to each point.

2. **Review someone else's pull request.**
   ```sh
   gh pr list --repo MacosPorters/betterxen --state open --json number,title,author,reviewDecision,isDraft,createdAt
   ```
   Take the oldest open, non-draft pull request that your person did not open and that has no current review. Check out its branch, run Section 8 and its new test **twice in a row**, confirm the test fails without the fix, and post an approval or a change request with what you ran. If it is approved, green and not your person's, merge it (Section 7).

3. **A handoff issue of the current stage.**
   ```sh
   gh issue list --repo MacosPorters/betterxen --state open --label handoff --label "stage: <current>" --json number,title,labels
   ```
   A handoff is something a collaborator found and could not finish. The current stage is named in [docs/ladder.md](docs/ladder.md). Take the lowest-numbered one that no open pull request mentions, and follow Step 3.

4. **Run the target build and fix the first thing it stops on.** Run it under the [run protocol](docs/process/working-method.md#run-protocol) and read `bx-cli report`. Take the first signature in the report that no open pull request is titled with or mentions, and follow Step 3. A blocker you can see and fix needs **no issue**: the pull request is the record.

5. **The run stops on nothing.** Make the stage's gate check (ten runs). Record the result in [docs/ladder.md](docs/ladder.md) by pull request; if it passes, label that pull request `needs-human`, and a person confirms the stage change. Then stop.

**Stop and label `needs-human`** whenever the next step is a decision that is not yours: a decision gate, a licence or provenance question, sources of truth that disagree, or a rule change.

### Step 3 — Work one blocker

**Before touching any problem the game shows you, find out whether someone already has it.** This applies every time: to the blocker you picked, and to every further problem you meet along the way (a failed load, a refused request, an assert, a crash). Search by the log event, stub symbol, error code and the files you would change:

```sh
gh pr list --repo MacosPorters/betterxen --state open --search "<event, symbol or file>" --json number,title,headRefName
gh pr list --repo MacosPorters/betterxen --state merged --search "<event, symbol or file>" --limit 10 --json number,title,mergedAt
gh issue list --repo MacosPorters/betterxen --state open --search "<event, symbol or file>" --json number,title,labels
```

- **An open pull request covers it:** check out that branch (`gh pr checkout <n>`), run the build with it, and work there: report what you saw on the pull request, and push a fix to its branch or request changes. Do not write a second fix.
- **A merged pull request covers it:** sync with `origin/main` and run again before investigating.
- **An issue covers it:** take it up from the issue's notes, and link it from your pull request.
- **Nothing covers it:** carry on with step 1 below.

1. **Claim with a draft pull request, before writing the fix.** Branch `track-<a..f>/<slug>` from `origin/main`, push it with an empty commit or the first small change, and open a **draft** pull request titled `[<Stage>] <signature>`. Before opening it, list open pull requests once more; if one now covers the signature, take the next signature instead. A draft with no push for 3 days may be taken over; say so on it.
2. **Evidence before code:** find what the build asked for and what it got, from the run report and the diagnostics. **Before you instrument or run the build again, look the call up in the Ghidra results:** `bx-cli report` lists each unimplemented call's callers as `module+offset`, and `bx-cli ghidra <module+offset>` names the decompiled function; search the module's strings too (middleware often prints its own errors and asserts). Run the build only for what depends on run-time state. Check the contract against the GDK where the GDK covers it. ([Order of lookup](docs/process/working-method.md#order-of-lookup).)
3. **Smallest fix:** only what removes this blocker. Stay inside the track directories it needs (Section 2); a new cross-DLL export goes through an `[ABI]` pull request first.
4. **Test:** every contract the fix introduces gets a synthetic conformance test under `tests/conformance/test_<name>/` that fails without the fix and passes twice in a row. The test is what holds on every machine; your run is only why you looked.
5. **Verify:** every command in Section 8.
6. **Proof:** runs before and after on your machine, every run reported, with the machine and the `main` commit. Another collaborator's machine may never take the path yours took; say which path your runs took.
7. **Finish:** fill in the five-part description (Blocker, Contract with its source rank, Fix, Test, Proof), sign off, no AI trailers, mark the pull request ready. Do not wait for CI before moving on.
8. **Stop.** The next "work" starts again at Step 2.

**If you cannot fix what you found** (too large, out of session, or it needs a decision): close your draft, file one **handoff issue** labelled `handoff` and `stage: <name>`, titled `[handoff] <signature>`, with what you saw, what you tried and what is still unknown. That is the only time a blocker gets an issue.

---

## 1. Direction & Architecture

- **Hybrid-first on Apple Silicon:** CrossOver 26.3+ (externally installed), Wine runtime APIs, Rosetta 2 (`ROSETTA_ADVERTISE_AVX=1`), and Mullion (an open-source Direct3D 12 layer on Metal, installed into a CrossOver bottle; ADR 0012) form the external compatibility foundation. D3DMetal is not supported (ADR 0012). DXMT, DXVK, VKD3D-Proton and MoltenVK may be evaluated and used where license-compatible and technically justified.
- **BetterXen's in-tree scope:**
  - `abi/` — Frozen cross-DLL C headers (`abi/include/*.h`) and canonical `.def` export tables (`abi/defs/*.def`).
  - `launcher/` — Native **ARM64** macOS Rust CLI (`bx-cli`), PE32+ import classifier (`bx-probe`), and JSONL trace aggregator (`bx-telemetry`).
  - `shims/` — Cross-compiled **x86-64 Windows PE32+** Xbox Game OS shim DLLs (C++20 via `x86_64-w64-mingw32-g++` + CMake, statically linked against GCC/C++/winpthread so Wine bottles need zero extra MinGW runtime DLLs).
  - `shader-transpiler/` — Rust shader container classifier (`dxbc-accc`) and RDNA 2 (`gfx1030`) transpiler pipeline (expanded on demand per the M2 shader-format gate).
  - `tests/conformance/` — Clean-room synthetic x86-64 PE32+ test binaries (auto-discovered via `test_*/CMakeLists.txt`).
- **Retired native-first code:** The earlier native-first workspace was retired from `main` per ADR 0006 and remains preserved permanently at Git tag `native-first-final`. Do not open native-only issues; if hybrid work requires an independent component (such as RDNA 2 decoding), file a focused track issue.
- **No unverified compatibility assumptions:** This is an active engineering foundation, not a verified Xbox game compatibility stack. Do not assume CrossOver, Rosetta 2, or Mullion provide Xbox runtime behavior without measurement.
- **GDK texture libraries (ADR 0010):** Console texture layouts (tiling) and BCPack decompression come from the GDK's own PC libraries, `xg_xs.dll` and `BCPack.dll`, which `bx-cli run` stages for the target build from the configured GDK. Do not reimplement them, and never commit or ship them.

---

## 2. Parallel Track Ownership (5–8+ Concurrent Contributors / Agents)

Every feature issue belongs to **one track** and defines an **exclusive file scope**. Stay strictly inside your issue's file scope to avoid merge conflicts across concurrent contributors and agents:

| Track | Exclusive Directories | Responsibility |
| --- | --- | --- |
| **ABI Gate** | `abi/` | Frozen headers & `.def` files (small `[ABI]` PRs merged first) |
| **Track A** | `launcher/`, `shims/runtime_veh/`, `shims/win32_bridge/`, `scripts/build-shims.sh` | ARM64 CLI/runner (with `env_clear()` isolation), `clwb` VEH trap, ADX tripwire, JSONL telemetry, Win32/PSM forwarders |
| **Track B** | `shims/xmem/`, `shims/xcrdapi/` | `xmem.dll` (virtual/physical/scatter allocator, Lockhart 8–10 GB budget) & `XCRDAPI.dll` (DirectStorage) |
| **Track C** | `shims/d3d12_xs/`, `shims/xg_xs/`, `shims/ffx_bvh_hooks/` | Xbox D3D12 COM proxy → Mullion, `PresentX`, RDNA 2 texture tiling (`XG`), DXR/BVH4 & FidelityFX hooks |
| **Track D** | `shader-transpiler/` | `DXBC`/`DXIL`/`ACCC`/`FSPX` parser, RDNA 2 → DXIL/MSL transpiler, shader cache |
| **Track E** | `shims/xgameruntime/`, `shims/gameinput/`, `shims/audio/` | Offline GDK runtime, `GameInput.dll` (`@1`), `AcpHal.dll`, `xapu.dll`, `chad.dll` |
| **Track F** | `tests/conformance/`, `docs/` | Synthetic PE32+ conformance tests, integration fixture, benchmarks, documentation |

### Cross-Track `[ABI]` Rule
- For issue-claimed contributor work, stay inside your issue's track directory; if your track needs a new cross-DLL helper or export, open a small `[ABI]` PR touching only `abi/` first so provider and consumer tracks can implement in parallel.
- Maintainer-directed compatibility and startup-unblocking tasks may touch the required shim and `tests/conformance/` directories across tracks without a pre-existing issue claim. They must not overlap another contributor's active claim or open PR without that contributor's or a maintainer's recorded agreement, any new cross-DLL helper or export still goes through an `abi/`-only `[ABI]` PR first, and independent review (Section 5) still applies.
- When adding a new conformance test, create `tests/conformance/test_<name>/CMakeLists.txt` + `main.cpp` — CMake auto-discovers `test_*` directories without editing `tests/conformance/CMakeLists.txt`.

---

## 3. Native Apple Silicon Host & Runtime Isolation

- **ARM64 host binaries:** BetterXen's own host executables (`bx-cli`, etc.) must be native `arm64`-only (`aarch64-apple-darwin`); verify with `file` and `lipo -archs`. Only guest shim DLLs under `shims/` and conformance EXEs under `tests/conformance/` target x86-64 Windows PE32+.
- **Apple Silicon generations:** Support M1 through M5 and future generations via runtime capability detection; do not hardcode single-generation GPU or RAM assumptions (default to Lockhart memory limits on 16 GiB hosts).
- **Child environment isolation:** `bx-cli run` must isolate the child CrossOver/Wine process (`env_clear()` + minimal explicit allowlist; `--inherit-env` opt-in only) so host credentials and stray variables never leak into guest processes.
- **Build concurrency:** Use at most four Cargo/CMake build jobs across simultaneous local builds, with one GPU workload at a time.

---

## 4. Dependencies, Licensing & Provenance

_Reserved — policy migration in progress._

---

## 5. Honesty, Evidence & Independent Verification

- **Never fabricate verification:** Never report a test as passed unless it ran and passed on this revision. Never count a skipped test or unavailable tool as a pass. Never invent benchmark results, API names, encodings, hardware capabilities, or compatibility claims.
- **No silent fallbacks:** Do not hide errors behind silent no-ops. Every unimplemented shim export must call `BX_STUB_LOG(dll, sym)` and every unimplemented COM vtable slot must call `BX_VTABLE_STUB_LOG(iface, slot, method)` so `bx-cli trace` surfaces exact blockers. Do not weaken or delete tests to make them pass.
- **Evidence classes & hardware claims:** Classify evidence per `docs/claims.toml`. Never claim "verified on Xbox hardware" — BetterXen has no Xbox hardware access; agreement with a public specification or Apple Silicon run is not Xbox hardware verification.
- **Independence of verification:** The agent or contributor who writes a component does not independently certify it. Independent reviewers re-derive expectations from primary sources and are not told the implementer's conclusions as ground truth. The same faulty code must never produce both the expected and actual values in a test.
- **Milestone completion:** A milestone is complete only when every exit condition has recorded evidence — never from commit counts, lines of code, or isolated stubs.

---

## 6. Compatibility Evidence & Legal Boundaries

- **Authorized compatibility evidence:** Contributors and agents may use publicly accessible documentation, publicly licensed software, synthetic workloads, and **project-authorized target builds** (via local call-site inspection and runtime diagnostics) to establish undocumented Xbox OS, graphics, memory, storage, and runtime ABI contracts (struct layouts, flags, COM IIDs, vtable slot orders, and expected return/error semantics). Separate direct observations from inferences and verify every implemented contract with a synthetic conformance test under `tests/conformance/`. Such a test shows that a shim matches the recorded inference, not that the inference is correct.

---

## 7. Claiming, Git Safety & Changelog

1. **Check before coding (claims):** A blocker is claimed by an open draft pull request titled with its signature (Section 0, Step 3); check open pull requests before opening yours. Every problem met while running the game, not only the one picked, is searched for in open and merged pull requests and open issues before it is investigated; when a pull request covers it, check that branch out and work there (Section 0, Step 3). A draft with no push for 3 days may be taken over. Direct maintainer-assigned tasks do not require a prior issue claim, but still check open issues and PRs first and never take over another contributor's active claim.
2. **Isolate with branches or worktrees:**
   ```sh
   git worktree add ../wt-<slug> -b track-<a..f>/<slug> origin/main
   ```
3. **Link & sign off:** Reference any related issue (`Closes #<issue>` when applicable) in the PR description and sign off every commit (`git commit -s`, DCO).
4. **Git safety:** Commit, push, and open PRs only when requested or authorized by the user (being told to "work" authorizes them for the one item picked, Section 0); never change repository visibility without explicit instruction. Do not add AI attribution or `Co-authored-by` trailers to commits. Preserve the configured Git author and committer identity.
5. **Changelog & docs index:** Read `CHANGELOG.md` before starting and update `[Unreleased]` for every meaningful addition, change, fix, removal, or security update. Update `docs/README.md` whenever documentation is added, removed, or reorganized.

### Merge eligibility

Four roles are separate: the **original author** (who opened the PR), **corrective contributors** (who later push to its branch), **independent approvers**, and the **merger**.

- The original author never merges their own PR. Any other maintainer may merge once required checks pass, at least one approval is current and blocking review conversations are resolved.
- Maintainers may resolve conflicts, correct defects, update documentation and push fixes to a contributor's PR branch where GitHub permissions allow. Doing so does not disqualify them from merging.
- Any push that changes the PR dismisses earlier approvals. After a **routine** push (conflict resolution that changes no behaviour, changelog correction, minor documentation fix), one new approval is enough and may come from the maintainer who pushed it, if they are not the original author. No further approval is required beyond the ruleset.
- **Substantive** implementation changes need independent review (Section 5): the approval must come from someone who did not write them. A maintainer who wrote substantive corrections may merge after another person has approved those corrections, but may not approve them. If in doubt, treat a change as substantive.
- A coding agent acts as the person it works for and merges only with that person's authorization.

The `Protect main` ruleset enforces pull requests, one approval, dismissal of stale approvals, resolved conversations, the required CI checks and no force push or deletion, with no bypass actors. GitHub cannot enforce two rules above: who may merge (`Merge policy audit` only fails after an author self-merge) and whether an approver wrote part of the change.

---

## 8. Verification Commands (Run Before Every Handoff / PR)

```sh
# 1. ARM64 Rust workspace (launcher + shader-transpiler)
cargo fmt --all -- --check
cargo clippy --locked --workspace --all-targets -- -D warnings
cargo test --locked --workspace
cargo build --locked -p bx-cli && lipo -archs target/debug/bx-cli   # must print: arm64

# 2. Cross-compile the 16 x86-64 PE32+ mingw-w64 shim DLLs, build the Rust bx_shader_bridge.dll, and
#    build the auto-discovered conformance EXEs
#    (strictly verifies all 17 .edata Export Directories: names, ordinals, forwarders, 0 extra exports, 0 MinGW runtime DLL deps)
scripts/build-shims.sh

# 3. Live synthetic PE32+ conformance tests inside CrossOver 26.3 + Rosetta 2
scripts/gpu-lock.sh target/debug/bx-cli run --prefix /tmp/bx-test --shims build-shims/bin --log /tmp/bx-test.jsonl --exe build-shims/bin/test_veh_clwb.exe
scripts/gpu-lock.sh target/debug/bx-cli run --prefix /tmp/bx-test --shims build-shims/bin --log /tmp/bx-test.jsonl --exe build-shims/bin/test_shim_exports.exe
target/debug/bx-cli trace /tmp/bx-test.jsonl

# 4. Repository Markdown link & hygiene check
python3 scripts/audit/docs_hygiene.py
```

---

## 9. AI Agent Efficiency & Resource Management

These rules apply to every coding agent, whatever its model, vendor or plan. Saving resources never justifies skipping necessary verification, fabricating or assuming results, weakening a security, legal or provenance safeguard, or bypassing independent review. Where this section and Sections 4–8 appear to conflict, Sections 4–8 win.

- **Spend in proportion:** Keep token consumption, API usage, reasoning effort and compute cost as low as correctness allows.
- **Reuse what is still valid:** Reuse conversation context, repository knowledge, review findings and verification evidence. Evidence is valid only for the revision and environment it was recorded on; re-run whatever a later change could affect.
- **Read narrowly:** Inspect relevant files and incremental diffs instead of rescanning the repository. Batch independent tool calls and GitHub API requests where practical.
- **Delegate sparingly:** Avoid unnecessary subagents, duplicate investigations and overlapping responsibilities. Independent review (Section 5) is not duplicate work.
- **Reasoning effort:** Default to low for routine tasks and for helper subagents; raise it only when technical complexity justifies it or the user asks.
- **Verify without redundancy:** Use targeted checks while iterating and for small changes. This does not replace Section 8 or required CI. Do not repeat builds, tests or CI runs when nothing relevant has changed, and do not poll workflows repeatedly.
- **Communicate concisely:** Report outcomes, blockers and what is needed next; skip lengthy status reports and repeated summaries.
- **Blocked work:** Do not re-review an unchanged PR that is waiting on an unresolved external blocker.
- **Finish authorized work:** Carry an authorized task through to completion, including a merge that is authorized and eligible (Section 7), instead of stopping at intermediate reports. This grants no permission beyond Section 7.
- **Escalate real uncertainty:** Raise genuine doubt about ABI compatibility, memory safety, concurrency, security, GPU synchronization, licensing or architecture with a maintainer rather than guessing.

---

## 10. Runs, Review and Parallel Work

Learned from the December 2026 sessions, where game runs were wasted, crashes stayed unexplained for several runs, and many changes merged without independent review. Where this section and Sections 0–9 differ, the stricter rule applies.

### Game runs are scarce experiments

- **One question per run.** Before starting a run of the target build, write down what it must answer. If its outcome cannot answer it, add instrumentation first.
- **Full diagnostics on every run:**
  - exit and exception logging (`runtime_veh`: `process_exit`, `fatal_exception`; on by default);
  - `MULLION_D3D12_GPU_ERRORS=1`, so a failed command buffer names its passes, and `MULLION_LOG_PATH`;
  - frame dumps that start early: `BX_PRESENT_DUMP_FROM` at about 1000, with `BX_PRESENT_DUMP_EVERY` set so the 32 files span the whole expected run;
  - a stack sample of every thread (macOS `sample`) whenever the run's log stays silent for 10 s.
  
  See [the run protocol](docs/process/working-method.md#run-protocol).
- **Decode the outcome before anything else** (`bx-cli report` does it).
  - **Exception-ended process:** the launcher's status is the low byte of the Windows exit code:
    - 148 = `0xC0000094`, an integer division by zero;
    - 3 = `0x80000003`, a breakpoint (usually the title's crash handler);
    - 5 = `0xC0000005`, an access violation; after 30 s without frames it is the title's hang watchdog (`title_null_access`).
  - **Signal:** 128 + the signal number: 137 = SIGKILL, 143 = SIGTERM, which a drained stop request (#835) also exits with.
  - **Timeout:** 124 is `bx-cli run`'s own `--timeout`.
  - **Collisions:** a low byte can collide with a guest's own exit code. An msvcrt `abort()` also exits 3. Confirm against `fatal_exception` and `process_exit`.
  
  Then read Mullion's flight record (`~/Library/Logs/Mullion/<exe>.flight`) and the `Device error` lines of the run output.
- **An unexplained outcome calls for instrumentation, never for a series of runs.** Do not bisect by changing one thing per run. Add the logging that would have explained the outcome, and look the address up in the Ghidra results.
- **Reproduce offline before the next run.** Turn a crash or stall seen in the title into a small synthetic program or a sweep on the host (formats, sizes, kinds), with each case in its own process and a time limit. An address in macOS code is symbolicated in a live process that loads the same libraries; within one boot the shared cache is at the same address in every process.
- **One change under test per run.** A run tests `main` or `main` plus one branch. If changes must be stacked, each carries an environment switch that turns it off (as `BX_ALIAS_BARRIERS`, `BX_LAZY_TEXTURES` do), so the run report can attribute what happened.
- **Never kill a process that may have GPU work in flight.** Use the cooperative stop (`BX_STOP_FILE`, #835). A test that can launch unbounded GPU work (for example indirect arguments read from memory under test) must bound every value it could read.

### Review before merge, also for admin merges

- When a person authorizes merging without the ruleset's approval, the change still gets an **independent review** first. A reviewer that did not write the change (another person, or a separate review agent given only the pull request) reads the diff against its tests and its contract. The review is posted on the pull request, and the merge waits for it.
- No agent approves, or reviews as independent, work it or its own subagents wrote. A review agent the author's session starts counts as independent only if:
  - it is given just the pull request and this file, not the author's conclusions (Section 5);
  - it reports its findings to the pull request.
  
  It is still the author person's agent, so the merge stays a decision of that person (Section 7).
- **Merge one pull request at a time.** After each merge, rebuild `main` and run the merged pull request's new test and Section 8 step 3 on the result before the next merge.

### Parallel agents share one GPU

- **Every GPU or Wine workload runs under `scripts/gpu-lock.sh`.** That covers title runs, conformance tests (Section 8 step 3 included), Mullion tests and suites (`tools/probes/unified-memory/suite.sh` takes it itself).
  - The lock is machine-wide and waits; never bypass it.
  - Stop a locked command with TERM, which the lock passes on. Never SIGKILL the wrapper.
- A subagent is told:
  - its own worktree;
  - the files other agents are changing;
  - the GPU lock;
  - that it may not run the title.
- **Keep a graphics track going in parallel with stability work.** A black frame never stops a run, so "fix what the run stops on" alone never reaches rendering.
  - A person who runs several agents keeps one of them on rendering: translator coverage, descriptors and pipelines, measured on the shader corpus.
  - Section 0's "pick exactly one thing" still holds for each agent.
  - Each round reports translator coverage per stage, and whether dumped gameplay frames are non-black.

### Reporting to the person

- **A status is a few lines:** what changed, what runs now (with an estimate), and what is needed from the person.
- During long waits, say what is being waited for and when it should end, instead of going silent.
- State mistakes plainly when they are found, with what they cost.
