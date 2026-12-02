#!/bin/bash
# Builds the Milestone 0 probes into $OUT (default: target/unified-memory-probes).
# Layout: $OUT/x86_64-windows/bx_host.dll + $OUT/x86_64-unix/bx_host.so (a Wine builtin pair), and
# the probe programs in $OUT.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${OUT:-$HERE/../../../target/unified-memory-probes}"
mkdir -p "$OUT/x86_64-windows" "$OUT/x86_64-unix"

# Native half: x86_64 Mach-O (the Wine process runs under Rosetta 2).
clang -target x86_64-apple-macos13 -O2 -Wall -Wextra -dynamiclib -fvisibility=hidden \
    -o "$OUT/x86_64-unix/bx_host.so" "$HERE/bx_host_unix.c"

# Windows half, then the 16-byte marker Wine's server looks for right after the DOS header.
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -shared -static-libgcc -o "$OUT/x86_64-windows/bx_host.dll" "$HERE/bx_host.c" -lntdll
python3 - "$OUT/x86_64-windows/bx_host.dll" <<'EOF'
import struct, sys
path = sys.argv[1]
data = bytearray(open(path, "rb").read())
lfanew = struct.unpack_from("<I", data, 0x3C)[0]
assert lfanew >= 0x40 + 32, "no room for the builtin marker before the PE header"
data[0x40:0x60] = b"Wine builtin DLL".ljust(32, b"\0")
open(path, "wb").write(data)
EOF

for probe in "$HERE"/p*.cpp; do
    name="$(basename "$probe" .cpp)"
    x86_64-w64-mingw32-g++ -std=c++20 -O2 -Wall -Wextra -static -o "$OUT/$name.exe" "$probe"
done
file "$OUT/x86_64-unix/bx_host.so" | sed 's/.*: //'
ls "$OUT"
