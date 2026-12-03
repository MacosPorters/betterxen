//! Supervision for `bx-cli run` (#408): the launcher gets its own process group, and a timeout
//! or signal stops that group and then the environment's `wineserver`.
//!
//! The `wineserver` is stopped only after a timeout or signal, never after a normal exit,
//! because it ends every program in that bottle or prefix, not only this run's.
//!
//! A stop first asks: when the guest was given a stop-request file (`BX_STOP_FILE`), that file is
//! created and the guest gets [`STOP_REQUEST_WAIT`] to end itself. `d3d12_xs` then drains its GPU
//! queues and ends the process with no GPU work left. Only a guest still live after that gets
//! signals (#823). A guest whose queues do not drain reports a GPU stall by writing the stall
//! marker ([`stall_marker`]); it then gets a longer [`STALL_GRACE`] to end itself (a title's own
//! hang watchdog ends it 30-40 s after rendering stops), and no signal is sent before that ends.
//! A stop then sends SIGTERM and waits out a grace period before SIGKILL. A guest
//! that exits on SIGTERM is not killed: SIGKILL of a GPU-stalled guest can leave Wine stuck exiting
//! (`ps` state containing `E`) and holding wired GPU memory until reboot. `bx-cli run` refuses
//! to start while such a process is already there.

use std::io::IsTerminal;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::{Child, Command, ExitStatus, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU64, Ordering};
use std::time::{Duration, Instant};

const POLL: Duration = Duration::from_millis(50);
/// How long the guest group has to exit after SIGTERM before SIGKILL (#823).
/// A guest that exits in this window is left alone. Unit tests pass a shorter grace.
const GRACE: Duration = Duration::from_secs(5);
const SERVER_WAIT: Duration = Duration::from_secs(15);
/// How long a guest that was asked to stop (#823) has to end itself before it gets signals.
/// `d3d12_xs` gives submissions in progress 5 s and its queues 10 s to drain.
pub const STOP_REQUEST_WAIT: Duration = Duration::from_secs(20);
/// How long a guest that reported a GPU stall after a stop request (#823) has to end itself
/// before it gets any signal, counted from the report. A process killed with GPU work stuck in
/// flight can stay in the kernel's exit for good, holding wired GPU memory until reboot, while a
/// stalled title's own hang watchdog ends it cleanly 30-40 s after rendering stops (5 of 5 runs
/// in #823). `bx-cli run --stall-grace` overrides it.
pub const STALL_GRACE: Duration = Duration::from_secs(60);

/// The file a guest creates when it cannot drain its GPU queues after a stop request: the stop
/// file's path with `.stalled` appended. `d3d12_xs` appends the same suffix to the Windows path in
/// `BX_STOP_FILE`, which names the same file.
pub fn stall_marker(stop_file: &Path) -> std::path::PathBuf {
    let mut name = stop_file.as_os_str().to_owned();
    name.push(".stalled");
    name.into()
}

/// A launcher event worth keeping in the run log: an event name and its detail.
pub type Note<'a> = &'a mut dyn FnMut(&str, &str);

/// Signals that stop the run: the guest group is terminated and the environment cleaned up.
/// SIGQUIT (Ctrl-\) is included so it cannot kill `bx-cli` and leave the guest running (#461).
const STOP_SIGNALS: [libc::c_int; 4] = [libc::SIGINT, libc::SIGTERM, libc::SIGHUP, libc::SIGQUIT];

static SIGNAL: AtomicI32 = AtomicI32::new(0);
static SUSPEND: AtomicBool = AtomicBool::new(false);
/// Total time this process has spent suspended inside [`supervise`], in nanoseconds.
static SUSPENDED_NANOS: AtomicU64 = AtomicU64::new(0);

extern "C" fn note_signal(signal: libc::c_int) {
    SIGNAL.store(signal, Ordering::SeqCst);
}

extern "C" fn note_suspend(_signal: libc::c_int) {
    SUSPEND.store(true, Ordering::SeqCst);
}

/// Installs `handler` for `signal` unless the disposition this process inherited is `SIG_IGN`.
/// Returns whether the handler was installed.
///
/// A signal the caller chose to ignore (`nohup`, or a `&` job of a non-interactive shell) stays
/// ignored, so it cannot stop the run or the bottle (#461).
fn install_unless_ignored(signal: libc::c_int, handler: extern "C" fn(libc::c_int)) -> bool {
    // SAFETY: `current` is a valid, writable sigaction; a null new action only queries. The
    // handlers passed here only store to an atomic, which is async-signal-safe.
    unsafe {
        let mut current: libc::sigaction = std::mem::zeroed();
        if libc::sigaction(signal, std::ptr::null(), &mut current) == 0
            && current.sa_sigaction == libc::SIG_IGN
        {
            return false;
        }
        libc::signal(signal, handler as libc::sighandler_t) != libc::SIG_ERR
    }
}

/// Records SIGINT, SIGTERM, SIGHUP and SIGQUIT instead of dying, so the run can be cleaned up,
/// and records SIGTSTP (Ctrl-Z) so the guest group can be suspended together with `bx-cli`.
/// Signals that were inherited as ignored are left ignored.
///
/// SIGTSTP is only acted on inside [`supervise`]. A Ctrl-Z typed while nothing is being
/// supervised (for example while shims are copied) has no visible effect until the next
/// supervised phase starts, which is then suspended at once.
pub fn install_signal_handlers() {
    for signal in STOP_SIGNALS {
        install_unless_ignored(signal, note_signal);
    }
    install_unless_ignored(libc::SIGTSTP, note_suspend);
}

pub fn received_signal() -> i32 {
    SIGNAL.load(Ordering::SeqCst)
}

