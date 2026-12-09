#!/usr/bin/env bash
# pcrecomp - build the libraries a PlayStation 5 title of win32hle links.
#
#   ports/ps5/build-deps.sh
#
# Into $PS5_DEPS (default: ps5-deps beside the payload SDK), as static
# libraries with their headers:
#
#   SDL2       with this folder's drivers for the console (sdl2/: the display
#              through Vulkan, the sound, the pad): win32hle's window, sound,
#              pad and timers are SDL's on every host
#   SDL2_ttf   with FreeType (the copy SDL2_ttf's release carries): GDI's text
#   libogg, libvorbis, libvorbisfile
#              music a game plays through vorbisfile.dll (HLE_WITH_LIBVORBIS)
#   ffmpeg     (avformat, avcodec, swscale, swresample, avutil) a game's movies
#   zlib, glslang (with SPIRV-Tools)
#              the Vulkan backend compiles its shaders at run time
#
# Each is fetched as a release archive and checked against the hash pinned
# here, and built with the payload SDK's compiler (PS5_PAYLOAD_SDK). A library
# is built again when its version or (SDL2) this folder's drivers change.
# Nothing is installed on the host and nothing touches the console.
#
#   PS5_PAYLOAD_SDK   the PS5 payload SDK (the fork with libps5platform)
#   PS5_DEPS          where to install
#   BUILD_JOBS        parallel jobs (default 8)
set -euo pipefail

here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
sdk=${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK to the PS5 payload SDK}
deps=${PS5_DEPS:-$(dirname "$sdk")/ps5-deps}
work="$deps/.work"
jobs=${BUILD_JOBS:-8}
toolchain="$here/ps5.cmake"
export PS5_PAYLOAD_SDK="$sdk" PS5_DEPS="$deps"
CC="$sdk/bin/prospero-clang"
AR="$sdk/bin/prospero-ar"
mkdir -p "$deps/lib" "$deps/include" "$work"

sdl_version=2.32.10
sdl_hash=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
ttf_version=2.24.0
ttf_hash=0b2bf1e7b6568adbdbc9bb924643f79d9dedafe061fa1ed687d1d9ac4e453bfd
ogg_version=1.3.6
ogg_hash=83e6704730683d004d20e21b8f7f55dcb3383cdf84c0daedf30bde175f774638
vorbis_version=1.3.7
vorbis_hash=0e982409a9c3fc82ee06e08205b1355e5c6aa4c36bca58146ef399621b0ce5ab
ffmpeg_version=7.1.1
ffmpeg_hash=733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1
zlib_version=1.3.1
zlib_hash=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
glslang_version=15.1.0
glslang_hash=4bdcd8cdb330313f0d4deed7be527b0ac1c115ff272e492853a6e98add61b4bc
# SPIRV-Tools and SPIRV-Headers at the revisions glslang's known_good.json
# names for that release (checked below against the file itself).
spirv_tools_commit=4d2f0b40bfe290dea6c6904dafdf7fd8328ba346
spirv_tools_hash=41481a45441d92b2404aa06bdecbb0302f22636335be4e19023632c83fa89aa1
spirv_headers_commit=3f17b2af6784bfa2c5aa5dbb8e0e74a607dd8b3b
spirv_headers_hash=2301e11e5c77213258d6863bf4e6c607a8c6431fa8336e98ac6a2131bd6284f8

fetch() {   # url file sha256
    local url=$1 file=$2 hash=$3
    if [[ ! -f $file ]]; then
        curl -fsSL --retry 3 -o "$file.part" "$url"
        mv "$file.part" "$file"
    fi
    local got
    got=$(sha256sum "$file" | cut -d' ' -f1)
    if [[ $got != "$hash" ]]; then
        echo "checksum mismatch for $file: got $got, pinned $hash" >&2
        exit 1
    fi
}

unpack() {   # archive: a fresh tree in $work, its path printed
    local archive=$1 name
    name=$(basename "$archive" .tar.gz)
    rm -rf "${work:?}/$name"
    tar -xzf "$archive" -C "$work"
    echo "$work/$name"
}

stale() {   # name stamp: whether the library has to be built again
    [[ $(cat "$deps/.$1-version" 2> /dev/null) != "$2" ]]
}

