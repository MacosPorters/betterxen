#!/bin/bash
# Runs a command while holding this machine's GPU lock, so only one GPU workload (a title run, a
# conformance or Mullion test, a suite) runs at a time, across every agent session and worktree.
#
#   scripts/gpu-lock.sh <command> [args...]
#
# The lock is a directory, $BX_GPU_LOCK (default ~/.cache/betterxen/gpu.lock), made atomically with
# mkdir; it holds the owner's pid and command. A waiter prints who holds it once, then waits. A lock
# whose pid no longer exists is stale and is taken over. Re-entrant: a command run under the lock by
# a script that already holds it (BX_GPU_LOCK_HELD=1) runs at once. The command's exit status is kept.
set -u
[ $# -ge 1 ] || { echo "usage: $0 <command> [args...]" >&2; exit 2; }
if [ "${BX_GPU_LOCK_HELD:-0}" = 1 ]; then exec "$@"; fi
LOCK="${BX_GPU_LOCK:-$HOME/.cache/betterxen/gpu.lock}"
mkdir -p "$(dirname "$LOCK")"
told=0
until mkdir "$LOCK" 2>/dev/null; do
    owner="$(cat "$LOCK/pid" 2>/dev/null)"
    if [ -n "$owner" ] && ! kill -0 "$owner" 2>/dev/null; then
        echo "gpu-lock: taking over a stale lock of pid $owner" >&2
        rm -rf "$LOCK"
        continue
    fi
    if [ $told = 0 ]; then
        echo "gpu-lock: waiting for pid ${owner:-?} ($(cat "$LOCK/command" 2>/dev/null | cut -c1-120))" >&2
        told=1
    fi
    sleep 2
done
echo $$ > "$LOCK/pid"
printf '%s ' "$@" > "$LOCK/command"
trap 'rm -rf "$LOCK"' EXIT INT TERM HUP
BX_GPU_LOCK_HELD=1 "$@"