/// Total time spent suspended (Ctrl-Z until continued) across every [`supervise`] call so far.
///
/// A caller that budgets one `--timeout` over several supervised phases subtracts this from its
/// own wall-clock measurement, so a pause during an earlier phase is not charged to a later one.
pub fn suspended_time() -> Duration {
    Duration::from_nanos(SUSPENDED_NANOS.load(Ordering::SeqCst))
}

/// True once per SIGTSTP received since the last call.
fn take_suspend_request() -> bool {
    SUSPEND.swap(false, Ordering::SeqCst)
}

/// Stops this process the way the terminal's Ctrl-Z would; returns when it is continued.
fn suspend_self(_guest: libc::pid_t) {
    // SAFETY: raise takes no pointers. SIGSTOP cannot be caught, so this stops the process.
    unsafe {
        libc::raise(libc::SIGSTOP);
    }
}

#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Stop {
    TimedOut,
    Signalled(i32),
}

#[derive(Debug)]
pub enum Outcome {
    Exited(ExitStatus),
    Stopped(Stop),
}

impl Outcome {
    /// The guest's own numeric exit code (so a conformance fixture's documented exit-77 skip
    /// stays distinguishable from a failure, #565), 124 for a timeout (as `timeout(1)`),
    /// 128 + N for a signal.
    pub fn exit_code(&self) -> u8 {
        match self {
            // Unix guest codes are already 0-255; a signalled guest has no code, which is a
            // failure. `code.max(1)` at the call sites still turns a failed cleanup into 1.
            Outcome::Exited(status) => status.code().map_or(1, |code| code.clamp(0, 255) as u8),
            Outcome::Stopped(Stop::TimedOut) => 124,
            Outcome::Stopped(Stop::Signalled(signal)) => 128u8.saturating_add(*signal as u8),
        }
    }
}

fn signal_group(child: &Child, signal: libc::c_int) {
    // SAFETY: kill takes no pointers. The child leads its own group and has not been reaped,
    // so the group id cannot have been reused.
    unsafe {
        libc::kill(-(child.id() as libc::pid_t), signal);
    }
}

fn wait_until(child: &mut Child, deadline: Instant) -> std::io::Result<Option<ExitStatus>> {
    loop {
        if let Some(status) = child.try_wait()? {
            return Ok(Some(status));
        }
        if Instant::now() >= deadline {
            return Ok(None);
        }
        std::thread::sleep(POLL);
    }
}

/// Runs `command` in a new process group until it exits, `timeout` passes, or `signal`
/// returns non-zero. On a stop the group gets SIGTERM, then SIGKILL only if it is still
/// live after the grace period. The result is still [`Outcome::Stopped`]: a guest that
/// exits on SIGTERM does not become a normal exit.
///
/// The guest is not in the terminal's foreground group, so Ctrl-Z reaches only `bx-cli`. It is
/// passed on: the guest group gets SIGTSTP, `bx-cli` stops itself, and when `bx-cli` is continued
/// the guest group gets SIGCONT. Time spent suspended does not count against `timeout`.
pub fn supervise(
    command: Command,
    timeout: Option<Duration>,
    signal: impl Fn() -> i32,
) -> std::io::Result<Outcome> {
    supervise_with(command, timeout, signal, take_suspend_request, suspend_self)
}

/// [`supervise`] for a guest that was given `stop_file` as its stop-request file: a stop creates
/// that file and waits up to [`STOP_REQUEST_WAIT`] for the guest to end itself before signalling
/// it (#823). A guest that reports a GPU stall ([`stall_marker`]) in that wait gets `stall_grace`
/// from the report instead. What the stop did is passed to `note` for the run log.
pub fn supervise_requesting(
    command: Command,
    timeout: Option<Duration>,
    signal: impl Fn() -> i32,
    stop_file: &Path,
    stall_grace: Duration,
    note: Note<'_>,
) -> std::io::Result<Outcome> {
    supervise_stopping(
        command,
        timeout,
        signal,
        take_suspend_request,
        suspend_self,
        Stopping {
            request: Some((stop_file, STOP_REQUEST_WAIT)),
            stall_grace,
            grace: GRACE,
            note,
        },
        |_| {},
    )
}

/// [`supervise`] with the suspend request and the self-stop injected, so tests can exercise the
/// job-control path without stopping the test process. `suspend` is called with the guest
/// group's id after that group was sent SIGTSTP and returns when the launcher may continue.
fn supervise_with(
    command: Command,
    timeout: Option<Duration>,
    signal: impl Fn() -> i32,
    suspend_requested: impl Fn() -> bool,
    suspend: impl FnMut(libc::pid_t),
) -> std::io::Result<Outcome> {
    supervise_stopping(
        command,
        timeout,
        signal,
        suspend_requested,
        suspend,
        Stopping {
            request: None,
            stall_grace: STALL_GRACE,
            grace: GRACE,
            note: &mut |_, _| {},
        },
        |_| {},
    )
}

/// How a stop proceeds: the stop-request file and how long the guest has after it is written,
/// how long a guest that reports a GPU stall has from that report, then the grace period between
/// SIGTERM and SIGKILL, and where launcher events for the run log go.
struct Stopping<'a> {
    request: Option<(&'a Path, Duration)>,
    stall_grace: Duration,
    grace: Duration,
    note: Note<'a>,
}

