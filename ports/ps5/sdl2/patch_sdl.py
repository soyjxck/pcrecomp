"""Make an SDL2 release tree know the PlayStation 5 drivers of ports/ps5/sdl2.

    python3 -I patch_sdl.py <SDL2 source tree>

SDL lists its drivers in its own sources: each driver is declared in a
header and put in a table, under the macro SDL_config.h sets for it. This
adds the three PS5 drivers to those tables, beside the PS Vita's, turns off
SDL's dynamic API (a title loads no libraries) and lets SDL's Vulkan support
be built with no library loader (the driver is linked in). Copying the driver files
in and the configuration over SDL_config.h is ports/ps5/build-deps.sh's.
Running it twice changes nothing.
"""
import pathlib
import sys

root = pathlib.Path(sys.argv[1])


def insert(path, anchor, text):
    """text goes in front of anchor, which must be in the file once."""
    file = root / path
    source = file.read_bytes().decode("utf-8")
    if text in source:
        return
    if source.count(anchor) != 1:
        sys.exit("%s: %r is there %d times, not once" % (path, anchor, source.count(anchor)))
    at = source.index(anchor)
    file.write_bytes((source[:at] + text + source[at:]).encode("utf-8"))


def replace(path, old, new):
    """old, which must be in the file once, becomes new."""
    file = root / path
    source = file.read_bytes().decode("utf-8")
    if new in source:
        return
    if source.count(old) != 1:
        sys.exit("%s: %r is there %d times, not once" % (path, old, source.count(old)))
    file.write_bytes(source.replace(old, new).encode("utf-8"))


insert("src/video/SDL_sysvideo.h", "extern VideoBootStrap VITA_bootstrap;",
       "extern VideoBootStrap PS5_bootstrap;\n")
insert("src/video/SDL_video.c", "#ifdef SDL_VIDEO_DRIVER_VITA\n",
       "#ifdef SDL_VIDEO_DRIVER_PS5\n    &PS5_bootstrap,\n#endif\n")
insert("src/audio/SDL_sysaudio.h", "extern AudioBootStrap VITAAUD_bootstrap;",
       "extern AudioBootStrap PS5AUDIO_bootstrap;\n")
insert("src/audio/SDL_audio.c", "#ifdef SDL_AUDIO_DRIVER_VITA\n",
       "#ifdef SDL_AUDIO_DRIVER_PS5\n    &PS5AUDIO_bootstrap,\n#endif\n")
insert("src/joystick/SDL_sysjoystick.h", "extern SDL_JoystickDriver SDL_VITA_JoystickDriver;",
       "extern SDL_JoystickDriver SDL_PS5_JoystickDriver;\n")
insert("src/joystick/SDL_joystick.c", "#ifdef SDL_JOYSTICK_VITA\n",
       "#ifdef SDL_JOYSTICK_PS5\n    &SDL_PS5_JoystickDriver,\n#endif\n")
insert("src/dynapi/SDL_dynapi.h", "#ifndef SDL_DYNAMIC_API\n#define SDL_DYNAMIC_API 1",
       "#if !defined(SDL_DYNAMIC_API) && defined(__PROSPERO__)\n"
       "#define SDL_DYNAMIC_API 0 /* a PS5 title loads no libraries */\n#endif\n")
# SDL's Vulkan support expects to load the Vulkan loader; on the console the
# driver is linked into the title, and there is no loading to do.
replace("src/video/SDL_vulkan_internal.h",
        "#if defined(SDL_LOADSO_DISABLED) || defined(SDL_LOADSO_DUMMY)\n#error",
        "#if (defined(SDL_LOADSO_DISABLED) || defined(SDL_LOADSO_DUMMY)) && !defined(SDL_VIDEO_DRIVER_PS5)\n#error")
