# ports/ps5: a win32hle game as a PlayStation 5 homebrew title

A game lifted onto `runtime/win32hle` runs on SDL2, OpenGL ES or Vulkan
(`runtime/gfx`) and a little POSIX. This folder is what it takes to build the
same game into a homebrew title for a jailbroken PlayStation 5: a folder with
an `eboot.bin` that the console's home screen starts. Trails in the Sky FC is
the first title built with it.

**State.** Trails in the Sky FC built with it plays on a console. The
console code it is written from (the Drakengard 3 port's PS5 host, in the
ps3recomp fork's `runtime/platform/ps5`) is marked where it was taken from.

## What it stands on

Not Sony's SDK. The PS5 payload SDK and three projects built on it:

| Project | What | Licence |
| --- | --- | --- |
| [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk) | compiler wrappers, C library, link stubs | GPL-3.0-or-later |
| PS5_PayloadSDK (mihawk-99's fork) | `libps5platform.a`: the title heap and thread stacks in direct memory, C library stand-ins | GPL-3.0-or-later |
| PS5_Mesa, PS5_Vulkan | RADV built for the console and linked into the title, the link recipe, the signing tool, `libc.prx` | Mesa MIT; PS5_Vulkan GPL-3.0-or-later |

PS5_VulkanTemplate's `ps5/tools/bootstrap.sh` builds them side by side.

**Licence of a title.** The platform layer and PS5_Vulkan's start-up code are
linked into every title, so a title that is handed out is under the GPL-3.0 as
a whole and must come with its complete source.

## The pieces

| File | What |
| --- | --- |
| `sdl2/` | SDL2's drivers for the console, added to a pinned SDL2 release: `src/video/ps5` (the display: Vulkan through `VK_KHR_display`, the driver's own `vk_icdGetInstanceProcAddr` as SDL's Vulkan loader), `src/audio/ps5` (`sceAudioOut`), `src/joystick/ps5` (`scePad`, with its own game controller mapping), `SDL_config_ps5.h`, and `patch_sdl.py`, which lists the drivers in SDL's tables. Modelled on SDL's PS Vita port. |
| `build-deps.sh` | Builds the libraries a title links into `$PS5_DEPS`, each from a release archive checked against a pinned hash: SDL2 with those drivers, SDL2_ttf with its FreeType, libogg, libvorbis, libvorbisfile, ffmpeg (a game's movies: the decoders of AVI-era games), zlib and glslang. |
| `ps5_title.c`, `ps5_title.h` | The process around the game: the content folder (`/app0/`) and the data folder (`/app0/` or `/download0/`), the log in the data folder, the game on a thread with a desktop's stack (the console's main thread has 2 MB), and the end of the title (a request to the shell; `exit` is wrapped). |
| `link-title.sh` | Links objects and archives with the Vulkan driver through PS5_Vulkan's recipe, converts and signs the result, and writes the title folder (`eboot.bin`, `sce_module/libc.prx`, `sce_sys/param.json`, `sce_sys/icon0.png`). It refuses a title that imports a name no module a title loads exports: such a call would jump to address 0. |
| `ps5.cmake` | The CMake toolchain `build-deps.sh` builds zlib and glslang with. |

## What the runtime does on the console

- **Drawing** is `runtime/gfx/gfx_vulkan.c`. Its Vulkan commands are looked
  up rather than linked; with `GFX_VULKAN_SDL_LOADER` the lookup starts from
  SDL's Vulkan loader, which the console's video driver fills with the
  driver's own entry point. `GFX_NO_GLES` leaves OpenGL ES out (the console
  has none) and makes Vulkan Direct3D 9's default.
- **The working directory**: a title is refused `chdir`, so `hle_chdir`
  keeps the game's folder in win32hle, and relative guest paths, the current
  directory the guest asks for and the paths it is shown are taken against it
  (`HLE_NO_CHDIR=1` makes a desktop host refuse `chdir` the same way, to test
  it there).
- **Guest memory** is one block (`HLE_GUEST_ARENA`, as on the Switch), taken
  from the title heap, which is direct memory: anonymous mappings come out of
  the title's small flexible memory.
- **Threads** keep the creating thread's floating-point state (the platform
  layer's thread wrap) and get a 2 MB stack in direct memory unless they ask
  for more.
- **Names the console lacks**: `timegm` (counted in `kernel32_ext.c`, as on
  the Switch), `gethostbyname` (answered with `getaddrinfo` in `wsock32.c`);
  `access`, `getcwd`, `realpath`, `popen` and the others the link recipe binds
  to the platform layer's stand-ins.

## Building a title

```sh
export PS5_PAYLOAD_SDK=<PS5_VulkanTemplate>/.deps/native/ps5-payload-sdk
export PS5_VULKAN_DIR=<PS5_Vulkan>
export PS5_DEPS=<a folder for the console's libraries>
ports/ps5/build-deps.sh
```

then compile the title's sources and the runtime with
`$PS5_PAYLOAD_SDK/bin/prospero-clang -fPIC` and
`-DGFX_WITH_VULKAN -DGFX_VULKAN_SDL_LOADER -DGFX_NO_GLES -DHLE_GUEST_ARENA=<bytes>`,
with `$PS5_DEPS/include/SDL2`, `$PS5_DEPS/include`, the RADV release's
`include` and this folder on the include path, `ps5_title.c` among the
sources, and hand the objects and `$PS5_DEPS/lib`'s archives to
`link-title.sh`. Trails' `tools/build_portable.sh ps5` is a worked example.

On the console the title folder goes to `/data/homebrew/<TITLE_ID>/`, where
the loader mounts it as `/app0`.
