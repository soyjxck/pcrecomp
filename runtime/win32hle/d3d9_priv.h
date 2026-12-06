/*
 * d3d9_priv.h — what the two halves of the Direct3D 9 layer share.
 *
 * d3d9.c is Direct3D as the guest sees it: the COM objects, the device's
 * state, pixels and vertices kept in guest memory. It draws nothing itself.
 * d3d9_draw.c draws that state through a gfx backend (runtime/gfx: OpenGL
 * ES 3 now), and d3d9_window.c is the window's input. Everything a backend
 * owns is made late, when a draw first needs it, so the guest may create and
 * fill resources from any thread while one thread draws.
 */
#ifndef D3D9_PRIV_H
#define D3D9_PRIV_H

#include <stddef.h>
#include <stdint.h>
#include "win32hle.h"
#include "d3d9_vs.h"
#include "d3d9_sm.h"
#include "gfx.h"

#define D3D_OK                 0u
#define D3DERR_INVALIDCALL     0x8876086Cu
#define D3DERR_NOTAVAILABLE    0x8876086Au
#define D3DERR_OUTOFVIDEOMEMORY 0x8876017Cu
#define E_FAIL_                0x80004005u
#define E_NOINTERFACE_         0x80004002u

enum {                          /* D3DFORMAT */
    D3DFMT_UNKNOWN = 0, D3DFMT_R8G8B8 = 20, D3DFMT_A8R8G8B8 = 21, D3DFMT_X8R8G8B8 = 22, D3DFMT_R5G6B5 = 23,
    D3DFMT_X1R5G5B5 = 24, D3DFMT_A1R5G5B5 = 25, D3DFMT_A4R4G4B4 = 26, D3DFMT_A8 = 28, D3DFMT_X4R4G4B4 = 30,
    D3DFMT_A8B8G8R8 = 32, D3DFMT_X8B8G8R8 = 33, D3DFMT_L8 = 50, D3DFMT_A8L8 = 51, D3DFMT_D16_LOCKABLE = 70,
    D3DFMT_D32 = 71, D3DFMT_D24S8 = 75, D3DFMT_D24X8 = 77, D3DFMT_D16 = 80, D3DFMT_VERTEXDATA = 100,
    D3DFMT_INDEX16 = 101, D3DFMT_INDEX32 = 102,
    D3DFMT_A2B10G10R10 = 31, D3DFMT_G16R16 = 34, D3DFMT_A2R10G10B10 = 35, D3DFMT_A16B16G16R16 = 36, D3DFMT_L16 = 81,
    D3DFMT_D32F_LOCKABLE = 82, D3DFMT_R16F = 111, D3DFMT_G16R16F = 112, D3DFMT_A16B16G16R16F = 113, D3DFMT_R32F = 114,
    D3DFMT_G32R32F = 115, D3DFMT_A32B32G32R32F = 116,
    /* four-character codes: block compressed, 4x4 pixels a block */
    D3DFMT_DXT1 = 0x31545844, D3DFMT_DXT2 = 0x32545844, D3DFMT_DXT3 = 0x33545844, D3DFMT_DXT4 = 0x34545844,
    D3DFMT_DXT5 = 0x35545844, D3DFMT_ATI1 = 0x31495441, D3DFMT_ATI2 = 0x32495441,
    /* depth textures read as they are (the vendors' four-character codes) */
    D3DFMT_INTZ = 0x5A544E49, D3DFMT_DF24 = 0x34324644, D3DFMT_DF16 = 0x36314644,
    /* a render target of no colour: depth alone is drawn (shadow maps) */
    D3DFMT_NULL = 0x4C4C554E
};
/* A depth format a texture may have (D3DUSAGE_DEPTHSTENCIL); compared: a shadow map read through a comparison. */
static inline int d3d9_depth_texture_fmt(int fmt) {
    return fmt == D3DFMT_D16 || fmt == D3DFMT_D24S8 || fmt == D3DFMT_D24X8 || fmt == D3DFMT_D32 || fmt == D3DFMT_INTZ ||
           fmt == D3DFMT_DF24 || fmt == D3DFMT_DF16;
}
static inline int d3d9_depth_compared(int fmt) { return fmt == D3DFMT_D16 || fmt == D3DFMT_D24S8 || fmt == D3DFMT_D24X8 || fmt == D3DFMT_D32; }
enum { D3DPOOL_DEFAULT = 0, D3DPOOL_MANAGED = 1, D3DPOOL_SYSTEMMEM = 2, D3DPOOL_SCRATCH = 3 };
/* Samplers: 0..15 the pixel stage's (and the fixed-function stages' 0..7),
 * 16..19 the vertex stage's (D3DVERTEXTEXTURESAMPLER0..3, stages 257..260). */
