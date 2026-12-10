/*
 * gfx.h - one drawing interface for the Direct3D front ends, with a backend
 * per graphics API behind it (docs/GFX.md).
 *
 * A front end (win32hle's Direct3D 9; later Direct3D 10/11 and the DirectX
 * 3-6 triangles) knows the guest's API and turns its state into the objects
 * below. A backend knows one host API (OpenGL ES 3 now; Vulkan, Direct3D 12
 * and Metal next) and nothing about the guest. The split is by what things
 * are for, not a wrapper over one API's calls: textures (which may be drawn
 * into), buffers, pipelines (shaders, vertex layout and the fixed state of a
 * draw), the few states every API sets per draw (viewport, scissor, blend
 * colour), constants as blocks of vec4s, and draws.
 *
 * Conventions, the same for every backend:
 *   - Handles are small integers the backend owns; 0 is none.
 *   - Pictures are stored top row first, in the formats below, and clip space
 *     is Direct3D's (x right, y up, z 0..1). A backend whose API differs (GL:
 *     rows bottom first, z -1..1) says so in its caps and the front end's
 *     shaders end with the fix (gfx_caps.flip_y, .z_minus1).
 *   - One device per process. Calls may come from any thread, one at a time
 *     (the guest's machine lock): a backend whose context belongs to a thread
 *     (GL) hands it over itself (leave/enter below).
 *   - Destroying something still in use by queued work is fine: the backend
 *     defers it.
 */
#ifndef PCRECOMP_GFX_H
#define PCRECOMP_GFX_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t gfx_texture;
typedef uint32_t gfx_buffer;
typedef uint32_t gfx_shader;
typedef uint32_t gfx_pipeline;
typedef uint32_t gfx_query;
typedef uint32_t gfx_layout;
typedef uint32_t gfx_view;

/* ---- formats ----
 * Channels are named in memory order, the first in the lowest bits (as
 * Vulkan's and DXGI's are). Which a backend can sample and draw into is in
 * its caps (gfx_caps.sampled, .target: a bit per format). */
typedef enum {
    GFX_FMT_NONE = 0,
    GFX_FMT_RGBA8,          /* bytes R, G, B, A */
    GFX_FMT_RGBA4,          /* 16 bits, R in the top nibble to A in the bottom */
    GFX_FMT_D16,            /* depth */
    GFX_FMT_D24S8,          /* depth and stencil */
    GFX_FMT_BC1,            /* 4x4 blocks: DXT1 (8 bytes) */
    GFX_FMT_BC2,            /* DXT3 (16) */
    GFX_FMT_BC3,            /* DXT5 (16) */
    GFX_FMT_BC4,            /* one channel (8) */
    GFX_FMT_BC5,            /* two channels (16) */
    GFX_FMT_RGBA16F,        /* half floats */
    GFX_FMT_RG16F,
    GFX_FMT_R16F,
    GFX_FMT_RGBA32F,        /* floats */
    GFX_FMT_RG32F,
    GFX_FMT_R32F,
    GFX_FMT_RGB10A2,        /* 32 bits: R in bits 0..9, G 10..19, B 20..29, A 30..31 */
    GFX_FMT_RGBA16,         /* 16-bit unsigned normalised */
    GFX_FMT_RG16,
    GFX_FMT_R16,
    GFX_FMT_R8,
    GFX_FMT_RG8,
    GFX_FMT_D32F,           /* float depth */
    GFX_FMT_D32FS8,         /* float depth and stencil */
    /* Direct3D 10/11's besides */
    GFX_FMT_BGRA8,          /* bytes B, G, R, A */
    GFX_FMT_RGBA8_SRGB, GFX_FMT_BGRA8_SRGB,
    GFX_FMT_BC1_SRGB, GFX_FMT_BC2_SRGB, GFX_FMT_BC3_SRGB,
    GFX_FMT_BC6H,           /* unsigned half floats (16 bytes a block) */
    GFX_FMT_BC7, GFX_FMT_BC7_SRGB,
    GFX_FMT_R11G11B10F,     /* 32 bits: R in 0..10, G 11..21, B 22..31 */
    GFX_FMT_RGBA8_SNORM, GFX_FMT_RG8_SNORM,
    GFX_FMT_R8UI, GFX_FMT_RGBA8UI, GFX_FMT_R16UI, GFX_FMT_RGBA16UI,
    GFX_FMT_R32UI, GFX_FMT_RG32UI, GFX_FMT_RGBA32UI,
    GFX_FMT_R32I, GFX_FMT_RGBA32I,
    GFX_FMT_COUNT
} gfx_format;