/// [`supervise_with`] with the stop request, the grace period and a hook around each signal sent to the guest
/// group, so tests can tell SIGTERM from a later SIGKILL without signalling anyone else.
fn supervise_stopping(
    mut command: Command,
    timeout: Option<Duration>,
    signal: impl Fn() -> i32,
    suspend_requested: impl Fn() -> bool,
    mut suspend: impl FnMut(libc::pid_t),
    stopping: Stopping<'_>,
    mut observe: impl FnMut(libc::c_int),
) -> std::io::Result<Outcome> {
    let note = stopping.note;
    // A background process group is stopped by SIGTTIN if it reads the terminal, so a terminal
    // is replaced by end-of-file. Piped and redirected input is passed through.
    if std::io::stdin().is_terminal() {
        command.stdin(Stdio::null());
    }
    let mut child = command.process_group(0).spawn()?;
    let started = Instant::now();
    let mut suspended = Duration::ZERO;
    let stop = loop {
        if let Some(status) = child.try_wait()? {
            return Ok(Outcome::Exited(status));
        }
        let received = signal();
        if received != 0 {
            break Stop::Signalled(received);
        }
        if suspend_requested() {
            let paused = Instant::now();
            signal_group(&child, libc::SIGTSTP);
            suspend(child.id() as libc::pid_t);
            signal_group(&child, libc::SIGCONT);
            let pause = paused.elapsed();
            suspended += pause;
            SUSPENDED_NANOS.fetch_add(
                u64::try_from(pause.as_nanos()).unwrap_or(u64::MAX),
                Ordering::SeqCst,
            );
            continue;
        }
        if timeout.is_some_and(|limit| started.elapsed().saturating_sub(suspended) >= limit) {
            break Stop::TimedOut;
        }
        std::thread::sleep(POLL);
    };
    // Ask first (#823): a guest that ends itself leaves no GPU work behind, where a signal can
    // leave it stuck exiting and holding wired GPU memory until reboot.
    if let Some((stop_file, wait)) = stopping.request {
        match std::fs::write(stop_file, b"stop\n") {
            Ok(()) => {
                let marker = stall_marker(stop_file);
                let requested = Instant::now();
                let mut deadline = requested + wait;
                let mut stalled: Option<Instant> = None;
                // The marker is looked for on every poll, the last one too, so a stall reported
                // just before the wait ends still extends it.
                while group_still_live(&child) {
                    if stalled.is_none() && marker.exists() {
                        let now = Instant::now();
                        stalled = Some(now);
                        deadline =
                            deadline.max(now.checked_add(stopping.stall_grace).unwrap_or(deadline));
                        note(
                            "stop_guest_stalled",
                            &format!(
                                "the guest reported a GPU stall {:.1}s after the stop request; waiting up to {}s for it to end itself before any signal",
                                now.duration_since(requested).as_secs_f64(),
                                stopping.stall_grace.as_secs()
                            ),
                        );
                    }
                    if Instant::now() >= deadline {
                        break;
                    }
                    std::thread::sleep(POLL);
                }
                if !group_still_live(&child) {
                    if let Some(at) = stalled {
                        note(
                            "stop_stall_ended",
                            &format!(
                                "the stalled guest ended itself {:.1}s after reporting the stall; no signal sent",
                                at.elapsed().as_secs_f64()
                            ),
                        );
                    }
                    wait_until(&mut child, Instant::now() + GRACE)?;
                    return Ok(Outcome::Stopped(stop));
                }
                match stalled {
                    Some(_) => note(
                        "stop_stall_grace_expired",
                        &format!(
                            "the stalled guest did not end itself within {}s of reporting the stall; signalling it",
                            stopping.stall_grace.as_secs()
                        ),
                    ),
                    None => eprintln!(
                        "bx-cli: the guest did not end itself within {}s of the stop request; signalling it",
                        wait.as_secs()
                    ),
                }
            }
            Err(error) => eprintln!(
                "bx-cli: cannot write the stop request {}: {error}; signalling the guest",
                stop_file.display()
            ),
        }
    }
    // SIGTERM first. Reap only after the escalate-or-not decision, so a member that outlives
    // the leader is still in this process group if we have to SIGKILL it.
    observe(libc::SIGTERM);
    signal_group(&child, libc::SIGTERM);
    let deadline = Instant::now() + stopping.grace;
    while Instant::now() < deadline && group_still_live(&child) {
        let remaining = deadline.saturating_duration_since(Instant::now());
        if remaining.is_zero() {
            break;
        }
        std::thread::sleep(POLL.min(remaining));
    }
    if group_still_live(&child) {
        observe(libc::SIGKILL);
        signal_group(&child, libc::SIGKILL);
    }
    wait_until(&mut child, Instant::now() + GRACE)?;
    Ok(Outcome::Stopped(stop))
}

/// True while the leader has not exited, or another non-zombie member of its group is live.
/// Does not reap the leader, so the group id cannot be reused before a possible SIGKILL.
fn group_still_live(child: &Child) -> bool {
    if group_leader_running(child) {
        return true;
    }
    match ps_snapshot() {
        Ok(text) => other_live_group_members(&text, child.id()),
        // The leader is gone and `ps` could not be read. Assume a member may remain so the
        // group is escalated instead of leaked.
        Err(_) => true,
    }
}

/// True while the leader has not exited; does not reap it.
fn group_leader_running(child: &Child) -> bool {
    // SAFETY: `info` is a valid, writable siginfo_t and WNOWAIT leaves the child unreaped.
    unsafe {
        let mut info: libc::siginfo_t = std::mem::zeroed();
        libc::waitid(
            libc::P_PID,
            child.id() as libc::id_t,
            &mut info,
            libc::WEXITED | libc::WNOHANG | libc::WNOWAIT,
        ) == 0
            && info.si_pid() == 0
    }
}