#define D3D9_SAMPLERS 20
#define D3D9_VERTEX_SAMPLER0 16
static inline int d3d9_sampler_slot(uint32_t stage) {
    return stage < 16 ? (int)stage : stage >= 257 && stage <= 260 ? (int)(stage - 257 + D3D9_VERTEX_SAMPLER0) : -1;
}
enum { D3DUSAGE_RENDERTARGET = 1, D3DUSAGE_DEPTHSTENCIL = 2, D3DUSAGE_WRITEONLY = 8, D3DUSAGE_DYNAMIC = 0x200,
       D3DUSAGE_AUTOGENMIPMAP = 0x400 };
enum { D3DRTYPE_SURFACE = 1, D3DRTYPE_VOLUME = 2, D3DRTYPE_TEXTURE = 3, D3DRTYPE_VOLUMETEXTURE = 4, D3DRTYPE_CUBETEXTURE = 5,
       D3DRTYPE_VERTEXBUFFER = 6, D3DRTYPE_INDEXBUFFER = 7 };
enum { D3DLOCK_READONLY = 0x10 };
enum { D3DSTREAMSOURCE_INDEXEDDATA = 0x40000000, D3DSTREAMSOURCE_INSTANCEDATA = (int)0x80000000 };
enum { D3DCLEAR_TARGET = 1, D3DCLEAR_ZBUFFER = 2, D3DCLEAR_STENCIL = 4 };
enum { D3DPT_POINTLIST = 1, D3DPT_LINELIST, D3DPT_LINESTRIP, D3DPT_TRIANGLELIST, D3DPT_TRIANGLESTRIP,
       D3DPT_TRIANGLEFAN };
