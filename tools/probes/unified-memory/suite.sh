#!/bin/bash
# Runs every built conformance test in one bottle on one graphics backend and prints one line per
# test: its exit code and its last PASS/FAIL/SKIP lines. Used to compare graphics layers.
# usage: suite.sh <bottle> <backend> <output directory> [test name pattern] [extra bx-cli flags...]
# BX_SUITE_BIN names the folder of built shims and tests (default: build-shims/bin).
# One GPU job at a time: the whole suite runs under scripts/gpu-lock.sh (AGENTS.md Section 10).
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
[ "${BX_GPU_LOCK_HELD:-0}" = 1 ] || exec "$ROOT/scripts/gpu-lock.sh" bash "$0" "$@"
bottle="$1"; backend="$2"; out="$3"; pattern="${4:-test_}"; shift 3; [ $# -gt 0 ] && shift
BIN="${BX_SUITE_BIN:-$ROOT/build-shims/bin}"
mkdir -p "$out"
for exe in "$BIN"/test_*.exe; do
    name="$(basename "$exe" .exe)"
    case "$name" in *"$pattern"*) ;; *) continue ;; esac
    rm -f "$out/$name.jsonl"
    BX_LOG_FILE= "$ROOT/target/debug/bx-cli" run --bottle "$bottle" --backend "$backend" --shims "$BIN" \
        --gdk-libraries "$@" --log "$out/$name.jsonl" --timeout 150 --exe "$exe" > "$out/$name.out" 2>&1
    code=$?
    last="$(grep -a '^PASS\|^FAIL\|^SKIP' "$out/$name.out" | tail -2 | cut -c1-150 | tr '\n' '|')"
    echo "$name exit=$code $last"
done
