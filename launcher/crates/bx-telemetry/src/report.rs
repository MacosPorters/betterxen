//! Run reports for the blocker queue (docs/process/working-method.md, "Run protocol").
//!
//! One JSONL log is one run. [`report_run`] reduces it to what decides the next task: how the
//! run ended, how far it got, and everything it stopped on. [`RunReport::signatures`] turns
//! those into the fixed strings blocker issues are titled with, so two people who hit the
//! same thing file the same issue. [`render_summary`] puts several runs side by side.
//!
//! What a log cannot show is said, not guessed: a run with no `run_end` record has an unknown
//! outcome, and a stall cannot be told from slow presentation because frames are logged at
//! powers of two.

use std::collections::BTreeMap;
use std::fmt::Write as _;

/// BetterXen's own guest modules. A fault whose innermost frame is in one of them is ours.
const BETTERXEN_MODULES: &[&str] = &[
    "d3d12_xs.dll",
    "xmem.dll",
    "xcrdapi.dll",
    "xgameruntime.dll",
    "xg_xs.dll",
    "acphal.dll",
    "xapu.dll",
    "chad.dll",
    "gameinput.dll",
    "bx_runtime_veh.dll",
    "bx_shader_bridge.dll",
    "ffx_bvh_hooks.dll",
];

/// How a run ended, from the launcher's `run_end` record.
#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub enum RunEnd {
    /// No `run_end` record: the launcher was killed, or the log predates the record.
    #[default]
    Unknown,
    /// The guest exited by itself with this status.
    Exited(i32),
    /// The launcher's `--timeout` stopped it: the run lasted as long as it was allowed to.
    TimedOut,
    /// A signal stopped the launcher.
    Signalled(i32),
    /// CrossOver could not be started.
    LaunchFailed,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct RunReport {
    pub events: u64,
    /// Guest clock span of the log, in milliseconds.
    pub span_ms: u64,
    pub end: RunEnd,
    /// The last power-of-two frame count logged: at least this many frames were presented.
    pub frames_at_least: Option<u64>,
    /// Unimplemented calls reached, by signature, with how often.
    pub unimplemented: BTreeMap<String, u64>,
    /// For each unimplemented signature, the distinct caller chains runtime_veh logged for it
    /// (`stub_caller`: `module+offset < module+offset < module+offset`, the stub first), at most
    /// [`MAX_CALLERS_SHOWN`] each, in the order first seen.
    pub callers: BTreeMap<String, Vec<String>>,
    /// Faults whose innermost frame is in a BetterXen module, by module.
    pub faults: BTreeMap<String, u64>,
    /// Exceptions nothing handled.
    pub unhandled_exceptions: u64,
    /// The first call that ended the run's process (the last process in the log to log one), from
    /// runtime_veh's `process_exit` record:
    /// `<API>(<code> = 0x<hex>) from module+offset < module+offset < module+offset`.
    pub ended_by: Option<String>,
    /// Pipeline stages that reached the shader gate, by "kind decision" (for example
    /// "stream reject_unclassified_dxil").
    pub shader_gate: BTreeMap<String, u64>,
    /// Refused pipeline creations by kind.
    pub pipelines_refused: BTreeMap<String, u64>,
    /// Draws and dispatches skipped with a null pipeline bound (a lower bound).
    pub skipped_work_at_least: Option<u64>,
}

fn json_str<'a>(line: &'a str, key: &str) -> Option<&'a str> {
    let needle = format!("\"{key}\":\"");
    let start = line.find(&needle)? + needle.len();
    let rest = &line[start..];
    // Details do not contain escaped quotes in practice; stop at the first unescaped one.
    let mut end = 0;
    let bytes = rest.as_bytes();
    while end < bytes.len() {
        if bytes[end] == b'"' && (end == 0 || bytes[end - 1] != b'\\') {
            return Some(&rest[..end]);
        }
        end += 1;
    }
    None
}

fn json_u64(line: &str, key: &str) -> Option<u64> {
    let needle = format!("\"{key}\":");
    let start = line.find(&needle)? + needle.len();
    let digits = &line[start..];
    let end = digits
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(digits.len());
    digits[..end].parse().ok()
}

