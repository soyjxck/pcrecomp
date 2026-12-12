# runtime/gfx: one drawing interface, a backend per graphics API

A lifted game's Direct3D is answered by our own code. `gfx` is what that code
draws through: an interface (`runtime/gfx/gfx.h`) with a backend per host API
behind it. The guest's API lives in a **front end** (win32hle's Direct3D 9:
`d3d9.c` + `d3d9_draw.c`; Direct3D 10/11: `d3d11.c` + `dxgi.c` +
`d3d11_draw.c`, docs/D3D11.md; the DirectX 3-6 triangles of `d3d.c` /
`gpu3d` are to follow); the host's API lives in a **backend** (`gfx_gles.c`,
OpenGL ES 3, `gfx_vulkan.c` and `gfx_d3d12.c`; Metal next). A front end
never calls a graphics API, and a backend knows nothing of Direct3D.

| File | What |
|---|---|
| `gfx.h` | the interface: handles, formats, descriptions, `gfx_backend` |
| `gfx_gles.c` | OpenGL ES 3 (Linux, the Switch; EGL or SDL2); ES 3.1 and 3.2's parts where the context has them |
| `gfx_vulkan.c` | Vulkan 1.3 with push descriptors (`GFX_WITH_VULKAN`; SDL2's Vulkan window or the host's, glslang for SPIR-V) |
| `gfx_d3d12.c` | Direct3D 12, feature level 11.0 (`GFX_WITH_D3D12`, Windows; Direct3D 9's layout only so far) |

A host picks one with `hle_d3d9_renderer` (`gles`, `vulkan`, `d3d12`) or
`hle_d3d11_renderer` (`gles`, `vulkan`), or the `HLE_D3D9_RENDERER` /
`HLE_D3D11_RENDERER` environment variables; one that does not open gives way
to OpenGL ES. A build without OpenGL ES (`GFX_NO_GLES`: a Windows host on
`runtime/native32`, the PS5) takes Vulkan by default, and also for a name it
has no backend for; when the one asked for does not open it tries the other of
Vulkan and Direct3D 12, where it has both. Direct3D 11 takes Vulkan first
where the build has it: it needs more than OpenGL ES 3.0 has. Direct3D 12
draws Direct3D 9 only so far.

### Vulkan

Dynamic rendering (no render pass objects) and the primitive topology as
dynamic state, so a pipeline is its description and the target formats.
Direct3D 9's resources are one fixed layout, pushed per draw (set 0: binding
0 the vertex constants, 1 the pixel constants, 2..21 the textures); a
Direct3D 10/11 pipeline has a layout of its own (a push descriptor set of
what its shaders name). Two frames in flight, each with a command buffer, a
fence and rings of mapped memory for vertices, indices, constants and pixels
on their way into textures; a ring that fills goes on in another buffer, so a
frame is never submitted half way for want of room. Static buffers and
textures are filled by copies on the GPU's timeline; image layouts are
tracked per texture (a target of several levels or layers, and an image,
stays in GENERAL, so one part is drawn into while another is read); what is
destroyed is freed when its frame has finished. A read-back submits and
waits, as Direct3D 9's own did. Present is a scaled copy into the swapchain
image (letterboxed). Every resource a program names gets something of its
kind behind it: Direct3D 9's slots a black 2D, cube or volume texture (the
kinds read from the shader's `sampler2D` / `samplerCube` / `sampler3D u_tN`
declarations), Direct3D 11's bindings zeros of the shader's view type and
class (float, depth, int, uint) or of a texel buffer.