enum { D3DTS_VIEW = 2, D3DTS_PROJECTION = 3, D3DTS_TEXTURE0 = 16, D3DTS_WORLD = 256 };
enum {                          /* D3DFVF */
    D3DFVF_XYZ = 0x002, D3DFVF_XYZRHW = 0x004, D3DFVF_XYZB1 = 0x006, D3DFVF_XYZB5 = 0x00E, D3DFVF_XYZW = 0x4002,
    D3DFVF_POSITION_MASK = 0x400E, D3DFVF_NORMAL = 0x010, D3DFVF_PSIZE = 0x020, D3DFVF_DIFFUSE = 0x040,
    D3DFVF_SPECULAR = 0x080, D3DFVF_TEXCOUNT_MASK = 0xF00, D3DFVF_TEXCOUNT_SHIFT = 8
};
enum {                          /* D3DRENDERSTATETYPE, those the layer acts on */
    D3DRS_ZENABLE = 7, D3DRS_FILLMODE = 8, D3DRS_SHADEMODE = 9, D3DRS_ZWRITEENABLE = 14,
    D3DRS_ALPHATESTENABLE = 15, D3DRS_LASTPIXEL = 16, D3DRS_SRCBLEND = 19, D3DRS_DESTBLEND = 20,
    D3DRS_CULLMODE = 22, D3DRS_ZFUNC = 23, D3DRS_ALPHAREF = 24, D3DRS_ALPHAFUNC = 25, D3DRS_DITHERENABLE = 26,
    D3DRS_ALPHABLENDENABLE = 27, D3DRS_FOGENABLE = 28, D3DRS_SPECULARENABLE = 29, D3DRS_FOGCOLOR = 34,
    D3DRS_FOGTABLEMODE = 35, D3DRS_FOGSTART = 36, D3DRS_FOGEND = 37, D3DRS_FOGDENSITY = 38,
    D3DRS_RANGEFOGENABLE = 48, D3DRS_STENCILENABLE = 52, D3DRS_STENCILFAIL = 53, D3DRS_STENCILZFAIL = 54,
    D3DRS_STENCILPASS = 55, D3DRS_STENCILFUNC = 56, D3DRS_STENCILREF = 57, D3DRS_STENCILMASK = 58,
    D3DRS_STENCILWRITEMASK = 59, D3DRS_TEXTUREFACTOR = 60, D3DRS_CLIPPING = 136, D3DRS_LIGHTING = 137,
    D3DRS_AMBIENT = 139, D3DRS_FOGVERTEXMODE = 140, D3DRS_COLORVERTEX = 141, D3DRS_LOCALVIEWER = 142,
    D3DRS_NORMALIZENORMALS = 143, D3DRS_CLIPPLANEENABLE = 152, D3DRS_DIFFUSEMATERIALSOURCE = 145, D3DRS_SPECULARMATERIALSOURCE = 146,
    D3DRS_AMBIENTMATERIALSOURCE = 147, D3DRS_EMISSIVEMATERIALSOURCE = 148, D3DRS_POINTSIZE = 154,
    D3DRS_MULTISAMPLEANTIALIAS = 161, D3DRS_COLORWRITEENABLE = 168, D3DRS_BLENDOP = 171,
    D3DRS_SCISSORTESTENABLE = 174, D3DRS_SLOPESCALEDEPTHBIAS = 175, D3DRS_BLENDFACTOR = 193,
    D3DRS_TWOSIDEDSTENCILMODE = 185, D3DRS_CCW_STENCILFAIL = 186, D3DRS_CCW_STENCILZFAIL = 187,
    D3DRS_CCW_STENCILPASS = 188, D3DRS_CCW_STENCILFUNC = 189, D3DRS_COLORWRITEENABLE1 = 190,
    D3DRS_COLORWRITEENABLE2 = 191, D3DRS_COLORWRITEENABLE3 = 192,
    D3DRS_SRGBWRITEENABLE = 194, D3DRS_DEPTHBIAS = 195, D3DRS_SEPARATEALPHABLENDENABLE = 206, D3DRS_SRCBLENDALPHA = 207,
    D3DRS_DESTBLENDALPHA = 208, D3DRS_BLENDOPALPHA = 209, D3DRS_COUNT = 256
};
enum { D3DTSS_COLOROP = 1, D3DTSS_COLORARG1, D3DTSS_COLORARG2, D3DTSS_ALPHAOP, D3DTSS_ALPHAARG1,
       D3DTSS_ALPHAARG2, D3DTSS_TEXCOORDINDEX = 11, D3DTSS_TEXTURETRANSFORMFLAGS = 24, D3DTSS_COLORARG0 = 26,
       D3DTSS_ALPHAARG0 = 27, D3DTSS_RESULTARG = 28, D3DTSS_CONSTANT = 32, D3DTSS_COUNT = 36 };
enum { D3DTOP_DISABLE = 1, D3DTOP_SELECTARG1, D3DTOP_SELECTARG2, D3DTOP_MODULATE, D3DTOP_MODULATE2X,
       D3DTOP_MODULATE4X, D3DTOP_ADD, D3DTOP_ADDSIGNED, D3DTOP_ADDSIGNED2X, D3DTOP_SUBTRACT, D3DTOP_ADDSMOOTH,
       D3DTOP_BLENDDIFFUSEALPHA, D3DTOP_BLENDTEXTUREALPHA, D3DTOP_BLENDFACTORALPHA, D3DTOP_BLENDTEXTUREALPHAPM,
       D3DTOP_BLENDCURRENTALPHA, D3DTOP_PREMODULATE, D3DTOP_MODULATEALPHA_ADDCOLOR, D3DTOP_MODULATECOLOR_ADDALPHA,
       D3DTOP_MODULATEINVALPHA_ADDCOLOR, D3DTOP_MODULATEINVCOLOR_ADDALPHA, D3DTOP_BUMPENVMAP, D3DTOP_BUMPENVMAPLUMINANCE,
       D3DTOP_DOTPRODUCT3, D3DTOP_MULTIPLYADD, D3DTOP_LERP };
enum { D3DTA_DIFFUSE = 0, D3DTA_CURRENT, D3DTA_TEXTURE, D3DTA_TFACTOR, D3DTA_SPECULAR, D3DTA_TEMP, D3DTA_CONSTANT,
       D3DTA_SELECTMASK = 0xF, D3DTA_COMPLEMENT = 0x10, D3DTA_ALPHAREPLICATE = 0x20 };