/* A format's block: 4x4 for the compressed ones, else one pixel; its bytes. */
static inline int gfx_format_compressed(gfx_format f) {
    return (f >= GFX_FMT_BC1 && f <= GFX_FMT_BC5) || (f >= GFX_FMT_BC1_SRGB && f <= GFX_FMT_BC7_SRGB);
}
static inline int gfx_format_bytes(gfx_format f, int *block) {
    static const unsigned char bytes[GFX_FMT_COUNT] = {
        0, 4, 2, 2, 4, 8, 16, 16, 8, 16, 8, 4, 2, 16, 8, 4, 4, 8, 4, 2, 1, 2, 4, 8,
        4, 4, 4, 8, 16, 16, 16, 16, 16, 4, 4, 2, 1, 4, 2, 8, 4, 8, 16, 4, 16,
    };
    *block = gfx_format_compressed(f) ? 4 : 1;
    return (unsigned)f < GFX_FMT_COUNT ? bytes[f] : 0;
}
/* An integer format's sampler is an isampler (1) or a usampler (2). */
static inline int gfx_format_integer(gfx_format f) {
    if (f == GFX_FMT_R32I || f == GFX_FMT_RGBA32I) return 1;
    return f >= GFX_FMT_R8UI && f <= GFX_FMT_RGBA32UI ? 2 : 0;
}
static inline int gfx_format_is_depth(gfx_format f) {
    return f == GFX_FMT_D16 || f == GFX_FMT_D24S8 || f == GFX_FMT_D32F || f == GFX_FMT_D32FS8;
}
static inline int gfx_format_has_stencil(gfx_format f) { return f == GFX_FMT_D24S8 || f == GFX_FMT_D32FS8; }

/* A depth buffer (GFX_USE_DEPTH) that is GFX_USE_SAMPLED as well is a depth
 * texture: drawn into as depth, then read (a sampler that compares makes it
 * a shadow map; its swizzle can spread the depth over every channel). */
/* GFX_USE_VIEWS: views of other formats or types will be made of it (GL:
 * its storage fixed; Vulkan: its format mutable); GFX_USE_STORAGE: bound as
 * an image (a UAV). */
enum { GFX_USE_SAMPLED = 1, GFX_USE_TARGET = 2, GFX_USE_DEPTH = 4, GFX_USE_VIEWS = 8, GFX_USE_STORAGE = 16 };
enum { GFX_TEX_2D = 0, GFX_TEX_CUBE, GFX_TEX_3D };
/* What a sampled texture's channel reads, when not itself: 1 + the channel
 * (R 1, G 2, B 3, A 4), or zero (5) or one (6). Zero: itself. */
enum { GFX_SWZ_SELF = 0, GFX_SWZ_R, GFX_SWZ_G, GFX_SWZ_B, GFX_SWZ_A, GFX_SWZ_ZERO, GFX_SWZ_ONE };

