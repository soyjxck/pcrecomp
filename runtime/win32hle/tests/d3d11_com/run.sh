#!/bin/sh
# Direct3D 11 and DXGI as a guest calls them, checked without a GPU (Linux or macOS; needs a C
# compiler, SDL2 and SDL2_ttf, as the win32hle selftests do): comtest.c, linked with the whole
# layer built with HLE_WITH_D3D11 and a backend that keeps what it is given, calls every method
# through its object's vtable on a stack of its own and checks the stack after each call (the
# arguments each method takes off are the SDK headers': d3d11_vtables.h), then what a device, a
# swap chain, resources, shaders, states, a draw, a present, a query and a release do.
set -u
HERE=${D3D11_COM_DIR:-$(cd "$(dirname "$0")" && pwd)}     # set it when running a copy of this script
W=$(cd "$HERE/../.." && pwd)
OUT=${TMPDIR:-/tmp}/d3d11_com_test
rm -rf "$OUT"; mkdir -p "$OUT"
cd "$W"
CORE=$(ls *.c | grep -v _selftest.c)
# shellcheck disable=SC2086  # CORE is a list
${CC:-cc} -O0 -g -w -DHLE_WITH_D3D11 -I../recomp32 -I. -I../gfx $CORE "$HERE/comtest.c" \
    $(pkg-config --cflags --libs sdl2 SDL2_ttf) -lpthread -lm -o "$OUT/comtest" || exit 1
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy "$OUT/comtest" "$W/tests/dxbc/vs_basic.vs_5_0.cso" "$HERE/../d3d11_draw/ps_simple.ps_5_0.cso"
