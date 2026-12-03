#!/bin/bash
# Runs one built probe under CrossOver.
# usage: run.sh <bottle> <probe name without .exe> [arguments]
# BX_PROBE_BACKEND picks the graphics backend (default dxmt); CX_ROOT picks the CrossOver root
# (a bottle Mullion is installed into has a root of its own and needs it).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-$HERE/../../../target/unified-memory-probes}"
OUT="$(cd "$OUT" && pwd)"
CX="${CX_ROOT:-/Applications/CrossOver.app/Contents/SharedSupport/CrossOver}"
BACKEND="${BX_PROBE_BACKEND:-dxmt}"
bottle="$1"; probe="$2"; shift 2
cp "$OUT/x86_64-windows/bx_host.dll" "$OUT/bx_host.dll"
exec env -i HOME="$HOME" USER="$USER" TMPDIR="${TMPDIR:-/tmp}" PATH=/usr/bin:/bin \
    "$CX/bin/wine" --bottle "$bottle" \
    --env "CX_GRAPHICS_BACKEND=$BACKEND WINEDLLPATH=$OUT:$CX/lib/wine/x86_64-windows:$CX/lib/wine/i386-windows:$CX/lib/wine" \
    "$OUT/$probe.exe" "$@"