typedef struct {
    int w, h, levels;
    gfx_format fmt;
    unsigned use;           /* GFX_USE_*: a target starts opaque black, a depth buffer cleared */
    int type;               /* GFX_TEX_*: a cube has six faces (layers 0..5), a 3D texture depth slices */
    int depth;              /* GFX_TEX_3D: slices of the first level */
    uint8_t swizzle[4];     /* GFX_SWZ_*, for sampling: a luminance format as R, R, R, 1, say */
    int layers;             /* an array's layers (a cube array's: six a cube); 0: one (a cube: six) */
} gfx_texture_desc;

/* ---- views: a texture seen as a type, a format of the same size, a range of levels and layers ---- */
enum { GFX_VIEW_2D = 0, GFX_VIEW_2D_ARRAY, GFX_VIEW_CUBE, GFX_VIEW_CUBE_ARRAY, GFX_VIEW_3D,
       GFX_VIEW_BUFFER };       /* a buffer's texels, of fmt (Direct3D 11's Buffer<T>, RWBuffer<T>; caps.texel_buffers) */
typedef struct {
    gfx_texture texture;
    int type;               /* GFX_VIEW_* */
    gfx_format fmt;         /* 0: the texture's */
    int first_level, levels;   /* levels 0: all from the first */
    int first_layer, layers;   /* layers 0: all from the first (a target view: one) */
    gfx_buffer buffer;      /* GFX_VIEW_BUFFER: the buffer (made with GFX_BUFUSE_TEXELS), from offset, size bytes (0: to its end) */
    size_t offset, size;
} gfx_view_desc;

/* How a texture is read: Direct3D's sampler states, decoded. */
enum { GFX_FILTER_NEAREST = 0, GFX_FILTER_LINEAR = 1 };
enum { GFX_MIP_NONE = 0, GFX_MIP_NEAREST = 1, GFX_MIP_LINEAR = 2 };
enum { GFX_WRAP_REPEAT = 0, GFX_WRAP_MIRROR, GFX_WRAP_CLAMP, GFX_WRAP_BORDER };
/* GFX_WRAP_BORDER's colour (the three every API has without an extension). */
enum { GFX_BORDER_CLEAR = 0, GFX_BORDER_BLACK, GFX_BORDER_WHITE };
typedef struct {
    uint8_t min, mag, mip;  /* GFX_FILTER_*, GFX_FILTER_*, GFX_MIP_* */
    uint8_t u, v;           /* GFX_WRAP_* */
    uint8_t aniso;          /* 1: off */
    uint8_t w;              /* GFX_WRAP_*: the third coordinate (cube and 3D) */
    uint8_t compare;        /* 0; else 1 + GFX_CMP_*: a depth texture's value compared with the lookup's reference */
    uint8_t border;         /* GFX_BORDER_* */
    uint8_t lod_limits;     /* min_lod and max_lod hold (else every level the texture has) */
    uint8_t unused[2];
    float lod_bias;         /* added to the level of detail (OpenGL ES: not done) */
    float min_lod, max_lod; /* the levels it may read, the first 0 (Direct3D 9's MAXMIPLEVEL is min_lod) */
} gfx_sampler;

/* ---- buffers ---- */
/* What stream() copies into (a ring each) and what buffer_create makes. */
typedef enum { GFX_BUF_VERTEX = 0, GFX_BUF_INDEX, GFX_BUF_UNIFORM, GFX_BUF_KINDS } gfx_buffer_kind;
/* What a buffer of buffer_create_use may be, a bit each (a Direct3D 11 buffer may be several). */
enum { GFX_BUFUSE_VERTEX = 1, GFX_BUFUSE_INDEX = 2, GFX_BUFUSE_UNIFORM = 4, GFX_BUFUSE_STORAGE = 8, GFX_BUFUSE_TEXELS = 16 };

/* ---- shaders and pipelines ---- */
typedef enum { GFX_STAGE_VERTEX = 0, GFX_STAGE_FRAGMENT, GFX_STAGE_GEOMETRY, GFX_STAGE_COMPUTE, GFX_STAGES } gfx_stage;
#define GFX_CONST_STAGES 2                  /* the stages set_constants serves: vertex and fragment (Direct3D 9's) */

