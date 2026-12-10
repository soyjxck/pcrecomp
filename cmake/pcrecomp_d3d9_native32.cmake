# pcrecomp_d3d9_native32(<target>)
#
# pcrecomp's own Direct3D 9 and D3DX (runtime/win32hle) for a Windows host on
# runtime/native32, drawing through runtime/gfx into the game's own window:
# Vulkan, and Direct3D 12 where the backend is in the tree. The host binds
# win32hle_d3d9 and win32hle_d3dx9 in place of d3d9.dll's and d3dx9_NN.dll's
# exports and sets hle_d3d9_host_window (runtime/win32hle/on_native32.c), so
# Windows' Direct3D 9 is never loaded.
#
# The Vulkan headers and glslang (which makes the shaders SPIR-V as the game
# runs) are fetched and built with the target: glslang as a static library of
# the host's own architecture, since the Vulkan SDK carries 64-bit libraries
# only and a native32 host is 32-bit. Nothing of Vulkan is linked: the loader,
# vulkan-1.dll, comes with every Vulkan driver and is loaded at run time. To
# build without the network, point FETCHCONTENT_SOURCE_DIR_PCRECOMP_GLSLANG
# and FETCHCONTENT_SOURCE_DIR_PCRECOMP_VULKAN_HEADERS at checkouts of the tags
# below.
#
#   include(${PCRECOMP}/cmake/pcrecomp_d3d9_native32.cmake)
#   pcrecomp_d3d9_native32(mygame)
set(PCRECOMP_D3D9_RUNTIME "${CMAKE_CURRENT_LIST_DIR}/../runtime")
include(FetchContent)

function(pcrecomp_d3d9_native32 target)
  set(r "${PCRECOMP_D3D9_RUNTIME}")
  FetchContent_Declare(pcrecomp_vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG vulkan-sdk-1.4.341.0
    GIT_SHALLOW TRUE)
  FetchContent_Declare(pcrecomp_glslang
    GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git
    GIT_TAG vulkan-sdk-1.4.341.0
    GIT_SHALLOW TRUE)
  # glslang alone: GLSL in, SPIR-V out, no optimiser (SPIRV-Tools), no tools, no tests
  set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
  set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
  set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
  set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
  set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
  set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
  set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(pcrecomp_vulkan_headers pcrecomp_glslang)

  set(sources
    "${r}/win32hle/on_native32.c" "${r}/win32hle/d3d9.c" "${r}/win32hle/d3d9_draw.c" "${r}/win32hle/d3d9_pixels.c"
    "${r}/win32hle/d3d9_sm.c" "${r}/win32hle/d3d9_vs.c" "${r}/win32hle/d3d9_window.c" "${r}/win32hle/d3dx9.c"
    "${r}/gfx/gfx_gles.c" "${r}/gfx/gfx_vulkan.c")
  set(defs HLE_WITH_D3D9 HLE_ON_NATIVE32 GFX_NO_GLES GFX_WITH_VULKAN GFX_VULKAN_WIN32)
  if(EXISTS "${r}/gfx/gfx_d3d12.c")
    list(APPEND sources "${r}/gfx/gfx_d3d12.c")
    list(APPEND defs GFX_WITH_D3D12)
    target_link_libraries(${target} PRIVATE d3d12 dxgi dxguid)
  endif()
  target_sources(${target} PRIVATE ${sources})
  # The front end's own includes and switches stay with its files: win32hle's
  # headers are not the host's.
  set_source_files_properties(${sources} PROPERTIES
    INCLUDE_DIRECTORIES "${r}/win32hle;${r}/gfx;${r}/recomp32"
    COMPILE_DEFINITIONS "${defs}"
    COMPILE_OPTIONS "/W3;/wd4244;/wd4267;/wd4018;/wd4146;/wd4996")
  # (HLE_WITH_D3D9 stays with those files: a game's own code may take it to mean a win32hle host. Its D3DX
  # functions, hle_d3dx_matrix_multiply and the rest, are there to call all the same.)
  target_link_libraries(${target} PRIVATE glslang glslang-default-resource-limits Vulkan::Headers)
endfunction()
