/*
 * d3d11_priv.h - what the two halves of the Direct3D 10/11 layer share
 * (docs/D3D11.md).
 *
 * The COM half (d3d11.c, dxgi.c) is Direct3D as the guest sees it: the
 * objects, the immediate context's bound state, the CPU's copies of what the
 * guest maps. It reads the guest's descriptions into the host forms below
 * and draws nothing itself. The drawing half (d3d11_draw.c) turns those
 * objects and that state into gfx calls: resources, views, shaders
 * translated per use (dxbc_glsl), pipelines and layouts made from what is
 * bound, draws, dispatches, clears, copies and presents. It reads no guest
 * memory but what it is handed, so a stub backend can test it
 * (tests/d3d11_draw).
 */
#ifndef D3D11_PRIV_H
#define D3D11_PRIV_H

#include <stddef.h>
#include <stdint.h>
#include "gfx.h"
#include "dxbc.h"
#include "dxbc_glsl.h"

/* ---- Direct3D's numbers ---- */
enum {                          /* D3D11_RESOURCE_DIMENSION */
    D3D11_DIM_BUFFER = 1, D3D11_DIM_TEXTURE1D, D3D11_DIM_TEXTURE2D, D3D11_DIM_TEXTURE3D
};
enum {                          /* D3D11_USAGE */
    D3D11_USAGE_DEFAULT_ = 0, D3D11_USAGE_IMMUTABLE_, D3D11_USAGE_DYNAMIC_, D3D11_USAGE_STAGING_
};
enum {                          /* D3D11_BIND_FLAG */
    D3D11_BIND_VERTEX_BUFFER_ = 0x1, D3D11_BIND_INDEX_BUFFER_ = 0x2, D3D11_BIND_CONSTANT_BUFFER_ = 0x4,
    D3D11_BIND_SHADER_RESOURCE_ = 0x8, D3D11_BIND_STREAM_OUTPUT_ = 0x10, D3D11_BIND_RENDER_TARGET_ = 0x20,
    D3D11_BIND_DEPTH_STENCIL_ = 0x40, D3D11_BIND_UNORDERED_ACCESS_ = 0x80
};
enum {                          /* D3D11_RESOURCE_MISC_FLAG */
    D3D11_MISC_GENERATE_MIPS_ = 0x1, D3D11_MISC_TEXTURECUBE_ = 0x4, D3D11_MISC_DRAWINDIRECT_ARGS_ = 0x10,
    D3D11_MISC_BUFFER_ALLOW_RAW_VIEWS_ = 0x20, D3D11_MISC_BUFFER_STRUCTURED_ = 0x40
};
enum {                          /* D3D11_PRIMITIVE_TOPOLOGY */
    D3D11_TOPO_POINTLIST = 1, D3D11_TOPO_LINELIST, D3D11_TOPO_LINESTRIP, D3D11_TOPO_TRIANGLELIST,
    D3D11_TOPO_TRIANGLESTRIP, D3D11_TOPO_LINELIST_ADJ = 10, D3D11_TOPO_LINESTRIP_ADJ, D3D11_TOPO_TRIANGLELIST_ADJ,
    D3D11_TOPO_TRIANGLESTRIP_ADJ, D3D11_TOPO_PATCHLIST_1 = 33, D3D11_TOPO_PATCHLIST_32 = 64
};
enum { D3D11_CLEAR_DEPTH_ = 1, D3D11_CLEAR_STENCIL_ = 2 };
enum { D3D11_DSV_READ_ONLY_DEPTH_ = 1, D3D11_DSV_READ_ONLY_STENCIL_ = 2 };