/* ---- resources a program names (Direct3D 10/11: docs/D3D11.md) ----
 * A shader of that kind declares each resource at a binding number (from
 * caps.binding_base: per stage and kind, so stages never share one); a
 * layout lists them for a pipeline, which takes them by those numbers from
 * the bind_* calls before a draw or a dispatch. Layout 0 is Direct3D 9's
 * fixed one (set_constants, set_texture). */
enum { GFX_RES_UNIFORM = 1, GFX_RES_SAMPLED, GFX_RES_STORAGE, GFX_RES_IMAGE, GFX_RES_KINDS };
typedef struct {
    uint16_t binding;
    uint8_t kind;                           /* GFX_RES_* */
    uint8_t stages;                         /* 1 << gfx_stage, a bit each */
    uint8_t dim;                            /* SAMPLED, IMAGE: GFX_VIEW_*, the shader's type (a view of another type
                                             * reads as nothing bound: a stand-in of this type and class, all zeros) */
    uint8_t shadow;                         /* SAMPLED: compared */
    uint8_t integer;                        /* SAMPLED, IMAGE: 1 int, 2 uint */
    uint8_t unused;
} gfx_resource;
#define GFX_MAX_RESOURCES 160
typedef struct { int n; gfx_resource r[GFX_MAX_RESOURCES]; } gfx_layout_desc;
/* The shader language a backend takes (gfx_caps.lang). In both GLSL ones the
 * vertex constants are u_vc[], the pixel constants u_pc[] and the textures
 * u_t0..u_t19 (GFX_TEX_SLOTS: Direct3D 9's sixteen pixel samplers, then its
 * four vertex samplers); in GLSL 4.50 (Vulkan) they are set 0, bindings 0
 * and 1 (uniform blocks) and 2..21 (combined image samplers), and the
 * varyings have locations. */
#define GFX_TEX_SLOTS 20
typedef enum { GFX_LANG_GLSL_ES300 = 1, GFX_LANG_GLSL_VK450, GFX_LANG_GLSL_ES320 } gfx_lang;   /* (ES 3.20: Direct3D 10/11's on OpenGL ES) */

typedef enum {              /* a vertex attribute in memory */
    GFX_VF_FLOAT1 = 0, GFX_VF_FLOAT2, GFX_VF_FLOAT3, GFX_VF_FLOAT4,
    GFX_VF_UBYTE4N,         /* four bytes as 0..1, in memory order (a D3DCOLOR is B, G, R, A) */
    GFX_VF_UBYTE4,
    GFX_VF_SHORT2, GFX_VF_SHORT4, GFX_VF_SHORT2N, GFX_VF_SHORT4N,
    GFX_VF_USHORT2N, GFX_VF_USHORT4N,
    /* Direct3D 10/11's besides */
    GFX_VF_HALF2, GFX_VF_HALF4,
    GFX_VF_BYTE4N,          /* signed bytes as -1..1 */
    GFX_VF_UBYTE2N,
    GFX_VF_RGB10A2N,        /* 32 bits: R in bits 0..9 to A in 30..31, as 0..1 */
    /* integers, read as such: the shader's input is an ivec or a uvec (gfx_vertex_format_integer) */
    GFX_VF_UINT1, GFX_VF_UINT2, GFX_VF_UINT3, GFX_VF_UINT4,
    GFX_VF_SINT1, GFX_VF_SINT2, GFX_VF_SINT3, GFX_VF_SINT4,
    GFX_VF_UBYTE4I, GFX_VF_BYTE4I, GFX_VF_USHORT2I, GFX_VF_USHORT4I, GFX_VF_SHORT2I, GFX_VF_SHORT4I,
    GFX_VF_COUNT
} gfx_vertex_format;
static inline int gfx_vertex_format_integer(int f) { return f >= GFX_VF_UINT1 && f < GFX_VF_COUNT; }