/// `wineserver -k` then `-w` for the environment at `prefix`.
///
/// `-k` exits 1 when no server is running (observed on CrossOver 26.3), so 1 is accepted
/// there; `-w` must still succeed, which a surviving server prevents.
///
/// Each `wineserver` runs in its own process group with no terminal input, so a second Ctrl-C
/// typed while cleanup is running reaches only `bx-cli` (which records it) and cannot kill the
/// cleanup itself (#461).
pub fn stop_server(
    wineserver: &Path,
    prefix: &Path,
    environment: &[(String, String)],
) -> Result<(), String> {
    for (flag, idle_code) in [("-k", Some(1)), ("-w", None)] {
        let mut child = Command::new(wineserver)
            .arg(flag)
            .env_clear()
            .envs(environment.iter().map(|(k, v)| (k, v)))
            .env("WINEPREFIX", prefix)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .process_group(0)
            .spawn()
            .map_err(|e| format!("cannot start wineserver {flag}: {e}"))?;
        match wait_until(&mut child, Instant::now() + SERVER_WAIT) {
            Ok(Some(status)) if status.success() => {}
            Ok(Some(status)) if idle_code.is_some() && status.code() == idle_code => {}
            other => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(format!("wineserver {flag} did not succeed: {other:?}"));
            }
        }
    }
    Ok(())
}

/// One `ps -axo pid=,pgid=,state=,command=` row.
struct PsRow {
    pid: u32,
    pgid: u32,
    state: String,
    command: String,
}

/// A Wine or guest process stuck in the macOS exiting state (`E` somewhere in the state column).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct StuckWine {
    pub pid: u32,
    pub state: String,
    pub command: String,
}

/// `ps` text for the preflight and the post-escalation warning. `None` is not an error:
/// there is nothing stuck. The text is the whole table so tests never need a live process.
pub fn stuck_exiting_wine(ps_text: &str) -> Vec<StuckWine> {
    parse_ps_table(ps_text)
        .into_iter()
        .filter(|row| is_exiting_state(&row.state) && is_wine_or_guest(&row.command))
        .map(|row| StuckWine {
            pid: row.pid,
            state: row.state,
            command: row.command,
        })
        .collect()
}

/// Diagnostic for refusing `bx-cli run`, or `None` when nothing is stuck.
pub fn preflight_message(stuck: &[StuckWine]) -> Option<String> {
    if stuck.is_empty() {
        return None;
    }
    Some(format!(
        "{}: a stuck exiting Wine process holds wired GPU memory until reboot; not starting the guest",
        describe_stuck(stuck)
    ))
}

/// Warning after timeout escalation, or `None` when no target is stuck exiting.
pub fn escalation_warning(stuck: &[StuckWine]) -> Option<String> {
    if stuck.is_empty() {
        return None;
    }
    let verb = if stuck.len() == 1 { "is" } else { "are" };
    Some(format!(
        "{} {verb} in uninterruptible exiting state; a stuck exiting Wine process holds wired GPU memory until reboot",
        describe_stuck(stuck)
    ))
}

/// Live `ps` table, filtered to stuck exiting Wine and guest processes.
pub fn inspect_stuck_exiting_wine() -> Result<Vec<StuckWine>, String> {
    Ok(stuck_exiting_wine(&ps_snapshot()?))
}

/// How long a process must stay exiting to count as stuck. A process that ends normally is in
/// state `E` for a moment too, as the previous run's guest can be when the next run starts; a
/// stuck one stays there until reboot.
pub const STUCK_AFTER: Duration = Duration::from_secs(10);

/// The processes of `earlier` that are still exiting in `now`, by pid.
pub fn still_exiting(earlier: &[StuckWine], now: &[StuckWine]) -> Vec<StuckWine> {
    earlier
        .iter()
        .filter(|process| now.iter().any(|other| other.pid == process.pid))
        .cloned()
        .collect()
}

/// [`inspect_stuck_exiting_wine`], counting only processes still exiting after [`STUCK_AFTER`].
/// Returns at once when nothing is exiting, and as soon as every exiting process has ended.
pub fn inspect_lasting_stuck_exiting_wine() -> Result<Vec<StuckWine>, String> {
    let mut stuck = inspect_stuck_exiting_wine()?;
    let deadline = Instant::now() + STUCK_AFTER;
    while !stuck.is_empty() && Instant::now() < deadline {
        std::thread::sleep(Duration::from_millis(500));
        stuck = still_exiting(&stuck, &inspect_stuck_exiting_wine()?);
    }
    Ok(stuck)
}

fn describe_stuck(stuck: &[StuckWine]) -> String {
    stuck
        .iter()
        .map(|process| {
            format!(
                "pid {} state {} {}",
                process.pid, process.state, process.command
            )
        })
        .collect::<Vec<_>>()
        .join(", ")
}

/// True when `state` is a macOS `ps` state that includes `E` ("trying to exit"): `E`, `UE`,
/// `SE`, `Es`, `UE+`, and the other state letters that include `E`. A healthy `S`, `Ss`, `R+`,
/// or uninterruptible `U` does not.
fn is_exiting_state(state: &str) -> bool {
    state.chars().any(|c| c == 'E')
}

fn is_wine_or_guest(command: &str) -> bool {
    let Some(program) = command.split_whitespace().next() else {
        return false;
    };
    if wine_process_name(program) {
        return true;
    }
    // `ps` prints an image whose arguments are gone as `(wine)`, which is the whole command
    // for that process. A later token of that form is the same marker. Other later tokens
    // (such as an unrelated program's `.exe` argument) are not matched.
    command
        .split_whitespace()
        .skip(1)
        .any(|token| token.starts_with('(') && wine_process_name(token))
}

fn wine_process_name(token: &str) -> bool {
    let base = token.rsplit(['/', '\\']).next().unwrap_or(token);
    let name = base.to_ascii_lowercase();
    matches!(
        name.as_str(),
        "(wine)"
            | "(wine64)"
            | "(wineserver)"
            | "(wineloader)"
            | "wine"
            | "wineserver"
            | "wineboot"
            | "wineloader"
    ) || name.starts_with("wine64")
        || name.ends_with(".exe")
}

fn other_live_group_members(ps_text: &str, leader: u32) -> bool {
    parse_ps_table(ps_text)
        .into_iter()
        .any(|row| row.pgid == leader && row.pid != leader && !row.state.starts_with('Z'))
}