/* DXGI formats, by DXGI's numbers. */
enum {
    DXGI_FMT_UNKNOWN = 0, DXGI_FMT_R32G32B32A32_TYPELESS = 1, DXGI_FMT_R32G32B32A32_FLOAT, DXGI_FMT_R32G32B32A32_UINT,
    DXGI_FMT_R32G32B32A32_SINT, DXGI_FMT_R32G32B32_TYPELESS, DXGI_FMT_R32G32B32_FLOAT, DXGI_FMT_R32G32B32_UINT,
    DXGI_FMT_R32G32B32_SINT, DXGI_FMT_R16G16B16A16_TYPELESS, DXGI_FMT_R16G16B16A16_FLOAT, DXGI_FMT_R16G16B16A16_UNORM,
    DXGI_FMT_R16G16B16A16_UINT, DXGI_FMT_R16G16B16A16_SNORM, DXGI_FMT_R16G16B16A16_SINT, DXGI_FMT_R32G32_TYPELESS,
    DXGI_FMT_R32G32_FLOAT, DXGI_FMT_R32G32_UINT, DXGI_FMT_R32G32_SINT, DXGI_FMT_R32G8X24_TYPELESS,
    DXGI_FMT_D32_FLOAT_S8X24_UINT, DXGI_FMT_R32_FLOAT_X8X24_TYPELESS, DXGI_FMT_X32_TYPELESS_G8X24_UINT,
    DXGI_FMT_R10G10B10A2_TYPELESS, DXGI_FMT_R10G10B10A2_UNORM, DXGI_FMT_R10G10B10A2_UINT, DXGI_FMT_R11G11B10_FLOAT,
    DXGI_FMT_R8G8B8A8_TYPELESS, DXGI_FMT_R8G8B8A8_UNORM, DXGI_FMT_R8G8B8A8_UNORM_SRGB, DXGI_FMT_R8G8B8A8_UINT,
    DXGI_FMT_R8G8B8A8_SNORM, DXGI_FMT_R8G8B8A8_SINT, DXGI_FMT_R16G16_TYPELESS, DXGI_FMT_R16G16_FLOAT,
    DXGI_FMT_R16G16_UNORM, DXGI_FMT_R16G16_UINT, DXGI_FMT_R16G16_SNORM, DXGI_FMT_R16G16_SINT, DXGI_FMT_R32_TYPELESS,
    DXGI_FMT_D32_FLOAT, DXGI_FMT_R32_FLOAT, DXGI_FMT_R32_UINT, DXGI_FMT_R32_SINT, DXGI_FMT_R24G8_TYPELESS,
    DXGI_FMT_D24_UNORM_S8_UINT, DXGI_FMT_R24_UNORM_X8_TYPELESS, DXGI_FMT_X24_TYPELESS_G8_UINT, DXGI_FMT_R8G8_TYPELESS,
    DXGI_FMT_R8G8_UNORM, DXGI_FMT_R8G8_UINT, DXGI_FMT_R8G8_SNORM, DXGI_FMT_R8G8_SINT, DXGI_FMT_R16_TYPELESS,
    DXGI_FMT_R16_FLOAT, DXGI_FMT_D16_UNORM, DXGI_FMT_R16_UNORM, DXGI_FMT_R16_UINT, DXGI_FMT_R16_SNORM, DXGI_FMT_R16_SINT,
    DXGI_FMT_R8_TYPELESS, DXGI_FMT_R8_UNORM, DXGI_FMT_R8_UINT, DXGI_FMT_R8_SNORM, DXGI_FMT_R8_SINT, DXGI_FMT_A8_UNORM,
    DXGI_FMT_R1_UNORM, DXGI_FMT_R9G9B9E5_SHAREDEXP, DXGI_FMT_R8G8_B8G8_UNORM, DXGI_FMT_G8R8_G8B8_UNORM,
    DXGI_FMT_BC1_TYPELESS, DXGI_FMT_BC1_UNORM, DXGI_FMT_BC1_UNORM_SRGB, DXGI_FMT_BC2_TYPELESS, DXGI_FMT_BC2_UNORM,
    DXGI_FMT_BC2_UNORM_SRGB, DXGI_FMT_BC3_TYPELESS, DXGI_FMT_BC3_UNORM, DXGI_FMT_BC3_UNORM_SRGB, DXGI_FMT_BC4_TYPELESS,
    DXGI_FMT_BC4_UNORM, DXGI_FMT_BC4_SNORM, DXGI_FMT_BC5_TYPELESS, DXGI_FMT_BC5_UNORM, DXGI_FMT_BC5_SNORM,
    DXGI_FMT_B5G6R5_UNORM, DXGI_FMT_B5G5R5A1_UNORM, DXGI_FMT_B8G8R8A8_UNORM, DXGI_FMT_B8G8R8X8_UNORM,
    DXGI_FMT_R10G10B10_XR_BIAS_A2_UNORM, DXGI_FMT_B8G8R8A8_TYPELESS, DXGI_FMT_B8G8R8A8_UNORM_SRGB,
    DXGI_FMT_B8G8R8X8_TYPELESS, DXGI_FMT_B8G8R8X8_UNORM_SRGB, DXGI_FMT_BC6H_TYPELESS, DXGI_FMT_BC6H_UF16,
    DXGI_FMT_BC6H_SF16, DXGI_FMT_BC7_TYPELESS, DXGI_FMT_BC7_UNORM, DXGI_FMT_BC7_UNORM_SRGB,
    DXGI_FMT_COUNT
};
/* What a DXGI format is to gfx (d3d11_format.c). */
enum {
    D3D11F_TYPELESS = 1,        /* its views name the type: a texture of it is made for views (GFX_USE_VIEWS) */
    D3D11F_BGRA = 2,            /* vertex data B, G, R, A: the vertex shader reads it through .zyxw */
    D3D11F_DEPTH_READ = 4,      /* a view that reads a depth texture's depth */
    D3D11F_STENCIL_READ = 8,    /* a view that reads its stencil (not done) */
    D3D11F_NO_ALPHA = 16,       /* X8: alpha reads one */
    D3D11F_ALPHA8 = 32          /* A8: one channel, read as alpha */
};
typedef struct {
    uint8_t tex;                /* the gfx_format a texture of it has (typeless: its family's first); 0 none */
    uint8_t depth;              /* the gfx_format a depth-stencil texture of it has; 0 none */
    uint8_t vf;                 /* gfx_vertex_format + 1; 0: not vertex data */
    uint8_t index;              /* index bytes, 2 or 4; 0: not indices */
    uint8_t bytes;              /* a texel's bytes (a block's, compressed) */
    uint8_t block;              /* 1, or 4 for the compressed */
    uint8_t flags;              /* D3D11F_* */
} d3d11_fmt;
const d3d11_fmt *d3d11_format(uint32_t dxgi);          /* NULL: not one we know */