enum { GFX_TOPO_POINTS = 0, GFX_TOPO_LINES, GFX_TOPO_TRIANGLES };
enum { GFX_PRIM_POINTS = 0, GFX_PRIM_LINES, GFX_PRIM_LINE_STRIP, GFX_PRIM_TRIANGLES, GFX_PRIM_TRIANGLE_STRIP,
       GFX_PRIM_TRIANGLE_FAN };
/* Culling, as the guest's screen shows the winding (Direct3D's D3DCULL). */
enum { GFX_CULL_NONE = 0, GFX_CULL_CW, GFX_CULL_CCW };
/* Comparisons in Direct3D's order (D3DCMP_NEVER = 1 is GFX_CMP_NEVER = 0). */
enum { GFX_CMP_NEVER = 0, GFX_CMP_LESS, GFX_CMP_EQUAL, GFX_CMP_LEQUAL, GFX_CMP_GREATER, GFX_CMP_NOTEQUAL,
       GFX_CMP_GEQUAL, GFX_CMP_ALWAYS };
enum {                      /* blend factors */
    GFX_BLEND_ZERO = 0, GFX_BLEND_ONE, GFX_BLEND_SRC_COLOR, GFX_BLEND_INV_SRC_COLOR, GFX_BLEND_SRC_ALPHA,
    GFX_BLEND_INV_SRC_ALPHA, GFX_BLEND_DST_ALPHA, GFX_BLEND_INV_DST_ALPHA, GFX_BLEND_DST_COLOR,
    GFX_BLEND_INV_DST_COLOR, GFX_BLEND_SRC_ALPHA_SAT, GFX_BLEND_CONSTANT, GFX_BLEND_INV_CONSTANT
};
enum { GFX_BLENDOP_ADD = 0, GFX_BLENDOP_SUBTRACT, GFX_BLENDOP_REV_SUBTRACT, GFX_BLENDOP_MIN, GFX_BLENDOP_MAX };
/* Stencil operations in Direct3D's order (D3DSTENCILOP_KEEP = 1 is 0), which is Vulkan's. */
enum { GFX_STENCIL_KEEP = 0, GFX_STENCIL_ZERO, GFX_STENCIL_REPLACE, GFX_STENCIL_INCR_SAT, GFX_STENCIL_DECR_SAT,
       GFX_STENCIL_INVERT, GFX_STENCIL_INCR, GFX_STENCIL_DECR };
typedef struct { uint8_t fail, zfail, pass, func; } gfx_stencil_face;   /* func: GFX_CMP_* */
#define GFX_MAX_TARGETS 4

#define GFX_MAX_ATTRIBS 16
#define GFX_MAX_STREAMS 16
/* An attribute: the shader input it fills, its format, the vertex stream it
 * is read from and where in that stream's element. */
typedef struct { uint8_t location, format, stream, unused; uint16_t offset; } gfx_attrib;

/* Everything a draw fixes that pipeline APIs bake in. Compared as bytes:
 * clear it before filling it. */