The window is SDL's, or the host's own: a Windows host on `runtime/native32`
(`GFX_VULKAN_WIN32`, win32hle's `on_native32.c`) hands over the game's HWND in
`gfx_open_desc.window`, and the backend makes a Win32 surface on it, loads
`vulkan-1.dll` from the system folder (every Vulkan driver installs the
loader, 32-bit and 64-bit) and follows the window's size at each present.
There is no SDL in such a build.

### Direct3D 12

For a Windows host on `runtime/native32` (`cmake/pcrecomp_d3d9_native32.cmake`
builds it beside Vulkan), drawing into the game's own HWND. Shaders are the
GLSL 4.50 Vulkan takes: glslang makes SPIR-V, SPIRV-Cross (its C API, fetched
and built with the target) makes HLSL 5.1, and the `d3dcompiler_47.dll` in
the system folder makes DXBC. FXC is slow and a game makes its fixed-function
programs as it goes, so the DXBC is kept by a hash of the HLSL, in memory and
in `gfx_open_desc.cache_dir` (a file each, written under another name and then
renamed). One root signature for Direct3D 9's layout: the two constant blocks
as root CBVs (b0, b1) by their address in the frame's ring, a table of twenty
SRVs (t0..t19) and one of twenty samplers (s0..s19), seen by every stage.
Each texture keeps an SRV in a CPU heap, copied into the frame's part of the
shader-visible heap when a draw's textures changed; each different sampler is
made once, and sets of twenty are kept in the shader-visible sampler heap
(2048 at most) and written again only once the GPU has finished with them.

Two frames in flight as Vulkan's, with the same rings and the same release of
what is destroyed; ring buffers a burst chained on (a load's textures) are
given back once frames need two again, for a 32-bit process's address space.
Resource states are tracked per subresource and barriers wait in a batch
until the next command (a second one for the same part is folded into the
first). Depth formats are typeless so they can be read; a texture that is
also the depth target being drawn into reads black, as a colour target does.
Triangle fans become lists at the draw. Blits, mip levels and present draw a
quad with the backend's own shaders; present is a flip-model swapchain
(letterboxed, resized as the window is, tearing allowed without vertical
sync). Occlusion queries are exact, counted in segments across submissions.
`GFX_D3D12_DEBUG=1` turns the debug layer on (Windows' Graphics Tools, the
32-bit ones for a 32-bit host) and prints its messages after each submission.
Direct3D 10/11's layouts, compute and storage are not there yet (the caps
say so); Direct3D 9's UBYTE4, SHORT2 and SHORT4 inputs, which DXGI has no
float form of, are read as integers.

### OpenGL ES

ES 3.0 is enough for Direct3D 9. The backend asks for the highest context
there is (3.2, then 3.1, then 3.0) and loads what 3.1 and 3.2 add at run time:
compute and storage (3.1), geometry shaders, texture buffers, each target's
blend and mask (3.2 or the `*_draw_buffers_indexed` extensions), copies
between textures. Extensions it takes where they are: texture views,
`EXT_depth_clamp`, `EXT_polygon_offset_clamp`, `NV_polygon_mode`, border
clamping, BPTC and sRGB S3TC. Caps say what the context it got does.

## The model

The split follows Dolphin's VideoCommon and ps3recomp's draw engine: by what
things are for, not a wrapper over one API's calls.

- **Textures**: sampled pictures (2D, cube, 3D, 2D arrays and cube arrays),
  render targets, depth buffers, images (written by shaders). Pictures are
  stored top row first; an upload names the level and the layer (a cube's
  face, an array's layer, a 3D texture's slice). 45 formats: eight and four
  bits a channel (RGBA and BGRA, sRGB forms, signed), BC1 to BC7 (and sRGB),
  half and single floats in one, two or four channels, 11:11:10 float,
  10:10:10:2, sixteen-bit normalised, R8, RG8, integer formats of 8, 16 and
  32 bits, and depth of 16, 24+8 and 32-bit float (+8). `caps.sampled` and
  `caps.target` say which a backend samples and draws into. A sampled
  texture may read through a swizzle (luminance as R, R, R, 1; a channel a
  format lacks as 1).
- **Views**: a texture seen as a type, a format of the same size, a range of
  levels and layers (what Direct3D 11's SRVs, UAVs and targets are); or a
  buffer's texels of a format (`GFX_VIEW_BUFFER`, Direct3D 11's typed
  buffers). Targets can be views: a level and a layer each.
- **Buffers**: static buffers with the uses asked of them (vertices,
  indices, constants, storage, texels: one Direct3D 11 buffer may be several),
  and a **stream** for what a draw brings with it (`stream()` copies into a
  ring and says where: vertices, indices, constants).
- **Shaders** and **pipelines**: vertex, fragment, geometry and compute
  shaders. A pipeline is the shaders, the vertex layout (formats float, half,
  normalised and integer: read as integers into an ivec or uvec input) and
  what a pipeline API bakes in: cull, fill, depth (test, write, function,
  clamping, bias), stencil, blend (one for all targets or each target's own),
  a write mask per target, the formats of up to four colour targets and the
  depth target. Its description is compared as bytes.
- **Layouts**: what a program names (constant buffers, texture and sampler
  pairs, storage buffers, images, texel buffers), each at a binding number
  the backend gives every stage and kind (`caps.binding_base`); bound per
  draw or dispatch with `bind_uniform`, `bind_sampled`, `bind_storage`,
  `bind_image`. Layout 0 is Direct3D 9's fixed one.
- **Dynamic state**: targets (up to four colour targets and a depth target,
  as textures or views), viewport, scissor, blend colour, stencil reference.
- **Constants** (layout 0): one block of vec4s per stage, each with a
  version; a backend sends a program a block it does not already have.
- **Samplers**: filters, wrap modes, anisotropy, comparison (shadow maps),
  a level range, a level bias, a border of clear, black or white.
- **Draws**, **dispatches**, **clears**, **blits** (a scaled copy), copies
  between textures and between buffers, mip levels made from the first,
  **read-backs** (of a target's pixels, of any level and layer as it is kept,
  of a buffer), **present**.
- **Occlusion queries**: the samples that pass in the draws between begin
  and end, one counting at a time; read when in, or flushed and waited for.
  `caps.query_exact` says whether a count is samples (Vulkan with
  `occlusionQueryPrecise`, Direct3D 12) or only zero or not (OpenGL ES 3.0's
  `ANY_SAMPLES_PASSED_CONSERVATIVE`). Vulkan counts a query that runs across
  a change of targets in segments, one per render pass instance.

Handles are small integers owned by the backend, 0 meaning none. One device per
process. Calls come from any guest thread, one at a time (the machine lock): a
backend whose context belongs to a thread (GL) hands it over itself
(`leave`). Destroying something queued work still uses is safe.

## Conventions

- Clip space is Direct3D's (y up, z 0..1). A backend says how its own differs:
  `caps.flip_y` (clip-space -1 is the first stored row: GL, drawing upside down
  so rows are stored top first; Vulkan, whose y points down) and
  `caps.z_minus1` (GL's -1..1). The front end's shaders end with the fix.
- Shaders come in the language the backend names: `caps.lang` for Direct3D
  9's (GLSL ES 3.00 for GL, GLSL 4.50 for Vulkan and Direct3D 12, from the
  same generator),
  `caps.lang11` for Direct3D 10/11's (GLSL ES 3.20 or 4.50, from the DXBC
  translator; 0 where the context cannot).
- In a Direct3D 9 shader: vertex constants are `u_vc[]`, pixel constants
  `u_pc[]`, textures `u_t0` .. `u_t19` (`GFX_TEX_SLOTS`: the sixteen pixel
  samplers, then the four vertex samplers; Vulkan: set 0, bindings 0, 1 and
  2..21; Direct3D 12: b0, b1 and t0..t19 with s0..s19).
- Culling is named as the guest's screen shows the winding (`GFX_CULL_CW`),
  and so is stencil's front face (the guest's clockwise); comparisons, blend
  factors and stencil operations are in Direct3D's order.