fn parse_ps_table(text: &str) -> Vec<PsRow> {
    text.lines().filter_map(parse_ps_row).collect()
}

/// `pid`, `pgid`, `state`, then the command. Header and blank lines are skipped.
fn parse_ps_row(line: &str) -> Option<PsRow> {
    let mut parts = line.split_whitespace();
    let pid = parts.next()?.parse().ok()?;
    let pgid = parts.next()?.parse().ok()?;
    let state = parts.next()?.to_owned();
    let command = parts.collect::<Vec<_>>().join(" ");
    if command.is_empty() {
        return None;
    }
    Some(PsRow {
        pid,
        pgid,
        state,
        command,
    })
}

fn ps_snapshot() -> Result<String, String> {
    let output = Command::new("/bin/ps")
        .args(["-axo", "pid=,pgid=,state=,command="])
        .stdin(Stdio::null())
        .output()
        .map_err(|error| format!("cannot run ps: {error}"))?;
    if !output.status.success() {
        let detail = String::from_utf8_lossy(&output.stderr);
        return Err(format!("ps exited with {}: {detail}", output.status));
    }
    Ok(String::from_utf8_lossy(&output.stdout).into_owned())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    fn shell(script: &str) -> Command {
        let mut command = Command::new("/bin/sh");
        command.args(["-c", script]);
        command
    }

    fn scratch(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!("bx-cli-{name}-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn classifies_exit_timeout_and_signal() {
        let ok = supervise(shell("exit 0"), None, || 0).unwrap();
        assert_eq!(ok.exit_code(), 0);
        let failed = supervise(shell("exit 7"), Some(Duration::from_secs(10)), || 0).unwrap();
        assert_eq!(failed.exit_code(), 7);
        // A conformance fixture's documented skip must stay distinguishable from a failure
        // through `bx-cli run` (#565); the old `!status.success()` collapsed it to 1.
        let skipped = supervise(shell("exit 77"), Some(Duration::from_secs(10)), || 0).unwrap();
        assert_eq!(skipped.exit_code(), 77);
        let slow = supervise(shell("sleep 30"), Some(Duration::from_millis(200)), || 0).unwrap();
        assert!(matches!(slow, Outcome::Stopped(Stop::TimedOut)));
        assert_eq!(slow.exit_code(), 124);
        let interrupted = supervise(shell("sleep 30"), None, || libc::SIGTERM).unwrap();
        assert_eq!(interrupted.exit_code(), 128 + libc::SIGTERM as u8);
    }

    #[test]
    fn a_timeout_stops_children_that_ignore_sigterm() {
        let dir = scratch("group");
        let pid_file = dir.join("child.pid");
        let script = format!(
            "(trap '' TERM; exec sleep 30) & echo $! > '{}'; wait",
            pid_file.display()
        );
        supervise(shell(&script), Some(Duration::from_millis(500)), || 0).unwrap();
        let pid: libc::pid_t = std::fs::read_to_string(&pid_file)
            .unwrap()
            .trim()
            .parse()
            .unwrap();
        let gone = (0..100).any(|_| {
            std::thread::sleep(POLL);
            // SAFETY: signal 0 only checks whether the process exists.
            unsafe { libc::kill(pid, 0) != 0 }
        });
        assert!(gone, "grandchild {pid} survived the timeout");
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// Signal dispositions and the recorded signal are process-wide: tests that touch them run
    /// one at a time and use signals no other test raises.
    static SIGNAL_TESTS: std::sync::Mutex<()> = std::sync::Mutex::new(());

    fn set_disposition(signal: libc::c_int, action: libc::sighandler_t) {
        // SAFETY: SIG_DFL and SIG_IGN are valid dispositions for these signals.
        unsafe {
            libc::signal(signal, action);
        }
    }

    fn disposition(signal: libc::c_int) -> libc::sighandler_t {
        // SAFETY: a null new action only queries; `current` is valid and writable.
        unsafe {
            let mut current: libc::sigaction = std::mem::zeroed();
            assert_eq!(libc::sigaction(signal, std::ptr::null(), &mut current), 0);
            current.sa_sigaction
        }
    }

    fn raise(signal: libc::c_int) {
        // SAFETY: raise takes no pointers.
        unsafe {
            libc::raise(signal);
        }
    }

    #[test]
    fn an_inherited_ignored_signal_stays_ignored() {
        let _guard = SIGNAL_TESTS.lock().unwrap_or_else(|e| e.into_inner());
        // As under nohup: the signal arrives already ignored.
        set_disposition(libc::SIGUSR2, libc::SIG_IGN);
        SIGNAL.store(0, Ordering::SeqCst);
        assert!(!install_unless_ignored(libc::SIGUSR2, note_signal));
        assert_eq!(disposition(libc::SIGUSR2), libc::SIG_IGN);
        raise(libc::SIGUSR2);
        assert_eq!(
            received_signal(),
            0,
            "an ignored signal must not stop the run"
        );

        // Control: the same signal with the default disposition is recorded.
        set_disposition(libc::SIGUSR2, libc::SIG_DFL);
        assert!(install_unless_ignored(libc::SIGUSR2, note_signal));
        raise(libc::SIGUSR2);
        assert_eq!(received_signal(), libc::SIGUSR2);
        set_disposition(libc::SIGUSR2, libc::SIG_DFL);
        SIGNAL.store(0, Ordering::SeqCst);
    }

    #[test]
    fn sigquit_is_recorded_and_stops_the_guest_group() {
        let _guard = SIGNAL_TESTS.lock().unwrap_or_else(|e| e.into_inner());
        assert!(STOP_SIGNALS.contains(&libc::SIGQUIT));
        let before = disposition(libc::SIGQUIT);
        set_disposition(libc::SIGQUIT, libc::SIG_DFL);
        SIGNAL.store(0, Ordering::SeqCst);
        assert!(install_unless_ignored(libc::SIGQUIT, note_signal));
        // Without the handler this would kill the test process, as it killed bx-cli.
        raise(libc::SIGQUIT);
        assert_eq!(received_signal(), libc::SIGQUIT);
        set_disposition(libc::SIGQUIT, before);
        SIGNAL.store(0, Ordering::SeqCst);

        let stopped = supervise(shell("sleep 30"), None, || libc::SIGQUIT).unwrap();
        assert!(matches!(
            stopped,
            Outcome::Stopped(Stop::Signalled(libc::SIGQUIT))
        ));
        assert_eq!(stopped.exit_code(), 128 + libc::SIGQUIT as u8);
    }

    /// True once `pid` is reported stopped; leaves the status in place.
    fn is_stopped(pid: libc::pid_t) -> bool {
        (0..100).any(|_| {
            // SAFETY: `info` is valid and writable; WNOWAIT leaves the child's state in place.
            let stopped = unsafe {
                let mut info: libc::siginfo_t = std::mem::zeroed();
                libc::waitid(
                    libc::P_PID,
                    pid as libc::id_t,
                    &mut info,
                    libc::WSTOPPED | libc::WNOHANG | libc::WNOWAIT,
                ) == 0
                    && info.si_pid() == pid
            };
            if !stopped {
                std::thread::sleep(POLL);
            }
            stopped
        })
    }

    #[test]
    fn a_suspend_request_stops_and_resumes_the_guest_without_using_up_the_timeout() {
        let requested = std::cell::Cell::new(false);
        let guest_was_stopped = std::cell::Cell::new(false);
        let suspended_before = suspended_time();
        let outcome = supervise_with(
            shell("sleep 0.4; exit 0"),
            // Shorter than the suspension below: only running time may count.
            Some(Duration::from_millis(1500)),
            || 0,
            || !requested.replace(true),
            |guest| {
                guest_was_stopped.set(is_stopped(guest));
                std::thread::sleep(Duration::from_millis(2000));
            },
        )
        .unwrap();
        assert!(guest_was_stopped.get(), "the guest group was not stopped");
        // The pause is also reported to callers that budget a timeout across several phases.
        let reported = suspended_time() - suspended_before;
        assert!(reported >= Duration::from_millis(2000), "{reported:?}");
        match outcome {
            Outcome::Exited(status) => assert!(status.success(), "{status}"),
            other => panic!("the resumed guest should have finished on its own: {other:?}"),
        }
    }

    #[test]
    fn cleanup_runs_outside_the_callers_process_group() {
        let dir = scratch("cleanup-group");
        let server = dir.join("wineserver");
        let seen = dir.join("pgid");
        std::fs::write(
            &server,
            format!(
                "#!/bin/sh\n/usr/bin/perl -MPOSIX -e 'print getpgrp(), \"\\n\"' >> '{}'\n",
                seen.display()
            ),
        )
        .unwrap();
        std::fs::set_permissions(&server, std::fs::Permissions::from_mode(0o755)).unwrap();
        stop_server(&server, &dir, &[]).unwrap();
        // SAFETY: getpgrp takes no arguments and cannot fail.
        let ours = unsafe { libc::getpgrp() };
        let groups: Vec<libc::pid_t> = std::fs::read_to_string(&seen)
            .unwrap()
            .lines()
            .map(|line| line.trim().parse().unwrap())
            .collect();
        assert_eq!(groups.len(), 2, "-k and -w should both have run");
        for group in groups {
            // A terminal signal goes to the foreground group, which these are not part of.
            assert_ne!(group, ours, "cleanup shares the caller's process group");
        }
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn an_idle_server_is_accepted_only_when_the_wait_succeeds() {
        let dir = scratch("server");
        for (name, kill, wait, ok) in [
            ("running", 0, 0, true),
            ("idle", 1, 0, true),
            ("stuck", 1, 1, false),
            ("broken", 2, 0, false),
        ] {
            let server = dir.join(name);
            std::fs::write(
                &server,
                format!("#!/bin/sh\n[ \"$1\" = -k ] && exit {kill}\nexit {wait}\n"),
            )
            .unwrap();
            std::fs::set_permissions(&server, std::fs::Permissions::from_mode(0o755)).unwrap();
            assert_eq!(stop_server(&server, &dir, &[]).is_ok(), ok, "{name}");
        }
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// `ps -axo pid=,pgid=,state=,command=` rows. No live process: the parser only sees this text.
    #[test]
    fn ps_parsing_flags_exiting_wine_states_and_not_a_healthy_running_one() {
        let text = "\
PID PGID STAT COMMAND
  101   101 E    (wine)
  102   102 UE   (wine)
  103   103 SE   (wine)
  104   104 S    (wine)
  105   105 R+   wine64
  106   106 Ss   /opt/wine/bin/wine64-preloader
  107   107 UE   wine64-preloader
  108   108 SE   game.exe
  109   109 U    (wine)
  110   110 UE+  (wine)
  111   111 Es   (wine)
  112   112 S+   (wine)
  201   201 UE   /usr/libexec/UserEventAgent (System)
  202   202 E    /bin/zsh
  203   203 E    /usr/bin/unzip installer.exe
";
        let stuck = stuck_exiting_wine(text);
        let flagged: Vec<(u32, &str)> = stuck
            .iter()
            .map(|process| (process.pid, process.state.as_str()))
            .collect();
        assert_eq!(
            flagged,
            vec![
                (101, "E"),
                (102, "UE"),
                (103, "SE"),
                (107, "UE"),
                (108, "SE"),
                (110, "UE+"),
                (111, "Es"),
            ]
        );
        let message = preflight_message(&stuck).unwrap();
        assert!(message.contains("pid 101"));
        assert!(message.contains("pid 102"));
        assert!(message.contains("pid 103"));
        assert!(message.contains("wired GPU memory until reboot"));
        assert!(message.contains("not starting the guest"));
        assert!(!message.contains("pid 104"), "{message}");
        let warning = escalation_warning(&stuck).unwrap();
        assert!(warning.contains("uninterruptible exiting state"));
        assert!(warning.contains("pid 101"));
        assert!(warning.contains("wired GPU memory until reboot"));
        assert!(stuck_exiting_wine("  9 9 S (wine)\n  8 8 R+ wine64\n").is_empty());
        assert!(preflight_message(&[]).is_none());
        assert!(escalation_warning(&[]).is_none());
        assert!(stuck_exiting_wine("PID PGID STAT COMMAND\n\n").is_empty());
    }

    #[test]
    fn a_child_that_exits_on_sigterm_is_not_followed_by_sigkill() {
        let grace = Duration::from_millis(800);
        let (outcome, signals) = noted_stop("exec sleep 60", Duration::from_millis(150), grace);
        assert!(matches!(outcome, Outcome::Stopped(Stop::TimedOut)));
        assert_eq!(outcome.exit_code(), 124);
        let sent: Vec<i32> = signals.iter().map(|(signal, _)| *signal).collect();
        assert_eq!(sent, vec![libc::SIGTERM]);
    }

    #[test]
    fn a_child_that_ignores_sigterm_is_escalated_after_the_grace_window() {
        let grace = Duration::from_millis(300);
        let (outcome, signals) = noted_stop(
            "trap '' TERM; exec sleep 60",
            Duration::from_millis(150),
            grace,
        );
        assert!(matches!(outcome, Outcome::Stopped(Stop::TimedOut)));
        assert_eq!(outcome.exit_code(), 124);
        assert_eq!(signals.len(), 2, "{signals:?}");
        assert_eq!(signals[0].0, libc::SIGTERM);
        assert_eq!(signals[1].0, libc::SIGKILL);
        let elapsed = signals[1].1.saturating_duration_since(signals[0].1);
        assert!(
            elapsed >= grace,
            "SIGKILL followed SIGTERM after {elapsed:?}, grace is {grace:?}"
        );
    }

    /// Signals recorded from a timeout stop of `script`. The child is this test's own process;
    /// nothing else is signalled.
    fn noted_stop(
        script: &str,
        timeout: Duration,
        grace: Duration,
    ) -> (Outcome, Vec<(i32, Instant)>) {
        noted_requested_stop(script, timeout, None, grace).0
    }

    /// A stop's outcome, the signals sent with when, and the run-log notes.
    type Noted = ((Outcome, Vec<(i32, Instant)>), Vec<String>);

    /// [`noted_stop`] with a stop-request file and how long the guest has after it is written.
    fn noted_requested_stop(
        script: &str,
        timeout: Duration,
        request: Option<(&Path, Duration)>,
        grace: Duration,
    ) -> Noted {
        noted_stalled_stop(script, timeout, request, STALL_GRACE, grace)
    }

    /// [`noted_requested_stop`] with the stall grace, also returning the run-log notes.
    fn noted_stalled_stop(
        script: &str,
        timeout: Duration,
        request: Option<(&Path, Duration)>,
        stall_grace: Duration,
        grace: Duration,
    ) -> Noted {
        let mut signals = Vec::new();
        let mut notes = Vec::new();
        let outcome = supervise_stopping(
            shell(script),
            Some(timeout),
            || 0,
            || false,
            |_| {},
            Stopping {
                request,
                stall_grace,
                grace,
                note: &mut |event, detail| notes.push(format!("{event}: {detail}")),
            },
            |signal| signals.push((signal, Instant::now())),
        )
        .unwrap();
        ((outcome, signals), notes)
    }

    // #823 follow-up: a process that leaves state E is not stuck; one that stays is.
    #[test]
    fn only_processes_still_exiting_count_as_stuck() {
        let process = |pid| StuckWine {
            pid,
            state: "?Es".to_owned(),
            command: "(wine)".to_owned(),
        };
        let earlier = vec![process(10), process(20)];
        assert_eq!(still_exiting(&earlier, &[process(20)]), vec![process(20)]);
        assert!(still_exiting(&earlier, &[]).is_empty());
        assert!(still_exiting(&earlier, &[process(30)]).is_empty());
    }

    // #823: a guest that ends itself when the stop request appears gets no signal at all.
    #[test]
    fn a_guest_that_honours_the_stop_request_is_not_signalled() {
        let dir = std::env::temp_dir().join(format!("bx-stop-honoured-{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let file = dir.join("stop");
        let _ = std::fs::remove_file(&file);
        let script = format!(
            "while [ ! -e '{}' ]; do sleep 0.05; done; exit 0",
            file.display()
        );
        let ((outcome, signals), _) = noted_requested_stop(
            &script,
            Duration::from_millis(150),
            Some((&file, Duration::from_secs(10))),
            Duration::from_millis(300),
        );
        assert!(matches!(outcome, Outcome::Stopped(Stop::TimedOut)));
        assert!(signals.is_empty(), "{signals:?}");
        assert!(file.exists(), "the stop request was written");
        let _ = std::fs::remove_dir_all(&dir);
    }

    // #823: a guest that does not end itself after the stop request is signalled, but only once
    // the wait for it has passed.
    #[test]
    fn a_guest_that_ignores_the_stop_request_is_signalled_after_the_wait() {
        let dir = std::env::temp_dir().join(format!("bx-stop-ignored-{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let file = dir.join("stop");
        let _ = std::fs::remove_file(&file);
        let wait = Duration::from_millis(400);
        let started = Instant::now();
        let ((outcome, signals), _) = noted_requested_stop(
            "exec sleep 30",
            Duration::from_millis(150),
            Some((&file, wait)),
            Duration::from_millis(300),
        );
        assert!(matches!(outcome, Outcome::Stopped(Stop::TimedOut)));
        assert!(
            !signals.is_empty() && signals[0].0 == libc::SIGTERM,
            "{signals:?}"
        );
        let first = signals[0].1.saturating_duration_since(started);
        assert!(
            first >= Duration::from_millis(150) + wait,
            "SIGTERM came {first:?} after the start"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    /// A guest that waits for the stop file, reports a stall through the marker after
    /// `report_after` seconds, then runs `then`.
    fn stalling_guest(file: &Path, report_after: &str, then: &str) -> String {
        format!(
            "while [ ! -e '{stop}' ]; do sleep 0.05; done; sleep {report_after}; echo stalled > '{marker}'; {then}",
            stop = file.display(),
            marker = stall_marker(file).display(),
        )
    }

    fn stop_dir(name: &str) -> (std::path::PathBuf, std::path::PathBuf) {
        let dir = std::env::temp_dir().join(format!("bx-stop-{name}-{}", std::process::id()));
        let _ = std::fs::create_dir_all(&dir);
        let file = dir.join("stop");
        let _ = std::fs::remove_file(&file);
        let _ = std::fs::remove_file(stall_marker(&file));
        (dir, file)
    }

    #[test]
    fn the_stall_marker_is_the_stop_file_with_stalled_appended() {
        assert_eq!(
            stall_marker(Path::new("/tmp/p/.bx-stop-request-42")),
            Path::new("/tmp/p/.bx-stop-request-42.stalled")
        );
    }

    // #823: a guest that reports a GPU stall and then ends itself (as a title's hang watchdog
    // does) inside the stall grace gets no signal, though it outlives the stop-request wait.
    #[test]
    fn a_stalled_guest_that_ends_itself_inside_the_stall_grace_is_not_signalled() {
        let (dir, file) = stop_dir("stall-ends");
        let wait = Duration::from_millis(400);
        let timeout = Duration::from_millis(150);
        let started = Instant::now();
        let ((outcome, signals), notes) = noted_stalled_stop(
            &stalling_guest(&file, "0.1", "sleep 1.5; exit 5"),
            timeout,
            Some((&file, wait)),
            Duration::from_secs(5),
            Duration::from_millis(300),
        );
        let took = started.elapsed();
        assert!(matches!(outcome, Outcome::Stopped(Stop::TimedOut)));
        assert!(signals.is_empty(), "{signals:?}");
        assert!(
            took >= timeout + Duration::from_millis(1500),
            "the guest outlived the stop-request wait: the run ended after {took:?}"
        );
        assert_eq!(notes.len(), 2, "{notes:?}");
        assert!(notes[0].starts_with("stop_guest_stalled: "), "{notes:?}");
        assert!(notes[1].starts_with("stop_stall_ended: "), "{notes:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }

    // #823: a stalled guest that never ends itself is signalled only after the stall grace, and
    // SIGKILL comes only after SIGTERM's own grace.
    #[test]
    fn a_stalled_guest_gets_no_signal_before_the_stall_grace_ends() {
        let (dir, file) = stop_dir("stall-stuck");
        let wait = Duration::from_millis(300);
        let timeout = Duration::from_millis(150);
        let stall_grace = Duration::from_millis(1500);
        let grace = Duration::from_millis(300);
        let started = Instant::now();
        let ((outcome, signals), notes) = noted_stalled_stop(
            &stalling_guest(&file, "0.1", "trap '' TERM; sleep 30"),
            timeout,
            Some((&file, wait)),
            stall_grace,
            grace,
        );
        assert!(matches!(outcome, Outcome::Stopped(Stop::TimedOut)));
        assert_eq!(signals.len(), 2, "{signals:?}");
        assert_eq!(signals[0].0, libc::SIGTERM);
        assert_eq!(signals[1].0, libc::SIGKILL);
        // The marker cannot appear before the stop file, so the stall grace runs at least
        // until timeout + stall_grace.
        let first = signals[0].1.saturating_duration_since(started);
        assert!(
            first >= timeout + stall_grace,
            "SIGTERM came {first:?} after the start, inside the stall grace"
        );
        let kill = signals[1].1.saturating_duration_since(signals[0].1);
        assert!(kill >= grace, "SIGKILL followed SIGTERM after {kill:?}");
        assert_eq!(notes.len(), 2, "{notes:?}");
        assert!(notes[0].starts_with("stop_guest_stalled: "), "{notes:?}");
        assert!(
            notes[1].starts_with("stop_stall_grace_expired: "),
            "{notes:?}"
        );
        let _ = std::fs::remove_dir_all(&dir);
    }

    // #823: a guest that reports no stall within the stop-request wait is signalled after that
    // wait, not after the stall grace.
    #[test]
    fn a_guest_that_reports_no_stall_keeps_the_usual_wait() {
        let (dir, file) = stop_dir("no-stall");
        let wait = Duration::from_millis(400);
        let timeout = Duration::from_millis(150);
        let started = Instant::now();
        let ((_, signals), notes) = noted_stalled_stop(
            &stalling_guest(&file, "5", "sleep 30"),
            timeout,
            Some((&file, wait)),
            Duration::from_secs(30),
            Duration::from_millis(300),
        );
        assert!(
            !signals.is_empty() && signals[0].0 == libc::SIGTERM,
            "{signals:?}"
        );
        let first = signals[0].1.saturating_duration_since(started);
        assert!(
            first < Duration::from_secs(4),
            "SIGTERM came {first:?} after the start"
        );
        assert!(notes.is_empty(), "{notes:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
