# Ladder: current stage and gate results

This page replaces the pinned ladder issue (#724). It records the stage the target build is in, the stage's gate, the latest gate result, and dated status notes. Change it by pull request; a stage change needs a person's confirmation (label the pull request `needs-human`).

Nothing from the target build may be added here: no bytes, file names, hashes or addresses.

## Current stage: Picture

- **Decision:** the repository owner's, 2026-11-30 ([roadmap](roadmap.md)). Boot was left without its ten-run gate having been run under the run protocol.
- **Gate:** in 10 of 10 runs of current `main`, the first reference screen matches the reference image within the agreed tolerance, and every pipeline drawn with is a translated pipeline, with none skipped. It is judged on a 16 GB Apple Silicon Mac. Method: [working method](process/working-method.md#run-protocol).
- **Latest gate result:** not run. The reference image is not in place yet.

Stages: Boot → **Picture** → Menus → World → Fidelity → Playable. Blockers of the current stage carry the label `stage: picture`.

## How to record a gate run

A gate run adds a dated entry under *Status notes*, by pull request. The entry records:
- all ten runs, every one counted;
- the machine;
- the `main` commit;
- the Mullion build.

If the gate passes, label the pull request `needs-human`; a person confirms the stage change.

## Status notes

**2026-12-04** — Apple M5, 16 GB, macOS 27.2.1, CrossOver 26.3, Mullion upstream `main` plus [dttdrv/mullion#438](https://github.com/dttdrv/mullion/pull/438), `main` around 48f35d46. These were single runs with full diagnostics, not the gate.
- **Gameplay reached:** the build reaches gameplay in about 2–5 minutes.
- **Crash fixed:** a crash 15–44 s into gameplay (exit status 148, an integer division by zero in the GPU driver's sparse tile-size query) is fixed by #858.
- **Next stop:** the build then ran 162 s of gameplay. It ended with its own hang watchdog after command recording stopped; this was a CPU-side hang with no GPU error, and its cause is not yet known. The run script now samples thread stacks on a stall.
- **Picture:** gameplay frames are still black. Most of the frame's passes are not translated yet. Mesh-shader passes are now translated, depth-only passes included (#848, #863). Translator coverage of the local pixel-shader corpus is about 75 % after #851–#856.
- **Memory:** the process footprint is 4.0–5.7 GB.

**2026-12-02** — Apple M5, 16 GB, CrossOver 26.3, then on D3DMetal. The menu art screen is drawn in full colour and animates.

**2026-11-30** — With #758 (PresentX composes its planes), the build's first-run screens reach the window.

Earlier notes are on #724.