- A pixel shader writes target N through its output of location N.
- Caps say what a backend does of what the model has: `max_targets` (four in
  each), `write_mask_each`, `blend_each`, `wireframe`, `depth_clamp`,
  `depth_bias_clamp`, `views`, `texel_buffers`, `geometry`, `compute`,
  `storage`.

## What the front ends do with it

The Direct3D 9 one, per draw: the fixed-function program for the state (or
the vertex and pixel shaders' translations between the same heads and
tails), the vertex layout, a pipeline from those and the render states
(cached by description), the dynamic state, the two constant blocks (made
again only when what they are made from changed), the textures (refilled from
guest memory when dirty; a page refilled whole with a picture sent before is
drawn with that picture; a cube's faces and a volume's slices sent whole;
AUTOGENMIPMAP levels made from the first), the vertices (streamed when the
guest rewrites them, else the backend's copy), the draw. Sixteen pixel
samplers and four vertex samplers; sRGB reads and writes in the shader; a
render-target texture's levels and a cube's faces drawn into in place
(through target views); a sampler whose texture is of another kind than it
declares reads black.

The Direct3D 11 one: docs/D3D11.md.

## Backends to come

| Backend | Hosts | Shaders |
|---|---|---|
| Metal | macOS, iOS | MSL, from the SPIR-V by SPIRV-Cross |

Still to add to the interface: multisampling (and resolves), hull and domain
stages, stream output, indirect draws from the GPU's own buffers, more than
four targets. Metal has neither geometry shaders nor stream output: those
are emulated with compute there.