# Compiles "<source> <object>" lines from standard input, $jobs at a time,
# with the flags given; the first errors are shown and the build stops.
compile() {
    local log="$work/compile.log" running=0 failed=0 src obj
    : > "$log"
    while read -r src obj; do
        { "$CC" "$@" -c "$src" -o "$obj" 2>> "$log" || { echo "FAILED: $src" >> "$log"; exit 1; }; } &
        running=$((running + 1))
        if (( running >= jobs )); then
            wait -n || failed=1
            running=$((running - 1))
        fi
    done
    while (( running > 0 )); do
        wait -n || failed=1
        running=$((running - 1))
    done
    if (( failed )); then
        grep -E "error|FAILED" "$log" | head -40 >&2
        exit 1
    fi
}

# objects for a list of sources (relative to a root), one folder per library
objects_for() {   # root objdir source...
    local root=$1 obj=$2 src
    shift 2
    mkdir -p "$obj"
    for src in "$@"; do
        local rel=${src#"$root"/}
        echo "$src $obj/${rel//\//_}.o"
    done
}

archive() {   # archive objdir
    rm -f "$1"
    "$AR" rcs "$1" "$2"/*.o
}

configure() {   # source build [cmake options...]
    local source=$1 build=$2
    shift 2
    cmake -S "$source" -B "$build" -G Ninja -DCMAKE_TOOLCHAIN_FILE="$toolchain" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$deps" -DBUILD_SHARED_LIBS=OFF \
        -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "$@" > "$build.configure.log" 2>&1 ||
        { tail -30 "$build.configure.log" >&2; exit 1; }
}

build() {   # build
    cmake --build "$1" -j "$jobs" > "$1.build.log" 2>&1 ||
        { grep -E "error|FAILED" "$1.build.log" | head -30 >&2; exit 1; }
    cmake --install "$1" > "$1.install.log" 2>&1 || { tail -20 "$1.install.log" >&2; exit 1; }
}

# ---- SDL2 with the console's drivers ----------------------------------------------
drivers=$(cd "$here/sdl2" && find . -type f -print0 | sort -z | xargs -0 sha256sum | sha256sum | cut -c1-16)
if stale sdl2 "$sdl_version $drivers"; then
    echo "==> SDL2 $sdl_version (drivers $drivers)"
    fetch "https://github.com/libsdl-org/SDL/releases/download/release-$sdl_version/SDL2-$sdl_version.tar.gz" \
        "$work/SDL2-$sdl_version.tar.gz" "$sdl_hash"
    src=$(unpack "$work/SDL2-$sdl_version.tar.gz")
    python3 -I "$here/sdl2/patch_sdl.py" "$src"
    cp -r "$here/sdl2/src/." "$src/src/"
    cp "$here/sdl2/SDL_config_ps5.h" "$src/include/SDL_config.h"
    sources=("$src"/src/*.c)
    for dir in atomic audio cpuinfo dynapi events file haptic hidapi joystick libm locale misc power \
               render sensor stdlib thread timer video \
               audio/dummy audio/ps5 haptic/dummy joystick/virtual joystick/ps5 loadso/dummy \
               locale/dummy misc/dummy render/software sensor/dummy thread/pthread timer/unix \
               video/yuv2rgb video/ps5 filesystem/dummy; do
        sources+=("$src/src/$dir"/*.c)
    done
    rm -rf "$work/obj-sdl2"
    objects_for "$src" "$work/obj-sdl2" "${sources[@]}" |
        compile -O2 -fPIC -w -DNDEBUG -I"$src/include"
    archive "$deps/lib/libSDL2.a" "$work/obj-sdl2"
    rm -rf "$deps/include/SDL2"
    mkdir -p "$deps/include/SDL2"
    cp "$src"/include/*.h "$deps/include/SDL2/"
    echo "$sdl_version $drivers" > "$deps/.sdl2-version"
fi

# ---- SDL2_ttf with FreeType ----------------------------------------------------------
if stale sdl2_ttf "$ttf_version $sdl_version"; then
    echo "==> SDL2_ttf $ttf_version (with its FreeType)"
    fetch "https://github.com/libsdl-org/SDL_ttf/releases/download/release-$ttf_version/SDL2_ttf-$ttf_version.tar.gz" \
        "$work/SDL2_ttf-$ttf_version.tar.gz" "$ttf_hash"
    src=$(unpack "$work/SDL2_ttf-$ttf_version.tar.gz")
    ft="$src/external/freetype"
    # FreeType's modules as its include/freetype/config/ftmodule.h lists them,
    # with the base and the two decompressors (the zlib it carries)
    ft_sources=()
    for name in ftsystem ftinit ftdebug ftbase ftbbox ftglyph ftbdf ftbitmap ftcid ftfstype ftgasp \
                ftgxval ftmm ftotval ftpatent ftpfr ftstroke ftsynth fttype1 ftwinfnt; do
        ft_sources+=("$ft/src/base/$name.c")
    done
    for name in autofit/autofit truetype/truetype type1/type1 cff/cff cid/type1cid pfr/pfr \
                type42/type42 winfonts/winfnt pcf/pcf bdf/bdf psaux/psaux psnames/psnames \
                pshinter/pshinter sfnt/sfnt smooth/smooth raster/raster sdf/sdf svg/svg \
                gzip/ftgzip lzw/ftlzw; do
        ft_sources+=("$ft/src/$name.c")
    done
    rm -rf "$work/obj-freetype" "$work/obj-ttf"
    objects_for "$ft" "$work/obj-freetype" "${ft_sources[@]}" |
        compile -O2 -fPIC -w -DNDEBUG -DFT2_BUILD_LIBRARY -I"$ft/include"
    archive "$deps/lib/libfreetype.a" "$work/obj-freetype"
    objects_for "$src" "$work/obj-ttf" "$src/SDL_ttf.c" |
        compile -O2 -fPIC -w -DNDEBUG -DTTF_USE_HARFBUZZ=0 -I"$deps/include/SDL2" -I"$ft/include"
    archive "$deps/lib/libSDL2_ttf.a" "$work/obj-ttf"
    cp "$src/SDL_ttf.h" "$deps/include/SDL2/"
    rm -rf "$deps/include/freetype2"
    mkdir -p "$deps/include/freetype2"
    cp -r "$ft/include/." "$deps/include/freetype2/"
    echo "$ttf_version $sdl_version" > "$deps/.sdl2_ttf-version"
fi

# ---- libogg, libvorbis, libvorbisfile ---------------------------------------------------
if stale ogg "$ogg_version"; then
    echo "==> libogg $ogg_version"
    fetch "https://downloads.xiph.org/releases/ogg/libogg-$ogg_version.tar.gz" \
        "$work/libogg-$ogg_version.tar.gz" "$ogg_hash"
    src=$(unpack "$work/libogg-$ogg_version.tar.gz")
    # what configure would write: the console is LP64 with <stdint.h>
    cat > "$src/include/ogg/config_types.h" << 'EOF'
#ifndef __CONFIG_TYPES_H__
#define __CONFIG_TYPES_H__
#include <stdint.h>
typedef int16_t ogg_int16_t;
typedef uint16_t ogg_uint16_t;
typedef int32_t ogg_int32_t;
typedef uint32_t ogg_uint32_t;
typedef int64_t ogg_int64_t;
typedef uint64_t ogg_uint64_t;
#endif
EOF
    rm -rf "$work/obj-ogg"
    objects_for "$src" "$work/obj-ogg" "$src/src/bitwise.c" "$src/src/framing.c" |
        compile -O2 -fPIC -w -DNDEBUG -I"$src/include"
    archive "$deps/lib/libogg.a" "$work/obj-ogg"
    rm -rf "$deps/include/ogg"
    mkdir -p "$deps/include/ogg"
    cp "$src"/include/ogg/*.h "$deps/include/ogg/"
    echo "$ogg_version" > "$deps/.ogg-version"
fi

if stale vorbis "$vorbis_version $ogg_version"; then
    echo "==> libvorbis $vorbis_version"
    fetch "https://downloads.xiph.org/releases/vorbis/libvorbis-$vorbis_version.tar.gz" \
        "$work/libvorbis-$vorbis_version.tar.gz" "$vorbis_hash"
    src=$(unpack "$work/libvorbis-$vorbis_version.tar.gz")
    sources=()
    for file in "$src"/lib/*.c; do
        case $(basename "$file") in
            # the test programs, the encoder and vorbisfile (an archive of its own)
            barkmel.c | psytune.c | tone.c | vorbisenc.c | vorbisfile.c) ;;
            *) sources+=("$file") ;;
        esac
    done
    rm -rf "$work/obj-vorbis" "$work/obj-vorbisfile"
    objects_for "$src" "$work/obj-vorbis" "${sources[@]}" |
        compile -O2 -fPIC -w -DNDEBUG -I"$src/include" -I"$src/lib" -I"$deps/include"
    archive "$deps/lib/libvorbis.a" "$work/obj-vorbis"
    objects_for "$src" "$work/obj-vorbisfile" "$src/lib/vorbisfile.c" |
        compile -O2 -fPIC -w -DNDEBUG -I"$src/include" -I"$src/lib" -I"$deps/include"
    archive "$deps/lib/libvorbisfile.a" "$work/obj-vorbisfile"
    rm -rf "$deps/include/vorbis"
    mkdir -p "$deps/include/vorbis"
    cp "$src"/include/vorbis/*.h "$deps/include/vorbis/"
    echo "$vorbis_version $ogg_version" > "$deps/.vorbis-version"
fi

# ---- ffmpeg: a game's movies --------------------------------------------------------------
# The decoders and containers games of the DirectShow and Video for Windows
# years made their movies with (AVI with MPEG-1, MPEG-4 part 2 (Xvid, DivX)
# or H.264, Windows Media's MPEG-4 v3, MPEG files, QuickTime and Matroska as
# mods bring them), and nothing else: no network, no devices, no filters.
# LGPL (no GPL parts are enabled). The C code only: the console's builds
# have no assembler for ffmpeg's x86 kernels. (HEVC is in for its own sake and
# for H.264's: 7.1's H.264 decoder calls the film grain code only HEVC builds.)
ffmpeg_stamp="$ffmpeg_version h264+hevc"
if stale ffmpeg "$ffmpeg_stamp"; then
    echo "==> ffmpeg $ffmpeg_version"
    fetch "https://ffmpeg.org/releases/ffmpeg-$ffmpeg_version.tar.xz" \
        "$work/ffmpeg-$ffmpeg_version.tar.xz" "$ffmpeg_hash"
    rm -rf "$work/ffmpeg-$ffmpeg_version" "$work/ffmpeg-build"
    tar -xJf "$work/ffmpeg-$ffmpeg_version.tar.xz" -C "$work"
    mkdir -p "$work/ffmpeg-build"
    (cd "$work/ffmpeg-build" && "$work/ffmpeg-$ffmpeg_version/configure" --prefix="$deps" \
        --enable-cross-compile --target-os=freebsd --arch=x86_64 \
        --cc="$CC" --ar="$AR" --ranlib="$sdk/bin/prospero-ranlib" --nm="$sdk/bin/prospero-nm" \
        --strip="$sdk/bin/prospero-strip" --pkg-config=false \
        --enable-static --disable-shared --enable-pic --disable-programs --disable-doc --disable-debug \
        --disable-network --disable-autodetect --disable-everything --disable-x86asm \
        --disable-avdevice --disable-avfilter --disable-postproc --enable-swscale --enable-swresample \
        --enable-protocol=file \
        --enable-demuxer=avi,mov,matroska,ogg,mpegps,mpegts,mpegvideo,wav \
        --enable-decoder=h264,hevc,mpeg4,msmpeg4v3,mpeg1video,mpeg2video,vp8,vp9,theora,pcm_s16le,pcm_u8,adpcm_ms,adpcm_ima_wav,mp2,mp3,aac,vorbis \
        --enable-parser=h264,hevc,mpeg4video,mpegvideo,mpegaudio,aac,vp8,vp9 \
        --extra-cflags="-O2" > configure.log 2>&1) ||
        { tail -30 "$work/ffmpeg-build/configure.log" >&2; exit 1; }
    (cd "$work/ffmpeg-build" && make -j "$jobs" > build.log 2>&1 && make install > install.log 2>&1) ||
        { grep -E "error|Error" "$work/ffmpeg-build/build.log" | head -30 >&2; exit 1; }
    echo "$ffmpeg_stamp" > "$deps/.ffmpeg-version"
fi

# ---- zlib ---------------------------------------------------------------------------
if [[ ! -f $deps/lib/libz.a ]] || stale zlib "$zlib_version"; then
    echo "==> zlib $zlib_version"
    fetch "https://github.com/madler/zlib/releases/download/v$zlib_version/zlib-$zlib_version.tar.gz" \
        "$work/zlib-$zlib_version.tar.gz" "$zlib_hash"
    src=$(unpack "$work/zlib-$zlib_version.tar.gz")
    rm -rf "$work/zlib-build"
    configure "$src" "$work/zlib-build" -DZLIB_BUILD_EXAMPLES=OFF
    # only the static library: the shared one and the examples would be linked
    cmake --build "$work/zlib-build" -j "$jobs" --target zlibstatic > "$work/zlib-build.build.log" 2>&1 ||
        { grep -E "error|FAILED" "$work/zlib-build.build.log" | head -30 >&2; exit 1; }
    cp "$work/zlib-build/libz.a" "$deps/lib/libz.a"
    cp "$src/zlib.h" "$work/zlib-build/zconf.h" "$deps/include/"
    echo "$zlib_version" > "$deps/.zlib-version"
fi

# ---- glslang (with SPIRV-Tools) -------------------------------------------------------
if [[ ! -f $deps/lib/libglslang.a ]] || stale glslang "$glslang_version"; then
    echo "==> glslang $glslang_version"
    fetch "https://github.com/KhronosGroup/glslang/archive/refs/tags/$glslang_version.tar.gz" \
        "$work/glslang-$glslang_version.tar.gz" "$glslang_hash"
    rm -rf "$work/glslang-$glslang_version" "$work/glslang-build"
    tar -xzf "$work/glslang-$glslang_version.tar.gz" -C "$work"
    source_dir="$work/glslang-$glslang_version"
    read -r want_tools want_headers < <(python3 -I - "$source_dir/known_good.json" << 'PY'
import json, sys
commits = {c["name"]: c["commit"] for c in json.load(open(sys.argv[1]))["commits"]}
print(commits["spirv-tools"], commits["spirv-tools/external/spirv-headers"])
PY
    )
    if [[ $want_tools != "$spirv_tools_commit" || $want_headers != "$spirv_headers_commit" ]]; then
        echo "glslang $glslang_version names SPIRV-Tools $want_tools and SPIRV-Headers $want_headers;" >&2
        echo "this script pins $spirv_tools_commit and $spirv_headers_commit" >&2
        exit 1
    fi
    fetch "https://github.com/KhronosGroup/SPIRV-Tools/archive/$spirv_tools_commit.tar.gz" \
        "$work/spirv-tools-$spirv_tools_commit.tar.gz" "$spirv_tools_hash"
    fetch "https://github.com/KhronosGroup/SPIRV-Headers/archive/$spirv_headers_commit.tar.gz" \
        "$work/spirv-headers-$spirv_headers_commit.tar.gz" "$spirv_headers_hash"
    mkdir -p "$source_dir/External/spirv-tools"
    tar -xzf "$work/spirv-tools-$spirv_tools_commit.tar.gz" -C "$source_dir/External/spirv-tools" --strip-components=1
    mkdir -p "$source_dir/External/spirv-tools/external/spirv-headers"
    tar -xzf "$work/spirv-headers-$spirv_headers_commit.tar.gz" \
        -C "$source_dir/External/spirv-tools/external/spirv-headers" --strip-components=1
    configure "$source_dir" "$work/glslang-build" \
        -DENABLE_OPT=ON -DALLOW_EXTERNAL_SPIRV_TOOLS=OFF -DBUILD_EXTERNAL=ON -DENABLE_HLSL=ON \
        -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF -DENABLE_GLSLANG_JS=OFF \
        -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF \
        -DCMAKE_CXX_FLAGS="-w"
    build "$work/glslang-build"
    echo "$glslang_version" > "$deps/.glslang-version"
fi

echo "==> $deps"
ls "$deps/lib" | tr '\n' ' '
echo