fn number_after(detail: &str, key: &str) -> Option<u64> {
    let start = detail.find(key)? + key.len();
    let digits = &detail[start..];
    let end = digits
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(digits.len());
    digits[..end].parse().ok()
}

/// `IXUser[3]::slot_3` -> `unimplemented IXUser slot 3`;
/// `XboxDevice[81]::GetFrameStatisticsX` -> `unimplemented XboxDevice slot 81 (GetFrameStatisticsX)`.
fn vtable_signature(detail: &str) -> String {
    let parsed = (|| {
        let open = detail.find('[')?;
        let close = detail[open..].find(']')? + open;
        let slot: u32 = detail[open + 1..close].parse().ok()?;
        let method = detail[close + 1..].strip_prefix("::")?;
        Some((&detail[..open], slot, method))
    })();
    match parsed {
        Some((interface, slot, method)) if method.starts_with("slot_") || method.is_empty() => {
            format!("unimplemented {interface} slot {slot}")
        }
        Some((interface, slot, method)) => {
            format!("unimplemented {interface} slot {slot} ({method})")
        }
        None => format!("unimplemented {detail}"),
    }
}

/// Caller chains kept per unimplemented signature.
pub const MAX_CALLERS_SHOWN: usize = 4;

/// The report signature of a stub detail: `Iface[n]::Method` (a vtable slot) or `dll!Symbol`.
fn stub_signature(detail: &str) -> String {
    if detail.contains("]::") {
        vtable_signature(detail)
    } else {
        format!("unimplemented {detail}")
    }
}

/// The module of the innermost stack frame in an `av_context` detail (`... | stack: A.dll+12 B.dll+34`).
fn fault_module(detail: &str) -> Option<&str> {
    let stack = detail.split("stack: ").nth(1)?;
    let frame = stack.split_whitespace().next()?;
    Some(frame.split('+').next().unwrap_or(frame))
}

fn is_betterxen_module(module: &str) -> bool {
    BETTERXEN_MODULES
        .iter()
        .any(|m| m.eq_ignore_ascii_case(module))
}

/// Caller frames of a `process_exit` record shown in a report.
const EXIT_CALLERS_SHOWN: usize = 3;

/// `ExitProcess(148 = 0x94) tid=7 target=self <- a.exe+10 < b.dll+20 < ...` ->
/// `ExitProcess(148 = 0x94) from a.exe+10 < b.dll+20 < ...` (at most [`EXIT_CALLERS_SHOWN`] callers).
fn ended_by_text(detail: &str) -> String {
    let (head, chain) = detail.split_once(" <- ").unwrap_or((detail, ""));
    let call = head.split(" tid=").next().unwrap_or(head);
    let callers: Vec<&str> = chain
        .split(" < ")
        .filter(|frame| !frame.is_empty())
        .take(EXIT_CALLERS_SHOWN)
        .collect();
    if callers.is_empty() {
        call.to_owned()
    } else {
        format!("{call} from {}", callers.join(" < "))
    }
}

