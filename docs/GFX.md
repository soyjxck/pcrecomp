# runtime/gfx: one drawing interface, a backend per graphics API

A lifted game's Direct3D is answered by our own code. `gfx` is what that code
draws through: a small interface (`runtime/gfx/gfx.h`) with a backend per host
API behind it. The guest's API lives in a **front end** (win32hle's Direct3D 9
today: `d3d9.c` + `d3d9_draw.c`; Direct3D 10/11 and the DirectX 3-6 triangles
of `d3d.c` / `gpu3d` are to follow); the host's API lives in a **backend**
(`gfx_gles.c`, OpenGL ES 3, and `gfx_vulkan.c`; Direct3D 12 and Metal next). A front
end never calls a graphics API, and a backend knows nothing of Direct3D.

| File | What |
|---|---|
| `gfx.h` | the interface: handles, formats, descriptions, `gfx_backend` |
| `gfx_gles.c` | OpenGL ES 3 (Linux, the Switch; EGL or SDL2) |
| `gfx_vulkan.c` | Vulkan 1.3 with push descriptors (`GFX_WITH_VULKAN`; SDL2's Vulkan window, glslang for SPIR-V) |

A host picks one with `hle_d3d9_renderer` (`gles`, `vulkan`) or the
`HLE_D3D9_RENDERER` environment variable; one that does not open gives way to
OpenGL ES.

### Vulkan

Dynamic rendering (no render pass objects) and the primitive topology as
dynamic state, so a pipeline is its description and the target formats; one
resource layout for every pipeline, pushed per draw (set 0: binding 0 the
vertex constants, 1 the pixel constants, 2..9 the textures). Two frames in
flight, each with a command buffer, a fence and rings of mapped memory for
vertices, indices, constants and pixels on their way into textures; a ring
that fills goes on in another buffer, so a frame is never submitted half way
for want of room. Static buffers and textures are filled by copies on the
GPU's timeline; image layouts are tracked per texture; what is destroyed is
freed when its frame has finished. A read-back submits and waits, as Direct3D
9's own did. Present is a scaled copy into the swapchain image (letterboxed).
Every texture slot a program declares gets a picture of its kind (a black 2D,
cube or volume texture when the draw gives it nothing, another kind, or a
target being drawn into): the backend reads the kinds from the shader's
`sampler2D` / `samplerCube` / `sampler3D u_tN` declarations. A write mask per
target where the device has `independentBlend`.

## The model

The split follows Dolphin's VideoCommon and ps3recomp's draw engine: by what
things are for, not a wrapper over one API's calls.

- **Textures**: sampled pictures (2D, cube, 3D), render targets, depth
  buffers. Pictures are stored top row first; an upload names the level and
  the layer (a cube's face, a 3D texture's slice). Formats: eight and four
  bits a channel, BC1 to BC5 (DXT1 to 5, ATI1/2), half and single floats in
  one, two or four channels, 10:10:10:2, sixteen-bit normalised, R8, RG8,
  and depth of 16, 24+8 and 32-bit float (+8); `caps.sampled` and
  `caps.target` say which a backend samples and draws into. A sampled
  texture may read through a swizzle (luminance as R, R, R, 1; Direct3D 9's
  1 for the channels a format lacks).
- **Buffers**: static vertex and index buffers, and a **stream** for what a
  draw brings with it (`stream()` copies into a ring and says where).
- **Shaders** and **pipelines**: a pipeline is the shaders, the vertex layout
  and the state a pipeline API bakes in (cull, depth, stencil, blend, a write
  mask per target, the formats of up to four colour targets and the depth
  target). Its description is compared as bytes.
- **Dynamic state**: targets (up to four colour targets and a depth target),
  viewport, scissor, blend colour, stencil reference.
- **Constants**: one block of vec4s per stage, each with a version; a backend
  sends a program a block it does not already have.
- **Textures and samplers** per slot, **draws**, **clears**, **blits** (a
  scaled copy), **read-backs**, **present**.
- **Occlusion queries**: the samples that pass in the draws between begin
  and end, one counting at a time; read when in, or flushed and waited for.
  `caps.query_exact` says whether a count is samples (Vulkan with
  `occlusionQueryPrecise`) or only zero or not (OpenGL ES 3.0's
  `ANY_SAMPLES_PASSED_CONSERVATIVE`; the Direct3D 9 front end then says the
  viewport's pixels passed). Vulkan counts a query that runs across a change
  of targets in segments, one per render pass instance, summed when read.

Handles are small integers owned by the backend, 0 meaning none. One device per
process. Calls come from any guest thread, one at a time (the machine lock): a
backend whose context belongs to a thread (GL) hands it over itself
(`leave`). Destroying something queued work still uses is safe.

## Conventions

- Clip space is Direct3D's (y up, z 0..1). A backend says how its own differs:
  `caps.flip_y` (clip-space -1 is the first stored row: GL, drawing upside down
  so rows are stored top first; Vulkan, whose y points down) and
  `caps.z_minus1` (GL's -1..1). The front end's shaders end with the fix.
- Shaders come in the language the backend names (`caps.lang`). The front end
  writes them for it; the Direct3D 9 one writes GLSL ES 3.00 for GL and GLSL
  4.50 for Vulkan from the same generator.
- In a shader: vertex constants are `u_vc[]`, pixel constants `u_pc[]`,
  textures `u_t0` .. `u_t7` (Vulkan: set 0, bindings 0, 1 and 2..9).
- Culling is named as the guest's screen shows the winding (`GFX_CULL_CW`),
  and so is stencil's front face (the guest's clockwise); comparisons, blend
  factors and stencil operations are in Direct3D's order.
- A pixel shader writes target N through its output of location N.
- `caps.max_targets` says how many targets a draw may write (four in both
  backends), `caps.write_mask_each` whether each keeps its own write mask
  (OpenGL ES 3.0 has one for all).

## What a front end does with it

The Direct3D 9 one, per draw: the fixed-function program for the state (or
the vertex shader's translation between the same head and tail), the vertex
layout, a pipeline from those and the render states (cached by description),
the dynamic state, the two constant blocks (made again only when what they are
made from changed), the textures (refilled from guest memory when dirty; a page
refilled whole with a picture sent before is drawn with that picture; a cube's
faces and a volume's slices sent whole), the vertices (streamed when the guest
rewrites them, else the backend's copy), the draw. A pixel shader's sampler
whose texture is of another kind than it declares reads black, as does a cube
texture drawn into (each face is then a target of its own).

## Backends to come

| Backend | Hosts | Shaders |
|---|---|---|
| Vulkan | Linux, Windows, Android; macOS through MoltenVK | GLSL 4.50 through glslang (a library: Debian's glslang-dev, the Vulkan SDK) |
| Direct3D 12 | Windows | HLSL, from the SPIR-V by SPIRV-Cross, compiled by DXC |
| Metal | macOS, iOS | MSL, from the SPIR-V by SPIRV-Cross |

Direct3D 10/11 front ends add to the interface what they need (eight targets,
texture views and arrays, compute and writable buffers, geometry and
tessellation stages, stream output, queries, instanced and indirect draws); a
backend that cannot do one says so in its caps. Metal has neither geometry
shaders nor stream output: those are emulated with compute there.