/* ---- the guest's descriptions, as they are in memory ---- */
typedef struct {
    uint32_t BlendEnable, SrcBlend, DestBlend, BlendOp, SrcBlendAlpha, DestBlendAlpha, BlendOpAlpha;
    uint8_t RenderTargetWriteMask, pad_[3];
} D3D11_RT_BLEND_DESC_;
typedef struct { uint32_t AlphaToCoverageEnable, IndependentBlendEnable; D3D11_RT_BLEND_DESC_ RenderTarget[8]; } D3D11_BLEND_DESC_;
typedef struct { uint32_t StencilFailOp, StencilDepthFailOp, StencilPassOp, StencilFunc; } D3D11_STENCILOP_DESC_;
typedef struct {
    uint32_t DepthEnable, DepthWriteMask, DepthFunc, StencilEnable;
    uint8_t StencilReadMask, StencilWriteMask, pad_[2];
    D3D11_STENCILOP_DESC_ FrontFace, BackFace;
} D3D11_DEPTH_STENCIL_DESC_;
typedef struct {
    uint32_t FillMode, CullMode, FrontCounterClockwise;
    int32_t DepthBias;
    float DepthBiasClamp, SlopeScaledDepthBias;
    uint32_t DepthClipEnable, ScissorEnable, MultisampleEnable, AntialiasedLineEnable;
} D3D11_RASTERIZER_DESC_;
typedef struct {
    uint32_t Filter, AddressU, AddressV, AddressW;
    float MipLODBias;
    uint32_t MaxAnisotropy, ComparisonFunc;
    float BorderColor[4], MinLOD, MaxLOD;
} D3D11_SAMPLER_DESC_;

/* ---- the objects ---- */
typedef struct d3d11_resource {
    int dim;                    /* D3D11_DIM_* */
    uint32_t fmt;               /* DXGI format (textures; a buffer's views have their own) */
    uint32_t w, h, depth;       /* depth: a 3D texture's slices */
    uint32_t layers, levels, samples;
    uint32_t usage, bind, cpu, misc;
    uint32_t size, stride;      /* a buffer's bytes; a structured buffer's element */
    uint8_t *mem;               /* the CPU's copy, where there is one (staging resources; dynamic buffers) */
    int written;                /* mem changed since the backend last had it */
    /* the drawing half's */
    gfx_texture tex;
    gfx_buffer buf;
    gfx_buffer ring;            /* a dynamic buffer's contents this frame: in a ring at ring_off */
    size_t ring_off;
    uint32_t ring_frame;
} d3d11_resource;

