#!/bin/sh
# Direct3D 10/11 shader bytecode, checked without a GPU (Linux; needs gcc, python3 and glslangValidator).
#
#   1. disasm:   each fixture (fxc's bytecode of the .hlsl here, for shader models 4.0 to 5.0)
#                decoded by dxbc.c and listed in fxc's words; compare.py sets the listing beside
#                fxc's own (/Fc, the .asm here): every instruction and declaration must match.
#   2. glsltest: each fixture translated by dxbc_glsl.c to GLSL 4.50 (Vulkan) and ES 3.20: every
#                translation must validate (glslangValidator, to SPIR-V for Vulkan); a refusal
#                must be one this file expects (EXPECTED_REFUSALS).
#
# The fixtures are made on Windows with the Windows SDK's fxc, e.g.
#   fxc /nologo /T ps_5_0 /E main /Fo ps_flow.ps_5_0.cso /Fc ps_flow.ps_5_0.asm ps_flow.hlsl
set -u
HERE=${DXBC_TESTS_DIR:-$(cd "$(dirname "$0")" && pwd)}     # set it when running a copy of this script
RT=$(cd "$HERE/../.." && pwd)
OUT=${TMPDIR:-/tmp}/dxbc_test
rm -rf "$OUT"; mkdir -p "$OUT/glsl"
# hull and domain shaders are not translated yet; ES has no textureQueryLod
EXPECTED_REFUSALS="hs_tess.hs_5_0 (vk) hs_tess.hs_5_0 (es) ds_tess.ds_5_0 (vk) ds_tess.ds_5_0 (es) ps_ops.ps_5_0 (es)"
fail=0
CF="-std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -I$RT"
gcc $CF -o "$OUT/disasm" "$HERE/disasm.c" "$RT/dxbc.c" || exit 1
gcc $CF -o "$OUT/glsltest" "$HERE/glsltest.c" "$RT/dxbc.c" "$RT/dxbc_glsl.c" || exit 1
for cso in "$HERE"/*.cso; do
    base=$(basename "$cso" .cso)
    "$OUT/disasm" "$cso" > "$OUT/$base.txt" || { echo "UNDECODABLE $base"; fail=1; continue; }
    python3 "$HERE/compare.py" "$OUT/$base.txt" "$HERE/$base.asm" > "$OUT/cmp.log" || { cat "$OUT/cmp.log"; fail=1; }
done
[ $fail = 0 ] && echo "ok    every fixture decodes as fxc lists it ($(ls "$HERE"/*.cso | wc -l) shaders)"
"$OUT/glsltest" "$OUT/glsl" "$HERE"/*.cso > "$OUT/glsltest.log" || fail=1
while IFS= read -r l; do
    case "$l" in
    refused*)
        what=$(echo "$l" | sed 's/^refused \([^:]*\):.*/\1/')
        case " $EXPECTED_REFUSALS " in *" $what "*) ;; *) echo "UNEXPECTED $l"; fail=1;; esac ;;
    *) echo "$l"; fail=1 ;;
    esac
done < "$OUT/glsltest.log"
bad=0
for g in "$OUT"/glsl/*; do
    case "$g" in
    *.vk.*) glslangValidator -V --target-env vulkan1.3 -o /dev/null "$g" > "$OUT/v.log" 2>&1 ;;
    *) glslangValidator "$g" > "$OUT/v.log" 2>&1 ;;
    esac
    if [ $? != 0 ]; then echo "INVALID $(basename "$g")"; grep -E "ERROR" "$OUT/v.log" | head -4; bad=1; fi
done
[ $bad = 0 ] && echo "ok    $(ls "$OUT"/glsl | wc -l) translations, all valid" || fail=1
[ $fail = 0 ] || echo "FAIL  (work in $OUT)"
exit $fail