/// Reduces one run's JSONL log to its report.
pub fn report_run(input: &str) -> RunReport {
    let mut report = RunReport::default();
    let mut first_ts = None;
    let mut last_ts = 0;
    let mut last_exit_pid: Option<Option<u64>> = None;
    for line in input.lines() {
        let line = line.trim();
        if !line.starts_with('{') {
            continue;
        }
        report.events += 1;
        let event = json_str(line, "event").unwrap_or("");
        let detail = json_str(line, "detail").unwrap_or("");
        if event == "run_end" {
            report.end = match detail {
                d if d.starts_with("outcome=exited") => {
                    let status = d
                        .split("status=")
                        .nth(1)
                        .and_then(|s| s.trim().parse().ok());
                    status.map_or(RunEnd::Unknown, RunEnd::Exited)
                }
                "outcome=timeout" => RunEnd::TimedOut,
                d if d.starts_with("outcome=signal") => {
                    RunEnd::Signalled(number_after(d, "signal=").unwrap_or(0) as i32)
                }
                "outcome=launch_failed" => RunEnd::LaunchFailed,
                _ => RunEnd::Unknown,
            };
            continue; // the launcher's record carries no guest timestamp
        }
        if let Some(ts) = json_u64(line, "ts_ms") {
            first_ts.get_or_insert(ts);
            last_ts = last_ts.max(ts);
        }
        match event {
            "presentx_frames" => {
                if let Some(n) = number_after(detail, "presented=") {
                    report.frames_at_least = Some(report.frames_at_least.unwrap_or(0).max(n));
                }
            }
            "unimpl_vtable" => {
                *report
                    .unimplemented
                    .entry(vtable_signature(detail))
                    .or_default() += 1
            }
            "unimpl_api" => {
                *report
                    .unimplemented
                    .entry(format!("unimplemented {detail}"))
                    .or_default() += 1
            }
            "stub_caller" => {
                if let Some((stub, chain)) = detail.split_once(" <- ") {
                    let chains = report.callers.entry(stub_signature(stub)).or_default();
                    if chains.len() < MAX_CALLERS_SHOWN && !chains.iter().any(|c| c == chain) {
                        chains.push(chain.to_owned());
                    }
                }
            }
            "av_context" => {
                if let Some(module) = fault_module(detail).filter(|m| is_betterxen_module(m)) {
                    *report.faults.entry(module.to_owned()).or_default() += 1;
                }
            }
            "unhandled_exception" => report.unhandled_exceptions += 1,
            "process_exit" => {
                // Child processes can share the log. The run's own process is taken to be the
                // one that exits last; its first exit call is the one that ended it.
                let pid = number_after(detail, " pid=");
                if last_exit_pid.is_none() || last_exit_pid != Some(pid) {
                    last_exit_pid = Some(pid);
                    report.ended_by = Some(ended_by_text(detail));
                }
            }
            "shader_gate" => {
                let kind = detail
                    .split("pso=")
                    .nth(1)
                    .and_then(|s| s.split_whitespace().next());
                let decision = detail
                    .split("decision=")
                    .nth(1)
                    .and_then(|s| s.split_whitespace().next());
                if let (Some(kind), Some(decision)) = (kind, decision) {
                    *report
                        .shader_gate
                        .entry(format!("{kind} {decision}"))
                        .or_default() += 1;
                }
            }
            "pipeline_refused" => {
                let kind = detail.split(" pipeline refused").next().unwrap_or(detail);
                *report.pipelines_refused.entry(kind.to_owned()).or_default() += 1;
            }
            "null_render_skip" => {
                if let Some(n) = number_after(detail, "total skipped=") {
                    report.skipped_work_at_least =
                        Some(report.skipped_work_at_least.unwrap_or(0).max(n));
                }
            }
            _ => {}
        }
    }
    report.span_ms = first_ts.map_or(0, |first| last_ts.saturating_sub(first));
    report
}

impl RunReport {
    /// The strings blocker issues are titled with (`[blocker] <signature>`), most severe first.
    pub fn signatures(&self) -> Vec<String> {
        let mut out = Vec::new();
        match self.end {
            RunEnd::Exited(status) if status != 0 => out.push(format!("exit status {status}")),
            RunEnd::LaunchFailed => out.push("launch failed".to_owned()),
            _ => {}
        }
        if self.unhandled_exceptions > 0 {
            out.push("unhandled exception".to_owned());
        }
        out.extend(
            self.faults
                .keys()
                .map(|module| format!("fault in {module}")),
        );
        out.extend(self.unimplemented.keys().cloned());
        if self.skipped_work_at_least.is_some() {
            out.push("draws or dispatches skipped with a null pipeline".to_owned());
        }
        out
    }

    /// True when the run reached the frame loop and stopped on nothing: the Boot gate's
    /// per-run condition, except for its length, which the caller sets with `--timeout`.
    pub fn clean_boot(&self) -> bool {
        self.end == RunEnd::TimedOut
            && self.frames_at_least.is_some()
            && self.unimplemented.is_empty()
            && self.faults.is_empty()
            && self.unhandled_exceptions == 0
    }
}

