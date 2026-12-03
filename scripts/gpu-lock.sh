#!/bin/bash
# Runs a command while holding this machine's GPU lock, so only one GPU workload (a title run, a
# conformance or Mullion test, a suite) runs at a time, across every agent session and worktree.
#
#   scripts/gpu-lock.sh <command> [args...]
#
# The lock is a directory, $BX_GPU_LOCK (default ~/.cache/betterxen/gpu.lock), made atomically with
# mkdir; it holds the owner's pid and command. A waiter prints who holds it once, then waits.
# Stale locks are taken over atomically (renamed away first, so two waiters cannot both take one):
# a lock whose pid no longer exists, or one left without a pid file for over 30 s (a holder that
# died between mkdir and writing its pid). Re-entrant: a command run by a script that already holds
# the lock (BX_GPU_LOCK_HELD=1) runs at once. TERM, INT and HUP are passed to the command; the
# command's exit status is kept. A SIGKILL of this wrapper cannot be caught: the command keeps
# running and its lock is taken over as stale, so stop a locked command, never kill the wrapper.
set -u
[ $# -ge 1 ] || { echo "usage: $0 <command> [args...]" >&2; exit 2; }
if [ "${BX_GPU_LOCK_HELD:-0}" = 1 ]; then exec "$@"; fi
LOCK="${BX_GPU_LOCK:-$HOME/.cache/betterxen/gpu.lock}"
mkdir -p "$(dirname "$LOCK")"
age_of() { echo $(( $(date +%s) - $(stat -f %m "$1" 2>/dev/null || date +%s) )); }
told=0
until mkdir "$LOCK" 2>/dev/null; do
    owner="$(cat "$LOCK/pid" 2>/dev/null)"
    stale=0
    if [ -n "$owner" ]; then
        kill -0 "$owner" 2>/dev/null || stale=1
    elif [ -d "$LOCK" ] && [ "$(age_of "$LOCK")" -gt 30 ]; then
        stale=1
    fi
    if [ $stale = 1 ]; then
        # Take it over only if it is still the same stale lock: rename is atomic, one waiter wins.
        aside="$LOCK.stale.$$"
        if mv "$LOCK" "$aside" 2>/dev/null; then
            if [ "$(cat "$aside/pid" 2>/dev/null)" = "$owner" ]; then
                echo "gpu-lock: took over a stale lock (pid ${owner:-none})" >&2
                rm -rf "$aside"
            else
                # not the lock we judged (its holder just wrote a pid): put it back, never into another lock
                mv -n "$aside" "$LOCK" 2>/dev/null; [ -d "$aside" ] && rm -rf "$aside"
            fi
        fi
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
# A waiter may have renamed the fresh lock aside before the pid was written: hold it only if the
# pid file is ours, else start over.
if [ "$(cat "$LOCK/pid" 2>/dev/null)" != "$$" ]; then exec "$0" "$@"; fi
child=
forward() { [ -n "$child" ] && kill -"$1" "$child" 2>/dev/null; }
trap 'forward TERM' TERM
trap 'forward INT' INT
trap 'forward HUP' HUP
trap 'rm -rf "$LOCK"' EXIT
set -m   # job control: the background command keeps SIGINT, so Ctrl-C (forwarded) still stops it
BX_GPU_LOCK_HELD=1 "$@" &
child=$!
status=0
while true; do
    wait "$child"; status=$?
    kill -0 "$child" 2>/dev/null || break   # wait returns early when a trapped signal arrives
done
exit $status