/* The data a resource starts with: a subresource each (level + layer * levels). */
typedef struct { const void *data; uint32_t row_pitch, slice_pitch; } d3d11_init;

enum { D3D11V_SRV = 1, D3D11V_RTV, D3D11V_DSV, D3D11V_UAV };
typedef struct d3d11_view {
    int kind;                   /* D3D11V_* */
    d3d11_resource *res;
    uint32_t fmt;               /* DXGI format (0: the resource's) */
    int vtype;                  /* GFX_VIEW_*: what a texture's view is */
    uint32_t first_level, levels, first_layer, layers;
    uint32_t first_elem, elems; /* a buffer's: elements of fmt or of the structure (raw: 4-byte words) */
    int raw;                    /* a raw buffer view */
    uint32_t flags;             /* a depth view's D3D11_DSV_READ_ONLY_* */
    gfx_view hw;
} d3d11_view;

/* A shader's translations: a vertex shader's differ by its inputs fed
 * B, G, R, A bytes and by whether a geometry shader follows. */
typedef struct {
    uint32_t bgra;
    uint8_t feeds_gs, failed;
    gfx_shader hw;
    gfx_pipeline compute;       /* a compute shader's pipeline */
    dxbc_glsl_out meta;         /* what it names (its glsl freed) */
} d3d11_var;
#define D3D11_VARS 4
enum { D3D11S_VS = 0, D3D11S_PS, D3D11S_GS, D3D11S_CS, D3D11S_HS, D3D11S_DS, D3D11_STAGES };   /* the first four as gfx_stage */
typedef struct d3d11_shader {
    int stage;                  /* D3D11S_* */
    uint8_t *blob;              /* the bytecode, kept (sh points into it) */
    size_t size;
    dxbc_shader sh;
    uint32_t hash;
    d3d11_var var[D3D11_VARS];
    int nvar;
} d3d11_shader;

typedef struct {
    char name[32];              /* the semantic */
    uint32_t index, fmt, slot, offset;      /* offset: D3D11_APPEND_ALIGNED_ELEMENT (~0) until resolved */
    uint32_t per_instance, step;
} d3d11_elem;
typedef struct d3d11_input_layout { int n; d3d11_elem e[32]; } d3d11_input_layout;

typedef struct {                /* a blend state, decoded */
    uint8_t a2c, each;
    struct { uint8_t on, src, dst, op, src_a, dst_a, op_a, mask; } rt[8];
} d3d11_blend;
typedef struct {                /* a depth-stencil state, decoded; front and back are Direct3D's faces */
    uint8_t test, write, func, stencil, read, wmask;
    gfx_stencil_face front, back;
} d3d11_depth;
typedef struct {                /* a rasterizer state, decoded */
    uint8_t fill, cull, ccw, clip, scissor;     /* cull: 0 none, 1 front, 2 back */
    float bias, clamp, slope;
} d3d11_raster;
typedef struct { gfx_sampler s; } d3d11_sampler;

/* The immediate context's bound state. */
typedef struct {
    d3d11_input_layout *il;
    int topology;               /* D3D11_TOPO_* */
    struct { d3d11_resource *b; uint32_t stride, offset; } vb[32];
    d3d11_resource *ib;
    uint32_t ib_fmt, ib_offset;
    d3d11_shader *sh[D3D11_STAGES];
    struct { d3d11_resource *b; uint32_t first, count; } cb[D3D11_STAGES][14];  /* first, count: constants (0, 0: all) */
    d3d11_view *srv[D3D11_STAGES][128];
    d3d11_sampler *smp[D3D11_STAGES][16];
    d3d11_view *uav[8], *cs_uav[8];             /* the pixel stage's (by slot), the compute stage's */
    d3d11_raster *rs;
    d3d11_blend *bs;
    float blend_factor[4];
    uint32_t sample_mask;
    d3d11_depth *ds;
    uint32_t stencil_ref;
    struct { float x, y, w, h, zmin, zmax; } vp[16];
    int nvp;
    struct { int32_t l, t, r, b; } sc[16];
    int nsc;
    d3d11_view *rtv[8], *dsv;
    int nrtv;
} d3d11_state;