/// What an exit status of the `wine` launcher most likely means. Wine ends a process an unhandled
/// exception ended with the exception code, and the launcher's status is that code's low byte; a
/// signal is 128 plus its number. Measured on CrossOver 26.3: an unhandled integer division by zero
/// is 148, a SIGKILL 137, a SIGTERM 143. A guest's own exit code can collide with these, so this is a
/// reading to check against the log (`fatal_exception`, `process_exit`), not a fact.
pub fn decode_status(status: i32) -> Option<&'static str> {
    Some(match status {
        3 => {
            "0x80000003, a breakpoint (a crash handler or an assert), or exit(3) from an msvcrt abort()"
        }
        5 => "0xC0000005, an access violation (a title hang watchdog writes to address 0 so)",
        9 => "0xC0000409, a fast fail (__fastfail or a stack buffer overrun)",
        29 => "0xC000001D, an illegal instruction",
        148 => "0xC0000094, an integer division by zero",
        149 => "0xC0000095, an integer overflow",
        253 => "0xC00000FD, a stack overflow",
        137 => "SIGKILL",
        143 => "SIGTERM (a stop request ends a drained run with 143 too)",
        _ => return None,
    })
}

fn end_text(end: &RunEnd) -> String {
    match end {
        RunEnd::Unknown => "unknown (no run_end record)".to_owned(),
        RunEnd::Exited(status) => match decode_status(*status) {
            Some(meaning) => format!("exited by itself, status {status} (likely {meaning})"),
            None => format!("exited by itself, status {status}"),
        },
        RunEnd::TimedOut => "ran until the timeout".to_owned(),
        RunEnd::Signalled(signal) => format!("stopped by signal {signal}"),
        RunEnd::LaunchFailed => "launch failed".to_owned(),
    }
}

/// The report of one run, as text.
pub fn render_run(name: &str, report: &RunReport) -> String {
    let mut out = String::new();
    let _ = writeln!(out, "Run {name}");
    let _ = writeln!(out, "  outcome            : {}", end_text(&report.end));
    if let Some(ended_by) = &report.ended_by {
        let _ = writeln!(out, "  ended by           : {ended_by}");
    }
    let _ = writeln!(
        out,
        "  frames presented   : {}",
        report
            .frames_at_least
            .map_or("none".to_owned(), |n| format!("at least {n}"))
    );
    let _ = writeln!(
        out,
        "  log span           : {:.1} s, {} events",
        report.span_ms as f64 / 1000.0,
        report.events
    );
    if !report.unimplemented.is_empty() {
        let _ = writeln!(out, "  unimplemented calls:");
        for (signature, count) in &report.unimplemented {
            let _ = writeln!(out, "    {count:>7}x  {signature}");
            for chain in report.callers.get(signature).into_iter().flatten() {
                let _ = writeln!(out, "              from {chain}");
            }
        }
        if !report.callers.is_empty() {
            let _ = writeln!(
                out,
                "    (look a caller up with `bx-cli ghidra <module> <offset>` before running again)"
            );
        }
    }
    if !report.faults.is_empty() || report.unhandled_exceptions > 0 {
        let _ = writeln!(out, "  faults:");
        for (module, count) in &report.faults {
            let _ = writeln!(out, "    {count:>7}x  fault in {module}");
        }
        if report.unhandled_exceptions > 0 {
            let _ = writeln!(
                out,
                "    {:>7}x  unhandled exception",
                report.unhandled_exceptions
            );
        }
    }
    if !report.shader_gate.is_empty() || !report.pipelines_refused.is_empty() {
        let _ = writeln!(out, "  pipelines:");
        for (kind, count) in &report.shader_gate {
            let _ = writeln!(out, "    {count:>7}x  shader stage: {kind}");
        }
        for (kind, count) in &report.pipelines_refused {
            let _ = writeln!(out, "    {count:>7}x  refused: {kind}");
        }
        if let Some(skipped) = report.skipped_work_at_least {
            let _ = writeln!(
                out,
                "    at least {skipped} draws or dispatches skipped (null pipeline)"
            );
        }
    }
    out
}