enum { D3DTTFF_PROJECTED = 256 };              /* with the count of coordinates (1 to 4) in the low bits */
enum { D3DSAMP_ADDRESSU = 1, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_BORDERCOLOR, D3DSAMP_MAGFILTER,
       D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_MIPMAPLODBIAS, D3DSAMP_MAXMIPLEVEL, D3DSAMP_MAXANISOTROPY,
       D3DSAMP_SRGBTEXTURE, D3DSAMP_COUNT = 16 };
enum { D3DTADDRESS_WRAP = 1, D3DTADDRESS_MIRROR, D3DTADDRESS_CLAMP, D3DTADDRESS_BORDER };
enum { D3DTEXF_NONE = 0, D3DTEXF_POINT, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC };
enum { D3DCULL_NONE = 1, D3DCULL_CW, D3DCULL_CCW };
enum { D3DFOG_NONE = 0, D3DFOG_EXP, D3DFOG_EXP2, D3DFOG_LINEAR };
enum { D3DMCS_MATERIAL = 0, D3DMCS_COLOR1, D3DMCS_COLOR2 };
enum { D3DLIGHT_POINT = 1, D3DLIGHT_SPOT, D3DLIGHT_DIRECTIONAL };
enum { D3DDECLTYPE_FLOAT1 = 0, D3DDECLTYPE_FLOAT2, D3DDECLTYPE_FLOAT3, D3DDECLTYPE_FLOAT4, D3DDECLTYPE_D3DCOLOR,
       D3DDECLTYPE_UBYTE4, D3DDECLTYPE_SHORT2, D3DDECLTYPE_SHORT4, D3DDECLTYPE_UBYTE4N, D3DDECLTYPE_SHORT2N,
       D3DDECLTYPE_SHORT4N, D3DDECLTYPE_USHORT2N, D3DDECLTYPE_USHORT4N, D3DDECLTYPE_UNUSED = 17 };

typedef struct d3d9_texture d3d9_texture;

enum { D3D9_SURF_LEVEL, D3D9_SURF_BACK, D3D9_SURF_TARGET, D3D9_SURF_DEPTH, D3D9_SURF_PLAIN,
       D3D9_SURF_VOLUME };       /* a level of a volume texture: depth slices of w x h, an IDirect3DVolume9 */
typedef struct d3d9_surface {
    uint32_t self;              /* the guest's object */
    int kind;
    int w, h, fmt, usage, pool;
    d3d9_texture *tex;          /* the texture a level belongs to */
    int level, face;            /* face: a cube's (D3DCUBEMAP_FACES), else 0 */
    int depth;                  /* a volume's slices, each h rows of pitch bytes; 1 for a surface */
    uint32_t bits;              /* the pixels in guest memory, top row first; 0 until someone wants them */
    int pitch;                  /* bytes from a row to the next (a row of blocks, for a compressed format) */
    int rows;                   /* rows of pixels, or of blocks */
    int dirty;                  /* the guest's pixels are newer than GL's */
    int dirty_rect[4];          /* where: left, top, right, bottom of what was written since (d3d9_surface_touched) */
    int locked, lock_write;
    int lock_rect[4];           /* what a write lock covers */
    gfx_texture hw;             /* a target's (or a depth buffer's) own, made when first drawn into; 0 until then */
    gfx_view hw_view;           /* drawn into as a view (a render-target texture's level or cube face, and with it the rest) */
} d3d9_surface;

#define D3D9_MAX_LEVELS 14
enum { D3D9_TEX_2D, D3D9_TEX_CUBE, D3D9_TEX_VOLUME };
struct d3d9_picture;
struct d3d9_texture {
    uint32_t self;
    int type;                   /* D3D9_TEX_* */
    int w, h, depth, levels, fmt, usage, pool;
    int faces;                  /* 6 for a cube, else 1 */
    /* level i of face f is level[f * D3D9_MAX_LEVELS + i] (D3D9_LEVEL): a 2D
     * texture's and a volume's are level[0..levels) */
    d3d9_surface *level[6 * D3D9_MAX_LEVELS];
    int dirty;                  /* some level is */
    int hw_levels;              /* the backend's levels: past `levels` they are made from the first (D3DUSAGE_AUTOGENMIPMAP) */
    int mips_stale;             /* those made levels are behind the first */
    gfx_texture hw;             /* the backend's copy (a render target's: its level's surface's); 0 until first drawn with */
    int hw_four;                /* the backend holds it as four bits a channel */
    struct d3d9_picture *picture;      /* drawn with a picture the backend has already (d3d9_draw.c), not with hw */
    int refills, picture_misses;       /* how often it has been filled again whole; looked up in vain in a row */
};