typedef struct {
    gfx_shader vs, fs;
    gfx_shader gs;                          /* a geometry shader, or 0 */
    gfx_layout layout;                      /* what the shaders name (0: Direct3D 9's) */
    uint16_t stride[GFX_MAX_STREAMS];       /* each stream's element size (0: one element for all) */
    uint16_t per_instance;                  /* streams that advance an element per instance, not per vertex */
    uint8_t nattribs;
    uint8_t topology;                       /* GFX_TOPO_*: the class; the draw names the primitive */
    gfx_attrib attrib[GFX_MAX_ATTRIBS];
    uint8_t cull;                           /* GFX_CULL_* */
    uint8_t depth_test, depth_write, depth_func;
    uint8_t blend, src, dst, op, src_a, dst_a, op_a;
    uint8_t stencil;                        /* the stencil test on; the reference is dynamic */
    gfx_stencil_face front, back;           /* front: what the guest's screen shows clockwise (Direct3D's) */
    uint8_t stencil_read, stencil_write;    /* masks */
    uint8_t ntargets;                       /* colour targets drawn into, 1..GFX_MAX_TARGETS */
    uint8_t write_mask[GFX_MAX_TARGETS];    /* each target's: 1 R, 2 G, 4 B, 8 A */
    uint8_t color_fmt[GFX_MAX_TARGETS];     /* what it draws into (GFX_FMT_*) */
    uint8_t depth_fmt;                      /* GFX_FMT_*; NONE: no depth */
    /* Direct3D 10/11's besides (zero: as Direct3D 9 draws) */
    uint8_t fill;                           /* 1: the edges alone (caps.wireframe) */
    uint8_t depth_clamp;                    /* depth clamped, not clipped (Direct3D 11's DepthClipEnable off; caps.depth_clamp) */
    uint8_t blend_each;                     /* targets 1.. blend as more[] says, not as target 0 (caps.blend_each) */
    uint8_t alpha_to_coverage;              /* (once there is multisampling) */
    struct { uint8_t blend, src, dst, op, src_a, dst_a, op_a, unused; } more[GFX_MAX_TARGETS - 1];
    float depth_bias;                       /* added to depth, in the depth format's smallest steps */
    float depth_bias_slope;                 /* times the primitive's greatest depth slope */
    float depth_bias_clamp;                 /* the most it adds, as depth (0: no limit; caps.depth_bias_clamp) */
} gfx_pipeline_desc;

/* ---- draws ---- */
typedef struct {
    uint8_t prim;                           /* GFX_PRIM_* */
    uint8_t index_size;                     /* 0: not indexed; 2 or 4 */
    gfx_buffer vb[GFX_MAX_STREAMS];         /* each stream the pipeline reads */
    size_t vb_offset[GFX_MAX_STREAMS];      /* where its element 0 is */
    gfx_buffer ib;
    size_t ib_offset;                       /* where the first index is */
    int first;                              /* the first vertex, not indexed */
    int count;                              /* vertices, or indices */
    int instances;                          /* 0 or 1: one */
} gfx_draw_desc;

enum { GFX_CLEAR_COLOR = 1, GFX_CLEAR_DEPTH = 2, GFX_CLEAR_STENCIL = 4 };

/* ---- the device ---- */
typedef struct {
    const char *title;
    int w, h;
    int headless;                           /* no window: draw offscreen (test runs) */
    int stream;                             /* stream per-draw data through one ring (else a buffer each) */
    int read_quarter;                       /* GL under an emulator that reads back a quarter of each row */
    void *window;                           /* a window of the host's own to draw into (an HWND on Windows); NULL: the backend
                                             * makes one (SDL) */
    const char *cache_dir;                  /* a folder the backend may keep compiled shaders in between runs (NULL: none) */
} gfx_open_desc;

typedef struct {
    const char *name;                       /* "OpenGL ES 3", ... */
    gfx_lang lang;
    int flip_y;                             /* clip-space y must be negated (rows are stored bottom first) */
    int z_minus1;                           /* clip-space z runs -1..1 */
    int max_texture;
    int rgba4;                              /* GFX_FMT_RGBA4 is kept as such (else as RGBA8) */
    int max_targets;                        /* colour targets a draw may write, up to GFX_MAX_TARGETS */
    int write_mask_each;                    /* each target keeps its own write mask (else the first one's is all's) */
    int queries;                            /* occlusion queries work (else query_create gives 0) */
    uint64_t sampled, target;               /* the formats it can sample and draw into, a bit each (1 << GFX_FMT_*) */
    int views;                              /* views of another format or type are made (else: the texture itself) */
    /* Direct3D 10/11: what the backend does, and where each stage's resources
     * of each kind begin (binding_base[stage][GFX_RES_* - 1]) */
    int geometry, compute, storage;         /* geometry shaders; compute and storage (buffers, images) */
    int uniform_align;                      /* a uniform buffer range's offset must be a multiple of this */
    gfx_lang lang11;                        /* the language of those shaders (Vulkan: 4.50; ES: 3.20 or 3.10) */
    uint16_t binding_base[GFX_STAGES][GFX_RES_KINDS - 1];
    int query_exact;                        /* they count samples (else any nonzero count only means some passed) */
    int wireframe, depth_clamp, blend_each, depth_bias_clamp;   /* gfx_pipeline_desc's of those names are done */
    int texel_buffers;                      /* views of buffers' texels (GFX_VIEW_BUFFER) */
} gfx_caps;

