#!/bin/sh
# Direct3D 10/11 shader bytecode, checked without a GPU (Linux; needs gcc and python3).
#
#   1. disasm:  each fixture (fxc's bytecode of the .hlsl here, for shader models 4.0 to 5.0)
#               decoded by dxbc.c and listed in fxc's words; compare.py sets the listing beside
#               fxc's own (/Fc, the .asm here): every instruction and declaration must match.
#
# The fixtures are made on Windows with the Windows SDK's fxc, e.g.
#   fxc /nologo /T ps_5_0 /E main /Fo ps_flow.ps_5_0.cso /Fc ps_flow.ps_5_0.asm ps_flow.hlsl
set -u
HERE=${DXBC_TESTS_DIR:-$(cd "$(dirname "$0")" && pwd)}     # set it when running a copy of this script
RT=$(cd "$HERE/../.." && pwd)
OUT=${TMPDIR:-/tmp}/dxbc_test
rm -rf "$OUT"; mkdir -p "$OUT"
fail=0
gcc -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -I"$RT" -o "$OUT/disasm" "$HERE/disasm.c" "$RT/dxbc.c" || exit 1
for cso in "$HERE"/*.cso; do
    base=$(basename "$cso" .cso)
    "$OUT/disasm" "$cso" > "$OUT/$base.txt" || { echo "UNDECODABLE $base"; fail=1; continue; }
    python3 "$HERE/compare.py" "$OUT/$base.txt" "$HERE/$base.asm" || fail=1
done
[ $fail = 0 ] && echo "ok    every fixture decodes as fxc lists it" || echo "FAIL  (work in $OUT)"
exit $fail
