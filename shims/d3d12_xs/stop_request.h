#pragma once

/*
 * A stop the title cannot be killed into (#823).
 *
 * On Apple Silicon, a process killed while the GPU still has its work (SIGKILL, `wineserver -k`)
 * can stay in the kernel's exit forever: `ps` shows it in state E, it ignores every signal and it
 * keeps several GB of wired GPU memory until the Mac reboots. Seen on D3DMetal during GPU stalls,
 * and on Mullion also when a healthy run was stopped while it was drawing.
 *
 * So `bx-cli run` asks first. It names a file in BX_STOP_FILE (a Windows path), and when a timeout
 * or signal stops the run it creates that file and waits before it sends any signal. Here a thread
 * looks for the file. When it appears:
 *   1. no further submission reaches a host queue (each is dropped and the first one is logged);
 *   2. once the submissions in progress have returned, each host queue this layer has submitted
 *      to gets a fence signal, and the thread waits for all of them, at most kDrainLimit;
 *   3. if every queue drained, it logs that and ends the process with kStopExitCode, with no GPU
 *      work left. If one did not, the GPU is stalled: it creates BX_STOP_FILE + kStallSuffix,
 *      logs which, and leaves the stop to bx-cli, since exiting would leave the same stuck
 *      process a kill does. On that file bx-cli waits longer (`--stall-grace`, 60 s) before any
 *      signal, so the title's own hang watchdog can end the process first.
 *
 * Without BX_STOP_FILE nothing here runs, and a submission costs one relaxed atomic load.
 */

#include <d3d12.h>

/* Exit code of a process ended by a drained stop request: 128 + SIGTERM, as for a stopped run. */
constexpr unsigned kStopExitCode = 143;

/* Appended to BX_STOP_FILE to name the file that tells bx-cli the GPU is stalled. */
constexpr const char kStallSuffix[] = ".stalled";

/* Called with each host queue before work is submitted to it. Returns false once a stop was
 * requested: the caller then does not submit. Remembers the queue (one reference) for the drain.
 * A caller that returns true must call bx_stop_submission_done() when its submission returned. */
bool bx_stop_begin_submission(ID3D12CommandQueue* queue);
void bx_stop_submission_done();

/* Scope form of the two calls above. */
class BxStopSubmission {
public:
    explicit BxStopSubmission(ID3D12CommandQueue* queue) : allowed_(bx_stop_begin_submission(queue)) {}
    ~BxStopSubmission() {
        if (allowed_) bx_stop_submission_done();
    }
    BxStopSubmission(const BxStopSubmission&) = delete;
    BxStopSubmission& operator=(const BxStopSubmission&) = delete;
    bool allowed() const { return allowed_; }

private:
    bool allowed_;
};