typedef struct {                /* a draw call */
    int indexed;
    uint32_t count, instances;  /* instances 0: not instanced (one) */
    uint32_t first;             /* the first vertex, or index */
    int32_t base_vertex;
    uint32_t first_instance;
} d3d11_call;

/* ---- the drawing half (d3d11_draw.c) ---- */
int  d3d11d_use(const gfx_backend *b);                  /* an open backend; 0 if it draws Direct3D 11 (caps.lang11) */
const gfx_caps *d3d11d_caps(void);
int  d3d11d_resource_create(d3d11_resource *r, const d3d11_init *init);   /* init: NULL or a subresource each */
void d3d11d_resource_destroy(d3d11_resource *r);
void d3d11d_buffer_write(d3d11_resource *r, uint32_t offset, uint32_t size, const void *data);   /* UpdateSubresource */
void d3d11d_buffer_mapped(d3d11_resource *r);           /* the CPU's copy (mem) was written: Unmap */
/* A box of a subresource (box: left, top, front, right, bottom, back; NULL: all of it). */
void d3d11d_texture_write(d3d11_resource *r, uint32_t sub, const uint32_t *box, const void *data, uint32_t row_pitch,
                          uint32_t slice_pitch);
int  d3d11d_view_create(d3d11_view *v);
void d3d11d_view_destroy(d3d11_view *v);
int  d3d11d_shader_create(d3d11_shader *s);             /* s->blob, s->size set: 0 if it parses (translated per use) */
void d3d11d_shader_destroy(d3d11_shader *s);
void d3d11d_blend_decode(d3d11_blend *b, const D3D11_BLEND_DESC_ *d);
void d3d11d_depth_decode(d3d11_depth *z, const D3D11_DEPTH_STENCIL_DESC_ *d);
void d3d11d_raster_decode(d3d11_raster *r, const D3D11_RASTERIZER_DESC_ *d);
void d3d11d_sampler_decode(d3d11_sampler *s, const D3D11_SAMPLER_DESC_ *d);
int  d3d11d_layout_resolve(d3d11_input_layout *il);     /* APPEND_ALIGNED offsets: 0 if every element is vertex data */
void d3d11d_draw(const d3d11_state *st, const d3d11_call *c);
void d3d11d_dispatch(const d3d11_state *st, uint32_t x, uint32_t y, uint32_t z);
void d3d11d_clear_rtv(d3d11_view *v, const float rgba[4]);
void d3d11d_clear_dsv(d3d11_view *v, unsigned flags, float depth, uint8_t stencil);   /* D3D11_CLEAR_* */
/* CopySubresourceRegion (box NULL: the whole subresource) */
void d3d11d_copy(d3d11_resource *to, uint32_t tsub, uint32_t x, uint32_t y, uint32_t z, d3d11_resource *from, uint32_t fsub,
                 const uint32_t *box);
void d3d11d_present(d3d11_resource *back, int sync_interval);
void d3d11d_generate_mips(d3d11_resource *r);
void d3d11d_clear_uav(d3d11_view *v, const uint32_t bits[4]);     /* ClearUnorderedAccessView*: four words */
/* What the GPU drew into a subresource (box NULL: all of it), read back into rows and slices of
 * those pitches; it waits for the GPU. 0 if it was read. */
int  d3d11d_texture_read(d3d11_resource *r, uint32_t sub, const uint32_t *box, uint8_t *out, uint32_t row_pitch, uint32_t slice_pitch);
uint32_t d3d11d_query_new(void);                        /* an occlusion query (0: none: everything is seen) */
void d3d11d_query_begin(uint32_t q);
void d3d11d_query_end(uint32_t q);
int  d3d11d_query_result(uint32_t q, uint64_t *samples, int flush);   /* 1 with the count, 0 not yet */
void d3d11d_query_free(uint32_t q);

#endif /* D3D11_PRIV_H */
