#!/bin/sh
# Direct3D 9 shaders and programs, checked without a GPU (Linux; needs gcc and glslangValidator).
#
#   1. smtest:  each fixture (fxc's bytecode of the .hlsl here) translated by d3d9_sm.c and
#               wrapped as GLSL ES 3.00: every one must validate.
#   2. gentest: d3d9_draw.c driven with a backend that keeps the text, through fixed function,
#               fixed function + ps_2_0, vs_3_0 + ps_3_0, vs_2_0 + ps_2_0, and two render targets
#               with 2D, cube and volume samplers and stencil on, the fixed-function texture
#               stages (seven at once: every kind of texture, generated coordinates, texture
#               matrices, projection, TEMP, LERP, DOT3, ...), in GLSL ES 3.00 and GLSL 4.50
#               (to SPIR-V): every program must validate and its two stages link. Then the
#               stream test: several vertex streams and instancing, what the backend is given
#               checked against what Direct3D 9 means; and the format test: DXT1 kept or decoded,
#               a half-float texture's swizzle and packed rows, a half-float target.
#
# The fixtures are made on Windows with the Windows SDK's fxc, e.g.
#   fxc /nologo /T ps_3_0 /E main /Fo ps3_flow.ps_3_0.cso ps3_flow.hlsl   (and /Od for the .od ones)
set -u
HERE=${D3D9_SHADERS_DIR:-$(cd "$(dirname "$0")" && pwd)}     # set it when running a copy of this script
RT=$(cd "$HERE/../../.." && pwd)
OUT=${TMPDIR:-/tmp}/d3d9_shaders_test
rm -rf "$OUT"; mkdir -p "$OUT/sm" "$OUT/gen"
CF="-std=gnu11 -O1 -Wall -Wno-unused-function -DHLE_WITH_D3D9 -DRECOMP_LOCAL_REGS -I$RT/win32hle -I$RT/gfx -I$RT/recomp32"
fail=0
gcc $CF -o "$OUT/smtest" "$HERE/smtest.c" "$RT/win32hle/d3d9_sm.c" -lm || exit 1
GEN_SRC="$HERE/gentest.c $RT/win32hle/d3d9_draw.c $RT/win32hle/d3d9_sm.c $RT/win32hle/d3d9_pixels.c"
gcc $CF -o "$OUT/gentest" $GEN_SRC -lm 2>/dev/null || gcc $CF -o "$OUT/gentest" $GEN_SRC -lm || exit 1
"$OUT/smtest" "$OUT/sm" "$HERE"/*.cso > "$OUT/smtest.log" || { cat "$OUT/smtest.log"; fail=1; }
for f in "$OUT"/sm/*.vert "$OUT"/sm/*.frag; do
    glslangValidator "$f" > "$OUT/v.log" 2>&1 || { echo "INVALID $(basename "$f")"; grep ERROR "$OUT/v.log" | head -5; fail=1; }
done
"$OUT/gentest" "$OUT/gen" "$HERE" 0 > /dev/null && "$OUT/gentest" "$OUT/gen" "$HERE" 1 > /dev/null || fail=1
for v in "$OUT"/gen/*.vert; do
    n=$(basename "$v" | sed 's/^p0*\([0-9]*\).*/\1/')
    case "$v" in *.vk.vert) vk=.vk; flags="-V -o /dev/null";; *) vk=; flags=;; esac
    fr=$(printf "%s/gen/p%03d%s.frag" "$OUT" $((n + 1)) "$vk")
    glslangValidator $flags -l "$v" "$fr" > "$OUT/v.log" 2>&1 ||
        { echo "PROGRAM FAILS $(basename "$v") + $(basename "$fr")"; grep ERROR "$OUT/v.log" | head -5; fail=1; }
done
if [ $fail = 0 ]; then
    echo "ok    $(ls "$OUT"/sm | wc -l) shaders translated, $(ls "$OUT"/gen | wc -l) program stages made, all valid and linked"
else
    echo "FAIL  (work in $OUT)"
fi
exit $fail