typedef struct gfx_backend {
    int  (*open)(const gfx_open_desc *d);               /* the window too, unless headless: 0 if it worked */
    void (*caps)(gfx_caps *c);
    void *(*window)(void);                              /* the SDL_Window it made, or NULL (none, or the host's own) */
    void (*drawable_size)(int *w, int *h);              /* the window's pixels */

    gfx_texture (*texture_create)(const gfx_texture_desc *d);
    /* layer: a cube's face (0..5), a 3D texture's slice of that level, else 0. In the
     * texture's format; a compressed one's x, y, w and h are pixels, on block edges but
     * at the texture's own edges, and row_bytes a row of blocks' */
    void (*texture_upload)(gfx_texture t, int level, int layer, int x, int y, int w, int h, const void *px, int row_bytes);
    int  (*texture_read)(gfx_texture t, int x, int y, int w, int h, uint8_t *rgba);   /* an RGBA8 target's pixels (-1 else) */
    void (*texture_destroy)(gfx_texture t);

    gfx_buffer (*buffer_create)(gfx_buffer_kind k, size_t size, const void *data);
    void (*buffer_update)(gfx_buffer b, size_t offset, size_t size, const void *data);
    void (*buffer_destroy)(gfx_buffer b);
    /* Data for one draw: copied into a ring; where it went. */
    void (*stream)(gfx_buffer_kind k, const void *data, size_t size, size_t align, gfx_buffer *b, size_t *offset);

    gfx_shader (*shader_create)(gfx_stage st, const char *source);  /* in caps.lang; 0 if it did not compile */
    void (*shader_destroy)(gfx_shader s);
    gfx_pipeline (*pipeline_create)(const gfx_pipeline_desc *d);   /* 0 if the shaders do not link */
    void (*pipeline_destroy)(gfx_pipeline p);

    void (*set_targets)(const gfx_texture *color, int n, gfx_texture depth);   /* n colour targets (0: none) */
    void (*set_stencil_ref)(unsigned ref);
    void (*set_viewport)(int x, int y, int w, int h, float zmin, float zmax);
    void (*set_scissor)(int on, int x, int y, int w, int h);
    void (*set_blend_color)(const float rgba[4]);
    void (*set_pipeline)(gfx_pipeline p);
    /* A stage's constant block (vec4s): copied; sent to the pipeline's program
     * before its next draw unless that program already has this version. */
    void (*set_constants)(gfx_stage st, const float *vec4s, int count, uint32_t version);
    void (*set_texture)(int slot, gfx_texture t, const gfx_sampler *s);
    void (*draw)(const gfx_draw_desc *d);
    void (*clear)(unsigned flags, const float rgba[4], float z, unsigned stencil, int x, int y, int w, int h);
    /* Copy a rectangle, scaled: from and to are left, top, right, bottom. */
    void (*blit)(gfx_texture from, const int *fr, gfx_texture to, const int *tr, int linear);
    /* Show a target in the window, as large as fits, its shape kept. */
    void (*present)(gfx_texture t, int w, int h, int vsync);

    /* Occlusion queries: the samples that pass the depth and stencil tests in
     * the draws between begin and end. One is counting at a time (begin ends
     * another's count). The result: 1 with the count once it is in, 0 while it
     * is not (flush: send the work now and wait for it). */
    gfx_query (*query_create)(void);
    void (*query_begin)(gfx_query q);
    void (*query_end)(gfx_query q);
    int  (*query_result)(gfx_query q, uint64_t *samples, int flush);
    void (*query_destroy)(gfx_query q);

    /* Threads: this one stops drawing for now (waiting: it is about to block). */
    void (*leave)(int waiting);
    const char *(*last_error)(void);

    /* ---- Direct3D 10/11's resource model (docs/D3D11.md) ---- */
    gfx_buffer (*buffer_create_use)(unsigned use, size_t size, const void *data);     /* GFX_BUFUSE_* */
    gfx_layout (*layout_create)(const gfx_layout_desc *d);                           /* one per content */
    gfx_view (*view_create)(const gfx_view_desc *d);                      /* what SRVs, UAVs and targets bind */
    void (*view_destroy)(gfx_view v);
    void (*bind_uniform)(int binding, gfx_buffer b, size_t offset, size_t size);
    void (*bind_sampled)(int binding, gfx_view v, const gfx_sampler *s);
    void (*bind_storage)(int binding, gfx_buffer b, size_t offset, size_t size);
    void (*bind_image)(int binding, gfx_view v);
    gfx_pipeline (*compute_create)(gfx_shader cs, gfx_layout layout);
    void (*dispatch)(gfx_pipeline p, uint32_t x, uint32_t y, uint32_t z);   /* then every write it made is seen */
    /* Targets as views: each a level and a layer of a texture (a depth view: 0 none). */
    void (*set_target_views)(const gfx_view *color, int n, gfx_view depth);
    /* A box of texels as they are, between textures of formats of one size (CopySubresourceRegion). */
    void (*texture_copy)(gfx_texture from, int level, int layer, int x, int y, gfx_texture to, int tlevel, int tlayer,
                         int tx, int ty, int w, int h);
    /* Bytes between buffers, as they are on the GPU (CopyResource of buffers). */
    void (*buffer_copy)(gfx_buffer from, size_t from_offset, gfx_buffer to, size_t to_offset, size_t size);
    /* Each level of a texture made from the one before, filtered (GenerateMips). */
    void (*generate_mips)(gfx_texture t);
    /* What the GPU drew or wrote, read back as it is stored (both wait for the GPU): a box of a
     * level's layer (a 3D texture's slice) in rows of row_bytes (a compressed format's: rows of
     * blocks; a depth texture's: its depth); a buffer's bytes. -1 where this backend cannot. */
    int  (*texture_read_raw)(gfx_texture t, int level, int layer, int x, int y, int w, int h, void *out, int row_bytes);
    int  (*buffer_read)(gfx_buffer b, size_t offset, size_t size, void *out);
    /* Every texel of a view's levels and layers set to these four words (float bits for a
     * float format, else integers): Direct3D 11's ClearUnorderedAccessView*. */
    void (*clear_image)(gfx_view v, const uint32_t bits[4]);
    /* A buffer's bytes from offset, size of them (a multiple of four), set to a word. */
    void (*fill_buffer)(gfx_buffer b, size_t offset, size_t size, uint32_t word);
} gfx_backend;

extern const gfx_backend gfx_gles;                     /* gfx_gles.c */
extern const gfx_backend gfx_vulkan;                   /* gfx_vulkan.c (GFX_WITH_VULKAN) */
extern const gfx_backend gfx_d3d12;                    /* gfx_d3d12.c (GFX_WITH_D3D12, Windows) */

/* The host's yield, for a backend that must wait for a context's owner to
 * let go (win32hle sets it to hle_yield). */
extern void (*gfx_yield)(void);

#ifdef __cplusplus
}
#endif
#endif /* PCRECOMP_GFX_H */
