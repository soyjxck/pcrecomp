#!/bin/sh
# Direct3D 11's drawing half, checked without a GPU (Linux; needs gcc and glslangValidator).
#
#   drawtest: d3d11_draw.c driven through a backend that keeps what it is given, with Vulkan's
#             GLSL 4.50 and bindings and with OpenGL ES 3.20's: formats as gfx makes them,
#             views, samplers, an input layout (appended offsets, integers, B, G, R, A colour),
#             the raster, blend, depth and stencil states (each target its own blend; a
#             counter-clockwise front), constant buffers (a dynamic one through the ring, sent
#             once a frame unless written), indexed and instanced draws, a geometry shader,
#             depth alone, clears and a copy, each checked against what Direct3D 11 means.
#             Then every pipeline's stages must validate and link.
#
# The fixtures here and in ../dxbc are fxc's (Windows SDK), e.g.
#   fxc /nologo /T vs_5_0 /E main /Fo vs_gs.vs_5_0.cso vs_gs.hlsl
set -u
HERE=${D3D11_DRAW_DIR:-$(cd "$(dirname "$0")" && pwd)}     # set it when running a copy of this script
RT=$(cd "$HERE/../../.." && pwd)
W=$RT/win32hle
OUT=${TMPDIR:-/tmp}/d3d11_draw_test
rm -rf "$OUT"; mkdir -p "$OUT/vk" "$OUT/es"
CF="-std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DHLE_WITH_D3D11 -I$W -I$RT/gfx"
gcc $CF -o "$OUT/drawtest" "$HERE/drawtest.c" "$W/d3d11_draw.c" "$W/d3d11_format.c" "$W/dxbc.c" "$W/dxbc_glsl.c" || exit 1
fail=0
"$OUT/drawtest" "$OUT/vk" "$W/tests/dxbc" "$HERE" 1 || fail=1
"$OUT/drawtest" "$OUT/es" "$W/tests/dxbc" "$HERE" 0 || fail=1
n=0
for lang in vk es; do
    for v in "$OUT/$lang"/p*.vert; do
        p=${v%.vert}
        files="$v"
        [ -f "$p.geom" ] && files="$files $p.geom"
        files="$files $p.frag"
        if [ $lang = vk ]; then flags="-V -o /dev/null"; else flags=; fi
        glslangValidator $flags -l $files > "$OUT/v.log" 2>&1 ||
            { echo "PIPELINE FAILS ($lang) $(basename "$p")"; grep -i "error" "$OUT/v.log" | head -5; fail=1; }
        n=$((n + 1))
    done
done
if [ $fail = 0 ]; then echo "ok    $n pipelines' stages valid and linked"; else echo "FAIL  (work in $OUT)"; fi
exit $fail