#define D3D9_LEVEL(t, f, i) ((t)->level[(f) * D3D9_MAX_LEVELS + (i)])

typedef struct d3d9_buffer {
    uint32_t self;
    int is_index;
    int size, usage, pool, fvf, fmt;
    uint32_t data;              /* the bytes in guest memory */
    int dirty;
    gfx_buffer hw;              /* the backend's copy of a buffer it keeps; 0 until first drawn from */
} d3d9_buffer;

/* A vertex or pixel shader: its tokens and their translation (d3d9_sm.c). */
typedef struct d3d9_vshader {
    uint32_t self;
    int id;                     /* a number no other shader of the run has had */
    int stage;                  /* D3D9_SM_VERTEX, D3D9_SM_PIXEL */
    uint32_t *tokens;
    size_t ntokens;
    char *globals, *glsl;       /* what goes before main, and main's statements; NULL if it could not be translated */
    d3d9_sm_info info;
} d3d9_vshader;

typedef struct d3d9_vdecl {
    uint32_t self;
    int id;
    int n;
    struct { uint16_t stream, offset; uint8_t type, method, usage, index; } el[32];
} d3d9_vdecl;

typedef struct {
    int open;
    int w, h;                   /* the back buffer */
    uint32_t window;
    uint32_t rs[D3DRS_COUNT];
    uint32_t ss[D3D9_SAMPLERS][D3DSAMP_COUNT];
    uint32_t tss[8][D3DTSS_COUNT];
    float world[16], view[16], proj[16];
    float texm[8][16];          /* the texture stages' matrices (D3DTS_TEXTURE0 to 7) */
    float clip[6][4];           /* the user clip planes: in world space for fixed function, clip space for shaders */
    struct { uint32_t x, y, w, h; float minz, maxz; } vp;
    int scissor[4];             /* left, top, right, bottom */
    float material[17];         /* D3DMATERIAL9: diffuse, ambient, specular, emissive, power */
    struct { uint32_t type; float v[25]; int enabled; } light[8];   /* v: D3DLIGHT9 after its type */
    uint32_t fvf;
    d3d9_vshader *vs;
    d3d9_vdecl *decl;
    struct { d3d9_buffer *vb; uint32_t offset, stride, freq; } stream[16];   /* SetStreamSource, SetStreamSourceFreq */
    d3d9_buffer *ib;
    d3d9_texture *tex[D3D9_SAMPLERS];               /* each sampler's (d3d9_sampler_slot) */
    float vsc[256][4];
    int32_t vsci[16][4];
    uint8_t vscb[16];
    d3d9_vshader *ps;           /* the pixel shader, or NULL (fixed function) */
    float psc[224][4];
    int32_t psci[16][4];
    uint8_t pscb[16];
    d3d9_surface *rt, *ds;      /* what is drawn into */
    d3d9_surface *rt_more[3];   /* render targets 1 to 3, or NULL */
    d3d9_surface *back, *back_ds;
    unsigned frame;             /* Presents so far */
    unsigned vsc_serial;        /* goes up whenever a vertex shader constant (float, int or bool) is set */
    unsigned psc_serial;        /* the same for the pixel shader's */
} d3d9_state;
extern d3d9_state d3d9;