/// Several runs side by side, then every signature with the number of runs that hit it.
pub fn render_summary(runs: &[(String, RunReport)]) -> String {
    let mut out = String::new();
    let total = runs.len();
    let _ = writeln!(out, "Summary of {total} run(s)");
    for (name, report) in runs {
        let ended_by = report
            .ended_by
            .as_ref()
            .map_or(String::new(), |e| format!(", ended by {e}"));
        let _ = writeln!(
            out,
            "  {name}: {}{ended_by}; frames {}; {}",
            end_text(&report.end),
            report
                .frames_at_least
                .map_or("none".to_owned(), |n| format!(">= {n}")),
            if report.clean_boot() {
                "clean"
            } else {
                "not clean"
            }
        );
    }
    let clean = runs.iter().filter(|(_, r)| r.clean_boot()).count();
    let _ = writeln!(
        out,
        "Clean runs (frame loop reached, nothing stopped on, ran to the timeout): {clean} of {total}"
    );
    let mut hits: BTreeMap<String, usize> = BTreeMap::new();
    for (_, report) in runs {
        for signature in report.signatures() {
            *hits.entry(signature).or_default() += 1;
        }
    }
    if hits.is_empty() {
        let _ = writeln!(out, "Signatures: none");
    } else {
        let _ = writeln!(out, "Signatures (runs that hit each):");
        let mut ordered: Vec<_> = hits.into_iter().collect();
        ordered.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
        for (signature, count) in ordered {
            let _ = writeln!(out, "  {count} of {total}  {signature}");
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn line(ts: u64, sub: &str, event: &str, detail: &str) -> String {
        format!(
            "{{\"ts_ms\":{ts},\"tid\":1,\"level\":\"INFO\",\"sub\":\"{sub}\",\"event\":\"{event}\",\"detail\":\"{detail}\"}}\n"
        )
    }

    #[test]
    fn a_clean_run_reports_frames_span_and_no_signatures() {
        let log = line(
            1000,
            "d3d12_xs",
            "presentx_frames",
            "frames presented=1 last hr=0x00000000",
        ) + &line(
            4000,
            "d3d12_xs",
            "presentx_frames",
            "frames presented=64 last hr=0x00000000",
        ) + &line(0, "bx_cli", "run_end", "outcome=timeout");
        let report = report_run(&log);
        assert_eq!(report.frames_at_least, Some(64));
        assert_eq!(
            report.span_ms, 3000,
            "the launcher's record must not stretch the guest span"
        );
        assert_eq!(report.end, RunEnd::TimedOut);
        assert!(report.clean_boot());
        assert!(report.signatures().is_empty());
    }

    #[test]
    fn the_call_that_ended_the_process_is_reported_with_its_callers() {
        let log = line(
            1,
            "runtime_veh",
            "process_exit",
            "TerminateProcess(3 = 0x3) tid=9 pid=12 target=self <- helper.exe+10",
        ) + &line(
            2,
            "runtime_veh",
            "process_exit",
            "ExitProcess(148 = 0x94) tid=7 pid=4 target=self <- game.exe+10 < game.exe+20 < ucrtbase.dll+30 < kernel32.dll+40",
        ) + &line(
            3,
            "runtime_veh",
            "process_exit",
            "RtlExitUserProcess(148 = 0x94) tid=8 pid=4 target=self <- kernel32.dll+50",
        ) + &line(0, "bx_cli", "run_end", "outcome=exited status=148");
        let report = report_run(&log);
        let expected = "ExitProcess(148 = 0x94) from game.exe+10 < game.exe+20 < ucrtbase.dll+30";
        assert_eq!(report.ended_by.as_deref(), Some(expected));
        assert!(render_run("r", &report).contains(&format!("ended by           : {expected}")));
        assert!(
            render_summary(&[("r".to_owned(), report)])
                .contains(&format!(", ended by {expected};"))
        );
        let other = line(
            1,
            "runtime_veh",
            "process_terminate_other",
            "TerminateProcess(1 = 0x1) tid=7 pid=4 target=pid=99 <- game.exe+10",
        );
        assert_eq!(report_run(&other).ended_by, None);
    }

    #[test]
    fn stub_callers_are_listed_under_their_signature() {
        let log = line(
            1,
            "com_vtable",
            "unimpl_vtable",
            "XboxPipelineState[11]::GetInformationX",
        ) + &line(
            2,
            "stub",
            "stub_caller",
            "XboxPipelineState[11]::GetInformationX <- d3d12_xs.dll+1f00 < upscaler.dll+5c10 < upscaler.dll+e93e",
        ) + &line(3, "stub", "unimpl_api", "chad.dll!XDspActivate")
            + &line(
                4,
                "stub",
                "stub_caller",
                "chad.dll!XDspActivate <- chad.dll+10 < game.exe+20 < game.exe+30",
            )
            + &line(
                5,
                "stub",
                "stub_caller",
                "chad.dll!XDspActivate <- chad.dll+10 < game.exe+20 < game.exe+30",
            );
        let report = report_run(&log);
        assert_eq!(
            report
                .callers
                .get("unimplemented XboxPipelineState slot 11 (GetInformationX)"),
            Some(&vec![
                "d3d12_xs.dll+1f00 < upscaler.dll+5c10 < upscaler.dll+e93e".to_owned()
            ])
        );
        assert_eq!(
            report
                .callers
                .get("unimplemented chad.dll!XDspActivate")
                .map(Vec::len),
            Some(1),
            "a repeated chain is kept once"
        );
        let text = render_run("run", &report);
        assert!(text.contains("              from chad.dll+10 < game.exe+20 < game.exe+30"));
        assert!(text.contains("bx-cli ghidra <module> <offset>"));
        assert_eq!(
            report.signatures().len(),
            2,
            "callers add no signatures of their own"
        );
    }

    #[test]
    fn unimplemented_calls_become_stable_signatures() {
        let log = line(1, "com_vtable", "unimpl_vtable", "IXUser[3]::slot_3")
            + &line(
                2,
                "com_vtable",
                "unimpl_vtable",
                "XboxDevice[81]::GetFrameStatisticsX",
            )
            + &line(
                3,
                "com_vtable",
                "unimpl_vtable",
                "XboxDevice[81]::GetFrameStatisticsX",
            )
            + &line(
                4,
                "stub",
                "unimpl_api",
                "d3d12_xs.dll!CreatePlacedResourceX(texture contents)",
            );
        let report = report_run(&log);
        assert_eq!(
            report.unimplemented.get("unimplemented IXUser slot 3"),
            Some(&1)
        );
        assert_eq!(
            report
                .unimplemented
                .get("unimplemented XboxDevice slot 81 (GetFrameStatisticsX)"),
            Some(&2)
        );
        assert!(report.signatures().contains(
            &"unimplemented d3d12_xs.dll!CreatePlacedResourceX(texture contents)".to_owned()
        ));
        assert!(
            !report.clean_boot(),
            "an unimplemented call is not a clean run"
        );
    }

    #[test]
    fn a_fault_counts_only_when_its_innermost_frame_is_a_betterxen_module() {
        let ours = line(
            1,
            "runtime_veh",
            "av_context",
            "rip=1 fault=2 | stack: XCRDAPI.dll+9a51 ntdll.dll+10",
        );
        let theirs = line(
            2,
            "runtime_veh",
            "av_context",
            "rip=1 fault=2 | stack: title.exe+10 XCRDAPI.dll+9a51",
        );
        let report = report_run(&(ours + &theirs));
        assert_eq!(report.faults.get("XCRDAPI.dll"), Some(&1));
        assert_eq!(report.faults.len(), 1);
        assert_eq!(report.signatures(), vec!["fault in XCRDAPI.dll".to_owned()]);
    }

    #[test]
    fn the_end_of_a_run_is_read_from_the_launcher_record() {
        let exited = report_run(&line(0, "bx_cli", "run_end", "outcome=exited status=5"));
        assert_eq!(exited.end, RunEnd::Exited(5));
        assert_eq!(exited.signatures(), vec!["exit status 5".to_owned()]);
        assert_eq!(
            report_run(&line(0, "bx_cli", "run_end", "outcome=exited status=0")).signatures(),
            Vec::<String>::new()
        );
        assert_eq!(
            report_run(&line(0, "bx_cli", "run_end", "outcome=signal signal=15")).end,
            RunEnd::Signalled(15)
        );
        assert_eq!(
            report_run(&line(0, "bx_cli", "run_end", "outcome=launch_failed")).end,
            RunEnd::LaunchFailed
        );
        // No record: unknown, and never "clean".
        let unknown = report_run(&line(
            1,
            "d3d12_xs",
            "presentx_frames",
            "frames presented=8 last hr=0x0",
        ));
        assert_eq!(unknown.end, RunEnd::Unknown);
        assert!(!unknown.clean_boot());
    }

    #[test]
    fn pipelines_are_counted_by_kind() {
        let log = line(
            1,
            "d3d12_xs",
            "shader_gate",
            "pso=stream stage=VS decision=reject_unclassified_dxil hr=0x80004001",
        ) + &line(
            2,
            "d3d12_xs",
            "shader_gate",
            "pso=compute stage=CS decision=pass_dxil hr=0x00000000",
        ) + &line(
            3,
            "d3d12_xs",
            "pipeline_refused",
            "deserialized graphics (console code) pipeline refused hr=0x80004001",
        ) + &line(
            4,
            "d3d12_xs",
            "null_render_skip",
            "DrawInstanced with a null pipeline bound; total skipped=4",
        ) + &line(
            5,
            "d3d12_xs",
            "null_render_skip",
            "DrawInstanced with a null pipeline bound; total skipped=8",
        );
        let report = report_run(&log);
        assert_eq!(
            report.shader_gate.get("stream reject_unclassified_dxil"),
            Some(&1)
        );
        assert_eq!(report.shader_gate.get("compute pass_dxil"), Some(&1));
        assert_eq!(
            report
                .pipelines_refused
                .get("deserialized graphics (console code)"),
            Some(&1)
        );
        assert_eq!(report.skipped_work_at_least, Some(8));
    }

    #[test]
    fn the_summary_counts_runs_per_signature_and_clean_runs() {
        let clean = report_run(
            &(line(
                1,
                "d3d12_xs",
                "presentx_frames",
                "frames presented=16 last hr=0x0",
            ) + &line(0, "bx_cli", "run_end", "outcome=timeout")),
        );
        let stopped = report_run(
            &(line(1, "com_vtable", "unimpl_vtable", "IXUser[3]::slot_3")
                + &line(0, "bx_cli", "run_end", "outcome=exited status=1")),
        );
        let text = render_summary(&[
            ("a".to_owned(), clean),
            ("b".to_owned(), stopped.clone()),
            ("c".to_owned(), stopped),
        ]);
        assert!(
            text.contains(
                "Clean runs (frame loop reached, nothing stopped on, ran to the timeout): 1 of 3"
            ),
            "{text}"
        );
        assert!(text.contains("  2 of 3  exit status 1\n"), "{text}");
        assert!(
            text.contains("  2 of 3  unimplemented IXUser slot 3\n"),
            "{text}"
        );
    }

    #[test]
    fn lines_that_are_not_json_records_are_ignored() {
        let report = report_run("warning: not a record\n\n{\"broken\n");
        assert_eq!(
            report.events, 1,
            "a line starting with a brace is counted even when malformed"
        );
        assert!(report.signatures().is_empty());
    }
    #[test]
    fn exit_statuses_are_decoded() {
        assert_eq!(
            super::decode_status(148),
            Some("0xC0000094, an integer division by zero")
        );
        assert!(super::decode_status(3).unwrap().starts_with("0x80000003"));
        assert_eq!(super::decode_status(0), None);
        assert_eq!(super::decode_status(42), None);
        assert_eq!(
            super::end_text(&super::RunEnd::Exited(148)),
            "exited by itself, status 148 (likely 0xC0000094, an integer division by zero)"
        );
        assert_eq!(
            super::end_text(&super::RunEnd::Exited(42)),
            "exited by itself, status 42"
        );
        for (status, code) in [
            (5, "0xC0000005"),
            (9, "0xC0000409"),
            (29, "0xC000001D"),
            (149, "0xC0000095"),
            (253, "0xC00000FD"),
        ] {
            assert!(
                super::decode_status(status).unwrap().starts_with(code),
                "status {status}"
            );
        }
        assert!(super::decode_status(137).unwrap().starts_with("SIGKILL"));
        assert!(super::decode_status(143).unwrap().starts_with("SIGTERM"));
    }
}
