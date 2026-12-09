# pcrecomp - CMake toolchain for libraries of a PlayStation 5 homebrew title.
#
# The payload SDK's own toolchain (PS5_PAYLOAD_SDK names its root: the fork
# with libps5platform), with nothing linked while configuring: a title is
# linked by ports/ps5/link-title.sh with the Vulkan driver whole, so a
# compiler check that links a program would say nothing true.
if(NOT DEFINED ENV{PS5_PAYLOAD_SDK} OR NOT EXISTS "$ENV{PS5_PAYLOAD_SDK}/toolchain/prospero.cmake")
    message(FATAL_ERROR "PS5_PAYLOAD_SDK must name the PS5 payload SDK "
        "(the directory holding toolchain/prospero.cmake)")
endif()
include("$ENV{PS5_PAYLOAD_SDK}/toolchain/prospero.cmake")

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_VERBOSE_MAKEFILE OFF CACHE BOOL "" FORCE)

if(DEFINED ENV{PS5_DEPS})
    list(APPEND CMAKE_FIND_ROOT_PATH "$ENV{PS5_DEPS}")
    list(APPEND CMAKE_PREFIX_PATH "$ENV{PS5_DEPS}")
endif()