/* ---- pixels (d3d9.c) ---- */
int  d3d9_fmt_bytes(int fmt);                                            /* a pixel's bytes; 0 if the format is not kept */
int  d3d9_fmt_block(int fmt);                                            /* a compressed format's 4x4 block's bytes, else 0 */
int  d3d9_fmt_known(int fmt);                                            /* kept: pixels or blocks */
/* A rectangle of a surface (or one slice of a volume at bits) as BGRA bytes, whatever its format: decoded. */
void d3d9_surface_decode(const d3d9_surface *s, uint32_t bits, int x, int y, int w, int h, uint8_t *bgra);
int  d3d9_fmt_alpha(int fmt);
void d3d9_to_bgra(int fmt, const void *src, uint8_t *bgra, int n);       /* n pixels to B, G, R, A bytes */
void d3d9_from_bgra(int fmt, const uint8_t *bgra, void *dst, int n);
d3d9_surface *d3d9_surface_of(uint32_t obj);
d3d9_texture *d3d9_texture_of(uint32_t obj);
uint32_t d3d9_texture_new(int w, int h, int levels, int usage, int fmt, int pool);   /* the guest object, or 0 */
/* a texture of a kind (D3D9_TEX_*): depth for a volume, w (= h) the edge of a cube */
uint32_t d3d9_texture_new_kind(int type, int w, int h, int depth, int levels, int usage, int fmt, int pool);
/* A rectangle of a surface as BGRA (malloc'd), wherever its pixels are; and put back. */
uint8_t *d3d9_surface_read(d3d9_surface *s, int x, int y, int w, int h);
void     d3d9_surface_write(d3d9_surface *s, int x, int y, int w, int h, const uint8_t *bgra);
int      d3d9_surface_copy(d3d9_surface *to, int tx, int ty, d3d9_surface *from, int fx, int fy, int w, int h);
void     d3d9_surface_touched(d3d9_surface *s, int x, int y, int w, int h);
uint32_t d3d9_surface_bits(d3d9_surface *s);                             /* its guest pixels, made if need be */

/* ---- the drawing half (d3d9_draw.c) ---- */
typedef struct {
    int prim, nprims;
    int indexed;
    const uint8_t *user_verts;  /* DrawPrimitiveUP's vertices; NULL: the stream source */
    int user_stride;
    const uint8_t *user_index;  /* DrawIndexedPrimitiveUP's indices; NULL: the index buffer */
    int index_bytes;            /* 2 or 4 */
    int first;                  /* first vertex (not indexed), or first index */
    int base;                   /* added to every index */
    int min_vertex, num_vertices;   /* the range of vertices an indexed draw uses */
} d3d9_draw;

int  d3d9_draw_open(int w, int h, int headless);      /* the window, the device, the back buffer: 0 if it worked */
void d3d9_draw_reset(int w, int h);                   /* a new back buffer size */
/* rects: n D3DRECTs (left, top, right, bottom), or none for the whole viewport */
void d3d9_draw_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil, const int32_t *rects, int n);
void d3d9_draw_prims(const d3d9_draw *d);
void d3d9_draw_present(void);
int  d3d9_draw_read(d3d9_surface *s, int x, int y, int w, int h, uint8_t *bgra);  /* a target's pixels */
void d3d9_draw_upload(d3d9_surface *s, int x, int y, int w, int h, const uint8_t *bgra);   /* into a target */
void d3d9_draw_blit(d3d9_surface *from, const int *fr, d3d9_surface *to, const int *tr, int linear);
void d3d9_draw_forget_surface(d3d9_surface *s);       /* it is going: what the backend holds for it goes */
void d3d9_draw_forget_texture(d3d9_texture *t);
void d3d9_draw_forget_buffer(d3d9_buffer *b);
int  d3d9_draw_max_texture(void);
const gfx_caps *d3d9_draw_caps(void);                 /* NULL before the device is made */
int  d3d9_draw_format_ok(int fmt, int target);        /* a texture (or a target) of this format can be drawn with (into) */
/* Occlusion queries (the backend's): 0 if the backend has none. The result,
 * pixels that passed, is 1 when in (flush: wait for it). A backend that only
 * knows whether any passed says the viewport's pixels when some did. */
uint32_t d3d9_draw_query_new(void);
void     d3d9_draw_query_begin(uint32_t q);
void     d3d9_draw_query_end(uint32_t q);
int      d3d9_draw_query_result(uint32_t q, uint32_t *pixels, int flush);
void     d3d9_draw_query_free(uint32_t q);
const gfx_backend *d3d9_draw_backend(void);           /* NULL before the device is made */

/* ---- the window (d3d9_window.c) ---- */
void d3d9_window_open(void);                          /* its events pumped from now on (the backend's window) */
void d3d9_window_due(void);                           /* before a present: touches whose press or release is due */
void d3d9_window_pump(void);                          /* after a present: the window's events */

#endif /* D3D9_PRIV_H */
