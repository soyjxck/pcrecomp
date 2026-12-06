/*
 * d3d11_draw.c - Direct3D 10/11 drawn through a gfx backend (docs/D3D11.md,
 * d3d11_priv.h).
 *
 * Resources and views are made when the COM half makes them. A shader is
 * parsed then, and translated (dxbc_glsl) the first time a draw uses it in a
 * given way: a vertex shader again for inputs fed B, G, R, A bytes and for a
 * geometry shader after it. At a draw the bound state becomes a pipeline
 * description (input layout, raster, blend, depth and stencil, the targets'
 * formats) and a layout (what the stages' translations name, at the binding
 * numbers the backend gives each stage); both are kept in tables, the
 * backend's handles found again by content. Then what the translations name
 * is bound: constant buffers, texture and sampler pairs, images, storage
 * buffers. A dynamic buffer the guest maps is sent through the backend's
 * ring each frame it is used in, its CPU copy being the truth.
 *
 * Not done yet: stream output, hull and domain shaders, multisampling,
 * more than the backend's
 * targets (four), instance step rates above one. Reads back from the GPU
 * wait for it.
 */
#ifdef HLE_WITH_D3D11                          /* (it needs a gfx backend: runtime/gfx) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d11_priv.h"

static const gfx_backend *g_gfx;
static gfx_caps g_caps;
static uint32_t g_frame = 1;                   /* +1 at each present: ring copies are this frame's */
static const char *g_dump;                     /* HLE_D3D11_DUMP: a folder each translation is written to */
static int g_log;                              /* HLE_D3D11_LOG */

#define SAID(...) do { static int said_; if (!said_++) fprintf(stderr, "[d3d11] " __VA_ARGS__); } while (0)

int d3d11d_use(const gfx_backend *b) {
    g_gfx = b;
    memset(&g_caps, 0, sizeof g_caps);
    if (!b) return -1;
    b->caps(&g_caps);
    g_dump = getenv("HLE_D3D11_DUMP"), g_log = getenv("HLE_D3D11_LOG") != NULL;
    if (!g_caps.lang11 || !b->layout_create || !b->view_create || !b->bind_sampled) {
        fprintf(stderr, "[d3d11] %s cannot draw Direct3D 11 (no OpenGL ES 3.2 or Vulkan 1.3)\n", g_caps.name ? g_caps.name : "the backend");
        return -1;
    }
    return 0;
}
const gfx_caps *d3d11d_caps(void) { return g_gfx ? &g_caps : NULL; }

static uint32_t max1(uint32_t v) { return v ? v : 1; }
static uint32_t level_size(uint32_t v, uint32_t level) { return max1(v >> level); }

/* ---- resources ---- */
static unsigned buffer_uses(uint32_t bind) {
    unsigned u = 0;
    if (bind & D3D11_BIND_VERTEX_BUFFER_) u |= GFX_BUFUSE_VERTEX;
    if (bind & D3D11_BIND_INDEX_BUFFER_) u |= GFX_BUFUSE_INDEX;
    if (bind & D3D11_BIND_CONSTANT_BUFFER_) u |= GFX_BUFUSE_UNIFORM;
    if (bind & (D3D11_BIND_SHADER_RESOURCE_ | D3D11_BIND_UNORDERED_ACCESS_ | D3D11_BIND_STREAM_OUTPUT_)) u |= GFX_BUFUSE_STORAGE;
    if (bind & (D3D11_BIND_SHADER_RESOURCE_ | D3D11_BIND_UNORDERED_ACCESS_)) u |= GFX_BUFUSE_TEXELS;   /* (typed views of it) */
    return u ? u : GFX_BUFUSE_VERTEX;
}
/* A dynamic buffer goes through a ring unless a shader reads or writes it as storage. */
static int ringed(const d3d11_resource *r) {
    return r->usage == D3D11_USAGE_DYNAMIC_ && r->mem &&
           !(r->bind & (D3D11_BIND_SHADER_RESOURCE_ | D3D11_BIND_UNORDERED_ACCESS_ | D3D11_BIND_STREAM_OUTPUT_));
}
/* The gfx texture of a DXGI format bound so (0: none). */
static gfx_format texture_format(uint32_t dxgi, uint32_t bind) {
    const d3d11_fmt *f = d3d11_format(dxgi);
    if (!f) return GFX_FMT_NONE;
    if ((bind & D3D11_BIND_DEPTH_STENCIL_) && f->depth) return (gfx_format)f->depth;
    return (gfx_format)f->tex;
}

int d3d11d_resource_create(d3d11_resource *r, const d3d11_init *init) {
    if (!g_gfx || !r) return -1;
    if (r->dim == D3D11_DIM_BUFFER) {
        if (r->usage == D3D11_USAGE_STAGING_) return 0;          /* the CPU's alone */
        r->buf = g_gfx->buffer_create_use(buffer_uses(r->bind), r->size, init ? init[0].data : NULL);
        if (!r->buf) { fprintf(stderr, "[d3d11] a buffer of %u bytes was not made\n", r->size); return -1; }
        return 0;
    }
    if (r->usage == D3D11_USAGE_STAGING_) return 0;
    const d3d11_fmt *f = d3d11_format(r->fmt);
    gfx_format gf = texture_format(r->fmt, r->bind);
    if (!f || !gf) { fprintf(stderr, "[d3d11] textures of DXGI format %u are not made\n", r->fmt); return -1; }
    if (r->samples > 1) SAID("multisampled textures are made with one sample\n");
    gfx_texture_desc d;
    memset(&d, 0, sizeof d);
    d.w = (int)max1(r->w), d.h = r->dim == D3D11_DIM_TEXTURE1D ? 1 : (int)max1(r->h), d.levels = (int)max1(r->levels), d.fmt = gf;
    int depth = (r->bind & D3D11_BIND_DEPTH_STENCIL_) && gfx_format_is_depth(gf);
    d.use = (r->bind & D3D11_BIND_SHADER_RESOURCE_ ? GFX_USE_SAMPLED : 0) | (r->bind & D3D11_BIND_RENDER_TARGET_ ? GFX_USE_TARGET : 0) |
            (depth ? GFX_USE_DEPTH : 0) | (r->bind & D3D11_BIND_UNORDERED_ACCESS_ ? GFX_USE_STORAGE : 0) |
            ((f->flags & D3D11F_TYPELESS) && !depth ? GFX_USE_VIEWS : 0);
    if (!(d.use & (GFX_USE_TARGET | GFX_USE_DEPTH))) d.use |= GFX_USE_SAMPLED;   /* (copied from, at least) */
    if (r->dim == D3D11_DIM_TEXTURE3D) d.type = GFX_TEX_3D, d.depth = (int)max1(r->depth);
    else if (r->misc & D3D11_MISC_TEXTURECUBE_) d.type = GFX_TEX_CUBE, d.layers = (int)(r->layers >= 6 ? r->layers : 6);
    else d.type = GFX_TEX_2D, d.layers = r->layers > 1 ? (int)r->layers : 0;
    if (f->flags & D3D11F_NO_ALPHA) d.swizzle[3] = GFX_SWZ_ONE;
    if (f->flags & D3D11F_ALPHA8) d.swizzle[0] = d.swizzle[1] = d.swizzle[2] = GFX_SWZ_ZERO, d.swizzle[3] = GFX_SWZ_R;
    r->tex = g_gfx->texture_create(&d);
    if (!r->tex) { fprintf(stderr, "[d3d11] a %ux%u texture of DXGI format %u was not made\n", r->w, r->h, r->fmt); return -1; }
    if (init) {
        uint32_t levels = max1(r->levels), layers = r->dim == D3D11_DIM_TEXTURE3D ? 1 : max1(r->layers);
        for (uint32_t a = 0; a < layers; a++)
            for (uint32_t l = 0; l < levels; l++) {
                const d3d11_init *in = &init[a * levels + l];
                if (in->data) d3d11d_texture_write(r, a * levels + l, NULL, in->data, in->row_pitch, in->slice_pitch);
            }
    }
    return 0;
}
void d3d11d_resource_destroy(d3d11_resource *r) {
    if (!g_gfx || !r) return;
    if (r->tex) g_gfx->texture_destroy(r->tex), r->tex = 0;
    if (r->buf) g_gfx->buffer_destroy(r->buf), r->buf = 0;
}
void d3d11d_buffer_write(d3d11_resource *r, uint32_t offset, uint32_t size, const void *data) {
    if (!r || !data || offset >= r->size) return;
    if (size > r->size - offset) size = r->size - offset;
    if (r->mem && r->mem + offset != (const uint8_t *)data) memcpy(r->mem + offset, data, size), r->written = 1;
    if (g_gfx && r->buf && !ringed(r)) g_gfx->buffer_update(r->buf, offset, size, data);
}
void d3d11d_buffer_mapped(d3d11_resource *r) { if (r) r->written = 1; }

void d3d11d_texture_write(d3d11_resource *r, uint32_t sub, const uint32_t *box, const void *data, uint32_t row_pitch,
                          uint32_t slice_pitch) {
    if (!g_gfx || !r || !r->tex || !data) return;
    uint32_t levels = max1(r->levels), level = sub % levels, layer = sub / levels;
    uint32_t w = level_size(r->w, level), h = r->dim == D3D11_DIM_TEXTURE1D ? 1 : level_size(r->h, level);
    uint32_t d = r->dim == D3D11_DIM_TEXTURE3D ? level_size(r->depth, level) : 1;
    uint32_t x0 = 0, y0 = 0, z0 = 0, x1 = w, y1 = h, z1 = d;
    if (box) {
        x0 = box[0], y0 = box[1], z0 = box[2], x1 = box[3] < w ? box[3] : w, y1 = box[4] < h ? box[4] : h, z1 = box[5] < d ? box[5] : d;
        if (x0 >= x1 || y0 >= y1 || z0 >= z1) return;
    }
    const uint8_t *p = data;
    for (uint32_t z = z0; z < z1; z++, p += slice_pitch)
        g_gfx->texture_upload(r->tex, (int)level, (int)(r->dim == D3D11_DIM_TEXTURE3D ? z : layer), (int)x0, (int)y0, (int)(x1 - x0),
                              (int)(y1 - y0), p, (int)row_pitch);
}

/* The buffer a binding reads now, and where in it. */
static gfx_buffer buffer_now(d3d11_resource *r, size_t *off) {
    *off = 0;
    if (!r) return 0;
    if (ringed(r)) {
        if (r->ring_frame != g_frame || r->written) {
            gfx_buffer_kind k = (r->bind & D3D11_BIND_CONSTANT_BUFFER_) ? GFX_BUF_UNIFORM
                              : (r->bind & D3D11_BIND_INDEX_BUFFER_) ? GFX_BUF_INDEX : GFX_BUF_VERTEX;
            size_t align = k == GFX_BUF_UNIFORM ? (size_t)(g_caps.uniform_align > 16 ? g_caps.uniform_align : 16) : 16;
            g_gfx->stream(k, r->mem, r->size, align, &r->ring, &r->ring_off);
            r->ring_frame = g_frame, r->written = 0;
        }
        *off = r->ring_off;
        return r->ring;
    }
    if (r->written && r->mem && r->buf) g_gfx->buffer_update(r->buf, 0, r->size, r->mem), r->written = 0;
    return r->buf;
}

/* ---- views ---- */
/* The gfx format a view reads its resource as (0: as it is made). */
static gfx_format view_format(const d3d11_view *v) {
    const d3d11_resource *r = v->res;
    uint32_t dxgi = v->fmt ? v->fmt : r->fmt;
    const d3d11_fmt *f = d3d11_format(dxgi);
    if (!f) return GFX_FMT_NONE;
    if ((r->bind & D3D11_BIND_DEPTH_STENCIL_) && gfx_format_is_depth(texture_format(r->fmt, r->bind))) return GFX_FMT_NONE;
    return (gfx_format)f->tex;
}
int d3d11d_view_create(d3d11_view *v) {
    if (!g_gfx || !v || !v->res) return -1;
    d3d11_resource *r = v->res;
    if (r->dim == D3D11_DIM_BUFFER) {          /* raw and structured: bound by range as storage; typed: a texel view */
        const d3d11_fmt *f = d3d11_format(v->fmt);
        if (v->raw || r->stride || !f || !f->tex || !r->buf) return 0;
        if (!g_caps.texel_buffers) { SAID("typed buffer views (Buffer<T>) are not read by this backend\n"); return 0; }
        uint64_t start = (uint64_t)v->first_elem * f->bytes;
        if (start >= r->size) return -1;
        gfx_view_desc d = { .type = GFX_VIEW_BUFFER, .fmt = (gfx_format)f->tex, .buffer = r->buf, .offset = (size_t)start };
        d.size = v->elems ? (size_t)v->elems * f->bytes : (size_t)(r->size - start);
        if (start + d.size > r->size) d.size = (size_t)(r->size - start);
        v->hw = g_gfx->view_create(&d);
        return v->hw ? 0 : -1;
    }
    if (!r->tex) return -1;
    const d3d11_fmt *f = d3d11_format(v->fmt ? v->fmt : r->fmt);
    if (f && (f->flags & D3D11F_STENCIL_READ)) SAID("views of stencil are read as depth\n");
    gfx_view_desc d;
    memset(&d, 0, sizeof d);
    d.texture = r->tex, d.type = v->vtype, d.fmt = view_format(v);
    d.first_level = (int)v->first_level, d.levels = (int)v->levels, d.first_layer = (int)v->first_layer, d.layers = (int)v->layers;
    if (v->kind == D3D11V_RTV || v->kind == D3D11V_DSV) {
        d.levels = 1, d.layers = 1;
        if (v->layers > 1) SAID("a target view of several layers draws into its first\n");
    }
    v->hw = g_gfx->view_create(&d);
    return v->hw ? 0 : -1;
}
void d3d11d_view_destroy(d3d11_view *v) {
    if (g_gfx && v && v->hw) g_gfx->view_destroy(v->hw), v->hw = 0;
}

/* ---- states ---- */
static uint8_t blend_factor(uint32_t b, int alpha) {
    static const uint8_t f[20] = { GFX_BLEND_ONE, GFX_BLEND_ZERO, GFX_BLEND_ONE, GFX_BLEND_SRC_COLOR, GFX_BLEND_INV_SRC_COLOR,
                                   GFX_BLEND_SRC_ALPHA, GFX_BLEND_INV_SRC_ALPHA, GFX_BLEND_DST_ALPHA, GFX_BLEND_INV_DST_ALPHA,
                                   GFX_BLEND_DST_COLOR, GFX_BLEND_INV_DST_COLOR, GFX_BLEND_SRC_ALPHA_SAT, GFX_BLEND_ONE, GFX_BLEND_ONE,
                                   GFX_BLEND_CONSTANT, GFX_BLEND_INV_CONSTANT, GFX_BLEND_ONE, GFX_BLEND_ZERO, GFX_BLEND_ONE,
                                   GFX_BLEND_ZERO };
    if (b >= 16 && b <= 19) SAID("dual-source blending is not done (SRC1 factors are one or zero)\n");
    uint8_t g = b < 20 ? f[b] : GFX_BLEND_ONE;
    if (alpha) {                               /* an alpha factor that names a colour means its alpha */
        if (g == GFX_BLEND_SRC_COLOR) g = GFX_BLEND_SRC_ALPHA;
        else if (g == GFX_BLEND_INV_SRC_COLOR) g = GFX_BLEND_INV_SRC_ALPHA;
        else if (g == GFX_BLEND_DST_COLOR) g = GFX_BLEND_DST_ALPHA;
        else if (g == GFX_BLEND_INV_DST_COLOR) g = GFX_BLEND_INV_DST_ALPHA;
    }
    return g;
}
static uint8_t blend_op(uint32_t o) { return (uint8_t)(o >= 1 && o <= 5 ? o - 1 : GFX_BLENDOP_ADD); }
static uint8_t compare(uint32_t c) { return (uint8_t)(c >= 1 && c <= 8 ? c - 1 : GFX_CMP_ALWAYS); }
static uint8_t stencil_op(uint32_t o) { return (uint8_t)(o >= 1 && o <= 8 ? o - 1 : GFX_STENCIL_KEEP); }

void d3d11d_blend_decode(d3d11_blend *b, const D3D11_BLEND_DESC_ *d) {
    memset(b, 0, sizeof *b);
    b->a2c = d->AlphaToCoverageEnable != 0, b->each = d->IndependentBlendEnable != 0;
    for (int i = 0; i < 8; i++) {
        const D3D11_RT_BLEND_DESC_ *t = &d->RenderTarget[i];
        b->rt[i].on = t->BlendEnable != 0;
        b->rt[i].src = blend_factor(t->SrcBlend, 0), b->rt[i].dst = blend_factor(t->DestBlend, 0), b->rt[i].op = blend_op(t->BlendOp);
        b->rt[i].src_a = blend_factor(t->SrcBlendAlpha, 1), b->rt[i].dst_a = blend_factor(t->DestBlendAlpha, 1);
        b->rt[i].op_a = blend_op(t->BlendOpAlpha);
        b->rt[i].mask = t->RenderTargetWriteMask & 15;
        if (!b->rt[i].on)                      /* (compared as bytes: the factors of no blend do not matter) */
            b->rt[i].src = b->rt[i].dst = b->rt[i].op = b->rt[i].src_a = b->rt[i].dst_a = b->rt[i].op_a = 0;
    }
}
void d3d11d_depth_decode(d3d11_depth *z, const D3D11_DEPTH_STENCIL_DESC_ *d) {
    memset(z, 0, sizeof *z);
    z->test = d->DepthEnable != 0, z->write = d->DepthWriteMask != 0, z->func = compare(d->DepthFunc);
    z->stencil = d->StencilEnable != 0, z->read = d->StencilReadMask, z->wmask = d->StencilWriteMask;
    const D3D11_STENCILOP_DESC_ *s[2] = { &d->FrontFace, &d->BackFace };
    gfx_stencil_face *o[2] = { &z->front, &z->back };
    for (int i = 0; i < 2; i++)
        o[i]->fail = stencil_op(s[i]->StencilFailOp), o[i]->zfail = stencil_op(s[i]->StencilDepthFailOp),
        o[i]->pass = stencil_op(s[i]->StencilPassOp), o[i]->func = compare(s[i]->StencilFunc);
}
void d3d11d_raster_decode(d3d11_raster *r, const D3D11_RASTERIZER_DESC_ *d) {
    memset(r, 0, sizeof *r);
    r->fill = d->FillMode == 2;                /* D3D11_FILL_WIREFRAME */
    r->cull = d->CullMode == 2 ? 1 : d->CullMode == 3 ? 2 : 0;
    r->ccw = d->FrontCounterClockwise != 0, r->clip = d->DepthClipEnable != 0, r->scissor = d->ScissorEnable != 0;
    r->bias = (float)d->DepthBias, r->clamp = d->DepthBiasClamp, r->slope = d->SlopeScaledDepthBias;
    if (r->clamp != r->clamp) r->clamp = 0.0f;
    if (r->slope != r->slope) r->slope = 0.0f;
}
void d3d11d_sampler_decode(d3d11_sampler *s, const D3D11_SAMPLER_DESC_ *d) {
    gfx_sampler *g = &s->s;
    memset(g, 0, sizeof *g);
    uint32_t f = d->Filter;
    int aniso = (f & 0x40) != 0;               /* D3D11_FILTER_ANISOTROPIC (0x55, 0xD5) */
    g->min = aniso || (f & 0x10) ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST;
    g->mag = aniso || (f & 0x04) ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST;
    g->mip = aniso || (f & 0x01) ? GFX_MIP_LINEAR : GFX_MIP_NEAREST;
    g->aniso = (uint8_t)(aniso && d->MaxAnisotropy > 1 ? (d->MaxAnisotropy > 16 ? 16 : d->MaxAnisotropy) : 1);
    if ((f & 0x180) == 0x80) g->compare = (uint8_t)(1 + compare(d->ComparisonFunc));
    else if (f & 0x100) SAID("minimum and maximum filters are not done (filtered as usual)\n");
    static const uint8_t wrap[6] = { GFX_WRAP_REPEAT, GFX_WRAP_REPEAT, GFX_WRAP_MIRROR, GFX_WRAP_CLAMP, GFX_WRAP_BORDER, GFX_WRAP_MIRROR };
    g->u = wrap[d->AddressU < 6 ? d->AddressU : 0], g->v = wrap[d->AddressV < 6 ? d->AddressV : 0];
    g->w = wrap[d->AddressW < 6 ? d->AddressW : 0];
    if (g->u == GFX_WRAP_BORDER || g->v == GFX_WRAP_BORDER || g->w == GFX_WRAP_BORDER) {
        const float *c = d->BorderColor;     /* the nearest of clear, black and white */
        g->border = c[3] < 0.5f ? GFX_BORDER_CLEAR : c[0] + c[1] + c[2] >= 1.5f ? GFX_BORDER_WHITE : GFX_BORDER_BLACK;
    }
    g->lod_bias = d->MipLODBias == d->MipLODBias ? d->MipLODBias : 0.0f;
    float lo = d->MinLOD > 0.0f ? d->MinLOD : 0.0f, hi = d->MaxLOD < 1000.0f ? d->MaxLOD : 1000.0f;
    if (lo > 0.0f || hi < 1000.0f) g->lod_limits = 1, g->min_lod = lo, g->max_lod = hi > lo ? hi : lo;
}

int d3d11d_layout_resolve(d3d11_input_layout *il) {
    uint32_t next[32] = { 0 };
    int ok = 1;
    for (int i = 0; i < il->n && i < 32; i++) {
        d3d11_elem *e = &il->e[i];
        const d3d11_fmt *f = d3d11_format(e->fmt);
        uint32_t slot = e->slot & 31;
        if (e->offset == 0xFFFFFFFFu) e->offset = next[slot];
        next[slot] = e->offset + (f ? f->bytes : 4);
        if (!f || !f->vf) ok = 0;
    }
    return ok ? 0 : -1;
}

/* ---- shaders ---- */
int d3d11d_shader_create(d3d11_shader *s) {
    if (!s || !s->blob) return -1;
    if (dxbc_parse(s->blob, s->size, &s->sh)) { fprintf(stderr, "[d3d11] a shader does not parse: %s\n", s->sh.why); return -1; }
    static const int stage[] = { [DXBC_PS] = D3D11S_PS, [DXBC_VS] = D3D11S_VS, [DXBC_GS] = D3D11S_GS, [DXBC_HS] = D3D11S_HS,
                                 [DXBC_DS] = D3D11S_DS, [DXBC_CS] = D3D11S_CS };
    s->stage = s->sh.type >= 0 && s->sh.type <= DXBC_CS ? stage[s->sh.type] : D3D11S_PS;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < s->size; i++) h = (h ^ s->blob[i]) * 16777619u;
    s->hash = h, s->nvar = 0;
    return 0;
}
static void forget_shader(gfx_shader h);
void d3d11d_shader_destroy(d3d11_shader *s) {
    if (!s) return;
    for (int i = 0; i < s->nvar; i++) {
        if (!g_gfx || !s->var[i].hw) continue;
        forget_shader(s->var[i].hw);
        if (s->var[i].compute) g_gfx->pipeline_destroy(s->var[i].compute);
        g_gfx->shader_destroy(s->var[i].hw);
    }
    s->nvar = 0;
}
static int typed_buffers(const dxbc_glsl_out *m) {
    for (int i = 0; i < m->npairs; i++) if (m->pair[i].dim == 1) return 1;
    for (int u = 0; u < 8; u++) if ((m->uavs >> u & 1) && m->uav[u].dim == 1) return 1;
    return 0;
}
/* A shader translated for this use (NULL: it cannot be). */
static d3d11_var *variant(d3d11_shader *s, uint32_t bgra, int feeds_gs) {
    if (!s) return NULL;
    for (int i = 0; i < s->nvar; i++)
        if (s->var[i].bgra == bgra && s->var[i].feeds_gs == feeds_gs) return s->var[i].failed ? NULL : &s->var[i];
    d3d11_var *v = &s->var[s->nvar < D3D11_VARS ? s->nvar++ : D3D11_VARS - 1];
    if (v->hw) g_gfx->shader_destroy(v->hw);
    memset(v, 0, sizeof *v);
    v->bgra = bgra, v->feeds_gs = (uint8_t)feeds_gs;
    int st = s->stage < 4 ? s->stage : 0;
    const uint16_t *base = g_caps.binding_base[st];
    dxbc_glsl_opts o = { g_caps.lang11 == GFX_LANG_GLSL_VK450 ? DXBC_GLSL_VK450 : DXBC_GLSL_ES320, g_caps.flip_y, g_caps.z_minus1, feeds_gs,
                         base[GFX_RES_UNIFORM - 1], base[GFX_RES_SAMPLED - 1], base[GFX_RES_IMAGE - 1], base[GFX_RES_STORAGE - 1], bgra };
    if (dxbc_glsl(&s->sh, &o, &v->meta)) {
        fprintf(stderr, "[d3d11] shader %08x is not translated: %s\n", s->hash, v->meta.why);
        v->failed = 1;
        return NULL;
    }
    if (typed_buffers(&v->meta) && !g_caps.texel_buffers) {
        fprintf(stderr, "[d3d11] shader %08x reads a typed buffer (Buffer<T>), which this backend does not: not drawn\n", s->hash);
        free(v->meta.glsl), v->meta.glsl = NULL, v->failed = 1;
        return NULL;
    }
    if (g_dump) {
        static const char *const ext[] = { "vert", "frag", "geom", "comp", "tesc", "tese" };
        char path[512];
        snprintf(path, sizeof path, "%s/%08x.%u.%d.%s", g_dump, s->hash, bgra, feeds_gs, ext[s->stage < 6 ? s->stage : 0]);
        FILE *f = fopen(path, "w");
        if (f) fputs(v->meta.glsl, f), fclose(f);
    }
    v->hw = g_gfx->shader_create((gfx_stage)st, v->meta.glsl);
    free(v->meta.glsl), v->meta.glsl = NULL;
    if (!v->hw) {
        fprintf(stderr, "[d3d11] shader %08x's translation was refused: %s\n", s->hash, g_gfx->last_error ? g_gfx->last_error() : "");
        v->failed = 1;
        return NULL;
    }
    return v;
}
/* The fragment shader of a draw without one (depth alone). */
static gfx_shader null_fs(void) {
    static gfx_shader h;
    if (!h) h = g_gfx->shader_create(GFX_STAGE_FRAGMENT, g_caps.lang11 == GFX_LANG_GLSL_VK450 ? "#version 450\nvoid main() {}\n"
                                                                                               : "#version 320 es\nvoid main() {}\n");
    return h;
}

/* ---- layouts: what a draw's stages name ---- */
static int view_type_of(int dim) {             /* a resource dimension (dxbc's numbering) as a view type */
    switch (dim) {
    case 1: return GFX_VIEW_BUFFER;
    case 5: return GFX_VIEW_3D;
    case 6: return GFX_VIEW_CUBE;
    case 7: case 8: case 9: return GFX_VIEW_2D_ARRAY;
    case 10: return GFX_VIEW_CUBE_ARRAY;
    default: return GFX_VIEW_2D;
    }
}
static void layout_add(gfx_layout_desc *d, int binding, int kind, int stage, int dim, int shadow, int integer) {
    for (int i = 0; i < d->n; i++)
        if (d->r[i].binding == binding && d->r[i].kind == kind) { d->r[i].stages |= (uint8_t)(1u << stage); return; }
    if (d->n >= GFX_MAX_RESOURCES) { SAID("a draw names more than %d resources\n", GFX_MAX_RESOURCES); return; }
    gfx_resource *r = &d->r[d->n++];
    memset(r, 0, sizeof *r);
    r->binding = (uint16_t)binding, r->kind = (uint8_t)kind, r->stages = (uint8_t)(1u << stage);
    r->dim = (uint8_t)dim, r->shadow = (uint8_t)shadow, r->integer = (uint8_t)integer;
}
static void layout_stage(gfx_layout_desc *d, int stage, const d3d11_var *v) {
    if (!v) return;
    const dxbc_glsl_out *m = &v->meta;
    const uint16_t *base = g_caps.binding_base[stage];
    for (int n = 0; n < 14; n++)
        if (m->cbs >> n & 1) layout_add(d, base[GFX_RES_UNIFORM - 1] + n, GFX_RES_UNIFORM, stage, 0, 0, 0);
    for (int i = 0; i < m->npairs; i++)
        layout_add(d, base[GFX_RES_SAMPLED - 1] + i, GFX_RES_SAMPLED, stage, view_type_of(m->pair[i].dim), m->pair[i].cmp, m->pair[i].ret);
    for (int u = 0; u < 8; u++)
        if (m->uavs >> u & 1) layout_add(d, base[GFX_RES_IMAGE - 1] + u, GFX_RES_IMAGE, stage, view_type_of(m->uav[u].dim), 0, m->uav[u].ret);
    for (int i = 0; i < m->nbufs; i++) layout_add(d, base[GFX_RES_STORAGE - 1] + i, GFX_RES_STORAGE, stage, 0, 0, 0);
}
#define LAYOUTS 1024
typedef struct { gfx_shader vs, fs, gs; int cs; gfx_layout l; } layout_key;
static layout_key g_layouts[LAYOUTS];
static uint32_t layout_slot(gfx_shader a, gfx_shader b, gfx_shader c, int cs) {
    return (a * 2654435761u ^ b * 40503u ^ c * 97u ^ (cs ? 0x5bd1e995u : 0)) & (LAYOUTS - 1);
}
static void layout_keep(const layout_key *k) {
    uint32_t at = layout_slot(k->vs, k->fs, k->gs, k->cs);
    for (int n = 0; n < LAYOUTS; n++, at = (at + 1) & (LAYOUTS - 1))
        if (!g_layouts[at].l) { g_layouts[at] = *k; return; }
}
static gfx_layout layout_for(const d3d11_var *vs, const d3d11_var *ps, const d3d11_var *gs, const d3d11_var *cs) {
    gfx_shader a = vs ? vs->hw : cs ? cs->hw : 0, b = ps ? ps->hw : 0, c = gs ? gs->hw : 0;
    uint32_t at = layout_slot(a, b, c, cs != NULL);
    for (int k = 0; k < LAYOUTS; k++, at = (at + 1) & (LAYOUTS - 1)) {
        const layout_key *e = &g_layouts[at];
        if (!e->l) break;
        if (e->vs == a && e->fs == b && e->gs == c && e->cs == (cs != NULL)) return e->l;
    }
    static gfx_layout_desc d;
    d.n = 0;
    if (cs) layout_stage(&d, GFX_STAGE_COMPUTE, cs);
    layout_stage(&d, GFX_STAGE_VERTEX, vs), layout_stage(&d, GFX_STAGE_FRAGMENT, ps), layout_stage(&d, GFX_STAGE_GEOMETRY, gs);
    gfx_layout l = g_gfx->layout_create(&d);
    if (l) { layout_key k = { a, b, c, cs != NULL, l }; layout_keep(&k); }
    return l;
}

/* ---- pipelines, found again by content ---- */
#define PIPES 4096
static struct { gfx_pipeline_desc d; gfx_pipeline h; } *g_pipes;
static int g_npipes;
static uint64_t desc_hash(const gfx_pipeline_desc *d) {
    const uint8_t *p = (const uint8_t *)d;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof *d; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static int32_t g_ptable[PIPES * 2];            /* open addressing: index + 1 */
static gfx_pipeline pipeline_for(const gfx_pipeline_desc *d) {
    if (!g_pipes && !(g_pipes = calloc(PIPES, sizeof *g_pipes))) return g_gfx->pipeline_create(d);
    uint32_t at = (uint32_t)desc_hash(d) & (PIPES * 2 - 1);
    for (; g_ptable[at]; at = (at + 1) & (PIPES * 2 - 1))
        if (!memcmp(&g_pipes[g_ptable[at] - 1].d, d, sizeof *d)) return g_pipes[g_ptable[at] - 1].h;
    gfx_pipeline h = g_gfx->pipeline_create(d);
    if (!h) return 0;
    if (g_npipes < PIPES) g_pipes[g_npipes].d = *d, g_pipes[g_npipes].h = h, g_ptable[at] = ++g_npipes;
    else SAID("more than %d pipelines: the rest are looked up by the backend\n", PIPES);
    return h;
}
/* A shader that goes takes its pipelines and layouts with it: the backend
 * may give its handle to another. The tables are made again without them. */
static void forget_shader(gfx_shader h) {
    if (!h) return;
    static layout_key keep[LAYOUTS];
    int nk = 0;
    for (int i = 0; i < LAYOUTS; i++)
        if (g_layouts[i].l && g_layouts[i].vs != h && g_layouts[i].fs != h && g_layouts[i].gs != h) keep[nk++] = g_layouts[i];
    memset(g_layouts, 0, sizeof g_layouts);
    for (int i = 0; i < nk; i++) layout_keep(&keep[i]);
    if (!g_pipes) return;
    int n = 0;
    for (int i = 0; i < g_npipes; i++) {
        const gfx_pipeline_desc *d = &g_pipes[i].d;
        if (d->vs == h || d->fs == h || d->gs == h) { g_gfx->pipeline_destroy(g_pipes[i].h); continue; }
        g_pipes[n++] = g_pipes[i];
    }
    g_npipes = n;
    memset(g_ptable, 0, sizeof g_ptable);
    for (int i = 0; i < n; i++) {
        uint32_t at = (uint32_t)desc_hash(&g_pipes[i].d) & (PIPES * 2 - 1);
        while (g_ptable[at]) at = (at + 1) & (PIPES * 2 - 1);
        g_ptable[at] = i + 1;
    }
}

/* ---- binding ---- */
static const gfx_sampler *default_sampler(void) {      /* Direct3D 11's: linear, clamped, every level */
    static gfx_sampler s = { GFX_FILTER_LINEAR, GFX_FILTER_LINEAR, GFX_MIP_LINEAR, GFX_WRAP_CLAMP, GFX_WRAP_CLAMP, 1, GFX_WRAP_CLAMP };
    return &s;
}
static void bind_buffer_view(int binding, const d3d11_view *v) {
    if (!v || !v->res || v->res->dim != D3D11_DIM_BUFFER) { g_gfx->bind_storage(binding, 0, 0, 0); return; }
    d3d11_resource *r = v->res;
    size_t off;
    gfx_buffer b = buffer_now(r, &off);
    uint32_t elem = v->raw ? 4 : r->stride ? r->stride : 4;
    const d3d11_fmt *f = d3d11_format(v->fmt);
    if (!v->raw && !r->stride && f) elem = f->bytes;
    uint64_t start = (uint64_t)v->first_elem * elem, size = (uint64_t)(v->elems ? v->elems : (r->size - start) / elem) * elem;
    if (start >= r->size) { g_gfx->bind_storage(binding, 0, 0, 0); return; }
    if (start + size > r->size) size = r->size - start;
    g_gfx->bind_storage(binding, b, off + (size_t)start, (size_t)size);
}
static void bind_stage(const d3d11_state *st, int stage, const d3d11_var *v) {
    if (!v) return;
    const dxbc_glsl_out *m = &v->meta;
    const uint16_t *base = g_caps.binding_base[stage];
    for (int n = 0; n < 14; n++) {
        if (!(m->cbs >> n & 1)) continue;
        d3d11_resource *r = st->cb[stage][n].b;
        size_t off = 0;
        gfx_buffer b = buffer_now(r, &off);
        size_t start = (size_t)st->cb[stage][n].first * 16, size = r ? r->size : 0;
        if (r && st->cb[stage][n].count) size = (size_t)st->cb[stage][n].count * 16;
        if (r && start + size > r->size) size = start < r->size ? r->size - start : 0;
        if (size > 65536) size = 65536;
        g_gfx->bind_uniform(base[GFX_RES_UNIFORM - 1] + n, size ? b : 0, off + start, size);
    }
    for (int i = 0; i < m->npairs; i++) {
        const d3d11_view *t = st->srv[stage][m->pair[i].t & 127];
        const d3d11_sampler *s = m->pair[i].s == 0xFF ? NULL : st->smp[stage][m->pair[i].s & 15];
        if (t && t->res && t->res->dim == D3D11_DIM_BUFFER) { size_t o; buffer_now(t->res, &o); }   /* (what the CPU wrote, sent) */
        g_gfx->bind_sampled(base[GFX_RES_SAMPLED - 1] + i, t && t->res ? t->hw : 0, s ? &s->s : default_sampler());
    }
    d3d11_view *const *uav = stage == GFX_STAGE_COMPUTE ? st->cs_uav : st->uav;
    for (int u = 0; u < 8; u++)
        if (m->uavs >> u & 1) g_gfx->bind_image(base[GFX_RES_IMAGE - 1] + u, uav[u] ? uav[u]->hw : 0);
    for (int i = 0; i < m->nbufs; i++)
        bind_buffer_view(base[GFX_RES_STORAGE - 1] + i, m->buf[i].uav ? uav[m->buf[i].reg & 7] : st->srv[stage][m->buf[i].reg & 127]);
}

/* ---- draws ---- */
static const d3d11_raster g_raster0 = { 0, 2, 0, 1, 0, 0.0f, 0.0f, 0.0f };      /* solid, back faces culled, clipped */
static const d3d11_depth g_depth0 = { 1, 1, GFX_CMP_LESS, 0, 255, 255,
                                      { GFX_STENCIL_KEEP, GFX_STENCIL_KEEP, GFX_STENCIL_KEEP, GFX_CMP_ALWAYS },
                                      { GFX_STENCIL_KEEP, GFX_STENCIL_KEEP, GFX_STENCIL_KEEP, GFX_CMP_ALWAYS } };
static d3d11_blend g_blend0;                   /* no blend, every channel written (mask set at first use) */

static int same_name(const char *a, const char *b) {     /* semantics: ASCII, case ignored */
    for (;; a++, b++) {
        int x = *a >= 'a' && *a <= 'z' ? *a - 32 : *a, y = *b >= 'a' && *b <= 'z' ? *b - 32 : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}
/* The input layout's elements the vertex shader reads, as attributes. */
static void attributes(const d3d11_state *st, const d3d11_shader *vs, gfx_pipeline_desc *pd, uint32_t *bgra) {
    const d3d11_input_layout *il = st->il;
    *bgra = 0;
    if (!il) return;
    for (int i = 0; i < il->n && i < 32; i++) {
        const d3d11_elem *e = &il->e[i];
        const dxbc_sig *s = NULL;
        for (int k = 0; k < vs->sh.nin; k++) {
            const dxbc_sig *x = &vs->sh.in[k];
            if (!x->sysval && x->index == e->index && same_name(x->name, e->name)) { s = x; break; }
        }
        if (!s) continue;                      /* (an element the shader does not read) */
        const d3d11_fmt *f = d3d11_format(e->fmt);
        if (!f || !f->vf) { SAID("vertex data of DXGI format %u is not read\n", e->fmt); continue; }
        if (e->slot >= GFX_MAX_STREAMS) { SAID("vertex buffer slots past %d are not read\n", GFX_MAX_STREAMS - 1); continue; }
        if (pd->nattribs >= GFX_MAX_ATTRIBS) break;
        gfx_attrib *a = &pd->attrib[pd->nattribs++];
        a->location = (uint8_t)s->reg, a->format = (uint8_t)(f->vf - 1), a->stream = (uint8_t)e->slot, a->offset = (uint16_t)e->offset;
        if ((f->flags & D3D11F_BGRA) && s->reg < 32) *bgra |= 1u << s->reg;
        pd->stride[e->slot] = (uint16_t)st->vb[e->slot].stride;
        if (e->per_instance) {
            if (e->step == 0) pd->stride[e->slot] = 0;            /* one element for every instance */
            else pd->per_instance |= (uint16_t)(1u << e->slot);
            if (e->step > 1) SAID("instance data stepping every %u instances is read every instance\n", e->step);
        }
    }
}
static int primitive(int topo, int *cls) {
    switch (topo) {
    case D3D11_TOPO_POINTLIST: *cls = GFX_TOPO_POINTS; return GFX_PRIM_POINTS;
    case D3D11_TOPO_LINELIST: *cls = GFX_TOPO_LINES; return GFX_PRIM_LINES;
    case D3D11_TOPO_LINESTRIP: *cls = GFX_TOPO_LINES; return GFX_PRIM_LINE_STRIP;
    case D3D11_TOPO_TRIANGLELIST: *cls = GFX_TOPO_TRIANGLES; return GFX_PRIM_TRIANGLES;
    case D3D11_TOPO_TRIANGLESTRIP: *cls = GFX_TOPO_TRIANGLES; return GFX_PRIM_TRIANGLE_STRIP;
    default: return -1;
    }
}
/* The raster, blend, depth and stencil states, and the targets' formats. */
static int fixed_state(const d3d11_state *st, gfx_pipeline_desc *pd) {
    const d3d11_raster *r = st->rs ? st->rs : &g_raster0;
    const d3d11_depth *z = st->ds ? st->ds : &g_depth0;
    const d3d11_blend *b = st->bs ? st->bs : &g_blend0;
    if (!st->bs && !g_blend0.rt[0].mask) for (int i = 0; i < 8; i++) g_blend0.rt[i].mask = 15;
    /* culling: what the guest's screen shows clockwise or counter-clockwise */
    pd->cull = r->cull == 0 ? GFX_CULL_NONE : ((r->cull == 2) ^ r->ccw) ? GFX_CULL_CCW : GFX_CULL_CW;
    pd->fill = r->fill && g_caps.wireframe;
    pd->depth_clamp = !r->clip && g_caps.depth_clamp;
    /* targets */
    int nt = st->nrtv;
    while (nt > 0 && !st->rtv[nt - 1]) nt--;
    if (nt > g_caps.max_targets) { SAID("%d targets: the backend draws into %d\n", nt, g_caps.max_targets); nt = g_caps.max_targets; }
    if (nt > GFX_MAX_TARGETS) nt = GFX_MAX_TARGETS;
    pd->ntargets = (uint8_t)nt;
    for (int i = 0; i < nt; i++) {
        const d3d11_view *v = st->rtv[i];
        gfx_format f = v ? view_format(v) : GFX_FMT_NONE;
        if (v && !f) f = texture_format(v->res->fmt, v->res->bind);
        pd->color_fmt[i] = (uint8_t)(f ? f : GFX_FMT_RGBA8);
        pd->write_mask[i] = b->rt[b->each ? i : 0].mask;
    }
    const d3d11_view *dv = st->dsv;
    pd->depth_fmt = (uint8_t)(dv ? texture_format(dv->res->fmt, dv->res->bind) : GFX_FMT_NONE);
    if (!nt && !pd->depth_fmt) return -1;      /* (nothing to draw into) */
    /* blend */
    pd->blend = b->rt[0].on, pd->src = b->rt[0].src, pd->dst = b->rt[0].dst, pd->op = b->rt[0].op;
    pd->src_a = b->rt[0].src_a, pd->dst_a = b->rt[0].dst_a, pd->op_a = b->rt[0].op_a;
    if (b->each && nt > 1) {
        if (!g_caps.blend_each) SAID("each target's own blend is not done here: all blend as the first\n");
        else {
            pd->blend_each = 1;
            for (int i = 1; i < nt; i++) {
                pd->more[i - 1].blend = b->rt[i].on, pd->more[i - 1].src = b->rt[i].src, pd->more[i - 1].dst = b->rt[i].dst;
                pd->more[i - 1].op = b->rt[i].op, pd->more[i - 1].src_a = b->rt[i].src_a, pd->more[i - 1].dst_a = b->rt[i].dst_a;
                pd->more[i - 1].op_a = b->rt[i].op_a;
            }
        }
    }
    pd->alpha_to_coverage = b->a2c;
    /* depth and stencil: Direct3D's front face is clockwise unless the rasterizer says otherwise */
    if (pd->depth_fmt) {
        pd->depth_test = z->test, pd->depth_write = z->test && z->write && !(dv->flags & D3D11_DSV_READ_ONLY_DEPTH_);
        pd->depth_func = z->test ? z->func : 0;
        if (z->stencil && gfx_format_has_stencil((gfx_format)pd->depth_fmt)) {
            pd->stencil = 1;
            pd->front = r->ccw ? z->back : z->front, pd->back = r->ccw ? z->front : z->back;
            pd->stencil_read = z->read, pd->stencil_write = dv->flags & D3D11_DSV_READ_ONLY_STENCIL_ ? 0 : z->wmask;
        }
        pd->depth_bias = r->bias, pd->depth_bias_slope = r->slope, pd->depth_bias_clamp = g_caps.depth_bias_clamp ? r->clamp : 0.0f;
    }
    return 0;
}
/* Targets, viewport, scissor, blend colour and stencil reference. */
static void dynamic_state(const d3d11_state *st, const gfx_pipeline_desc *pd) {
    gfx_view cv[GFX_MAX_TARGETS] = { 0 };
    for (int i = 0; i < pd->ntargets; i++) cv[i] = st->rtv[i] ? st->rtv[i]->hw : 0;
    g_gfx->set_target_views(cv, pd->ntargets, st->dsv ? st->dsv->hw : 0);
    if (st->nvp > 0) {
        if (st->nvp > 1) SAID("one viewport is drawn with (of %d)\n", st->nvp);
        g_gfx->set_viewport((int)(st->vp[0].x + 0.5f), (int)(st->vp[0].y + 0.5f), (int)(st->vp[0].w + 0.5f), (int)(st->vp[0].h + 0.5f),
                            st->vp[0].zmin, st->vp[0].zmax);
    } else {                                   /* (none set: the first target's whole) */
        const d3d11_view *v = st->rtv[0] ? st->rtv[0] : st->dsv;
        g_gfx->set_viewport(0, 0, v ? (int)level_size(v->res->w, v->first_level) : 1, v ? (int)level_size(v->res->h, v->first_level) : 1, 0.0f, 1.0f);
    }
    const d3d11_raster *r = st->rs ? st->rs : &g_raster0;
    if (r->scissor && st->nsc > 0) g_gfx->set_scissor(1, st->sc[0].l, st->sc[0].t, st->sc[0].r - st->sc[0].l, st->sc[0].b - st->sc[0].t);
    else g_gfx->set_scissor(0, 0, 0, 0, 0);
    g_gfx->set_blend_color(st->blend_factor);
    g_gfx->set_stencil_ref(st->stencil_ref & 255);
}

void d3d11d_draw(const d3d11_state *st, const d3d11_call *c) {
    if (!g_gfx || !st || !c || !c->count) return;
    d3d11_shader *vs = st->sh[D3D11S_VS], *ps = st->sh[D3D11S_PS], *gs = st->sh[D3D11S_GS];
    if (!vs) return;
    if (st->sh[D3D11S_HS] || st->sh[D3D11S_DS]) { SAID("tessellation (hull and domain shaders) is not drawn yet\n"); return; }
    if (gs && !g_caps.geometry) { SAID("geometry shaders are not drawn by this backend\n"); return; }
    int cls, prim = primitive(st->topology, &cls);
    if (prim < 0) { SAID("primitive topology %d is not drawn\n", st->topology); return; }
    gfx_pipeline_desc pd;
    memset(&pd, 0, sizeof pd);
    uint32_t bgra;
    attributes(st, vs, &pd, &bgra);
    d3d11_var *vv = variant(vs, bgra, gs != NULL), *pv = ps ? variant(ps, 0, 0) : NULL, *gv = gs ? variant(gs, 0, 0) : NULL;
    if (!vv || (ps && !pv) || (gs && !gv)) return;
    pd.vs = vv->hw, pd.fs = pv ? pv->hw : null_fs(), pd.gs = gv ? gv->hw : 0;
    if (!pd.fs) return;
    pd.layout = layout_for(vv, pv, gv, NULL);
    pd.topology = (uint8_t)cls;
    if (fixed_state(st, &pd) != 0) return;
    gfx_pipeline p = pipeline_for(&pd);
    if (!p) return;
    dynamic_state(st, &pd);
    g_gfx->set_pipeline(p);
    bind_stage(st, GFX_STAGE_VERTEX, vv), bind_stage(st, GFX_STAGE_FRAGMENT, pv), bind_stage(st, GFX_STAGE_GEOMETRY, gv);
    gfx_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.prim = (uint8_t)prim;
    for (int a = 0; a < pd.nattribs; a++) {
        int s = pd.attrib[a].stream;
        if (dd.vb[s]) continue;
        size_t off;
        dd.vb[s] = buffer_now(st->vb[s].b, &off);
        int64_t at = (int64_t)off + st->vb[s].offset;
        /* the base vertex and the first instance move where each stream begins */
        if (pd.per_instance >> s & 1) at += (int64_t)c->first_instance * pd.stride[s];
        else if (c->indexed) at += (int64_t)c->base_vertex * pd.stride[s];
        if (at < 0) { SAID("a draw starts before its vertex buffer (a negative base vertex): not drawn\n"); return; }
        dd.vb_offset[s] = (size_t)at;
    }
    if (c->indexed) {
        size_t off;
        dd.ib = buffer_now(st->ib, &off);
        if (!dd.ib) return;
        dd.index_size = st->ib_fmt == DXGI_FMT_R16_UINT ? 2 : 4;
        dd.ib_offset = off + st->ib_offset + (size_t)c->first * dd.index_size;
    } else dd.first = (int)c->first;
    dd.count = (int)c->count, dd.instances = (int)c->instances;
    g_gfx->draw(&dd);
}

void d3d11d_dispatch(const d3d11_state *st, uint32_t x, uint32_t y, uint32_t z) {
    if (!g_gfx || !st || !x || !y || !z) return;
    if (!g_caps.compute) { SAID("compute shaders are not run by this backend\n"); return; }
    d3d11_var *v = variant(st->sh[D3D11S_CS], 0, 0);
    if (!v) return;
    if (!v->compute) v->compute = g_gfx->compute_create(v->hw, layout_for(NULL, NULL, NULL, v));
    if (!v->compute) return;
    bind_stage(st, GFX_STAGE_COMPUTE, v);
    g_gfx->dispatch(v->compute, x, y, z);
}

/* ---- clears, copies, presents ---- */
void d3d11d_clear_rtv(d3d11_view *v, const float rgba[4]) {
    if (!g_gfx || !v || !v->hw) return;
    g_gfx->set_target_views(&v->hw, 1, 0);
    g_gfx->clear(GFX_CLEAR_COLOR, rgba, 0.0f, 0, 0, 0, (int)level_size(v->res->w, v->first_level), (int)level_size(v->res->h, v->first_level));
}
void d3d11d_clear_dsv(d3d11_view *v, unsigned flags, float depth, uint8_t stencil) {
    if (!g_gfx || !v || !v->hw) return;
    static const float none[4];
    g_gfx->set_target_views(NULL, 0, v->hw);
    unsigned f = (flags & D3D11_CLEAR_DEPTH_ ? GFX_CLEAR_DEPTH : 0) | (flags & D3D11_CLEAR_STENCIL_ ? GFX_CLEAR_STENCIL : 0);
    if (f) g_gfx->clear(f, none, depth, stencil, 0, 0, (int)level_size(v->res->w, v->first_level), (int)level_size(v->res->h, v->first_level));
}
void d3d11d_copy(d3d11_resource *to, uint32_t tsub, uint32_t x, uint32_t y, uint32_t z, d3d11_resource *from, uint32_t fsub,
                 const uint32_t *box) {
    if (!g_gfx || !to || !from) return;
    if (to->dim == D3D11_DIM_BUFFER || from->dim == D3D11_DIM_BUFFER) {
        uint32_t a = box ? box[0] : 0, b = box ? box[3] : from->size;
        if (to->dim != D3D11_DIM_BUFFER || from->dim != D3D11_DIM_BUFFER || b <= a || a >= from->size || x >= to->size) return;
        if (b > from->size) b = from->size;
        if (b - a > to->size - x) b = a + (to->size - x);
        if (from->mem) { d3d11d_buffer_write(to, x, b - a, from->mem + a); return; }   /* the CPU's copy is the truth */
        size_t off;
        gfx_buffer fb = buffer_now(from, &off);
        if (!fb) return;
        if (to->buf && g_gfx->buffer_copy) g_gfx->buffer_copy(fb, off + a, to->buf, x, b - a);
        else if (to->mem && g_gfx->buffer_read) {      /* to a staging buffer: read back, waiting for the GPU */
            if (g_gfx->buffer_read(fb, off + a, b - a, to->mem + x) != 0) SAID("a buffer was not read back\n");
        } else SAID("buffer copies on the GPU are not done by this backend\n");
        return;
    }
    if (!to->tex || !from->tex) { SAID("copies to and from staging textures are not done yet\n"); return; }
    uint32_t fl = fsub % max1(from->levels), fa = fsub / max1(from->levels), tl = tsub % max1(to->levels), ta = tsub / max1(to->levels);
    uint32_t w = level_size(from->w, fl), h = level_size(from->h, fl), d = from->dim == D3D11_DIM_TEXTURE3D ? level_size(from->depth, fl) : 1;
    uint32_t x0 = 0, y0 = 0, z0 = 0;
    if (box) x0 = box[0], y0 = box[1], z0 = box[2], w = box[3] - box[0], h = box[4] - box[1], d = box[5] - box[2];
    for (uint32_t k = 0; k < d; k++)
        g_gfx->texture_copy(from->tex, (int)fl, (int)(from->dim == D3D11_DIM_TEXTURE3D ? z0 + k : fa), (int)x0, (int)y0, to->tex, (int)tl,
                            (int)(to->dim == D3D11_DIM_TEXTURE3D ? z + k : ta), (int)x, (int)y, (int)w, (int)h);
}
void d3d11d_generate_mips(d3d11_resource *r) {
    if (!g_gfx || !r || !r->tex) return;
    if (g_gfx->generate_mips) g_gfx->generate_mips(r->tex);
    else SAID("GenerateMips is not done by this backend\n");
}
/* What the GPU drew into a subresource (a box of it: left, top, front, right, bottom, back),
 * read back into rows of row_pitch and slices of slice_pitch, waiting for the GPU. */
int d3d11d_texture_read(d3d11_resource *r, uint32_t sub, const uint32_t *box, uint8_t *out, uint32_t row_pitch, uint32_t slice_pitch) {
    if (!g_gfx || !r || !r->tex || !g_gfx->texture_read_raw) return -1;
    uint32_t levels = max1(r->levels), level = sub % levels, layer = sub / levels;
    uint32_t w = level_size(r->w, level), h = r->dim == D3D11_DIM_TEXTURE1D ? 1 : level_size(r->h, level);
    uint32_t d = r->dim == D3D11_DIM_TEXTURE3D ? level_size(r->depth, level) : 1;
    uint32_t x0 = 0, y0 = 0, z0 = 0, x1 = w, y1 = h, z1 = d;
    if (box) x0 = box[0], y0 = box[1], z0 = box[2], x1 = box[3] < w ? box[3] : w, y1 = box[4] < h ? box[4] : h, z1 = box[5] < d ? box[5] : d;
    if (x0 >= x1 || y0 >= y1 || z0 >= z1) return -1;
    for (uint32_t z = z0; z < z1; z++)
        if (g_gfx->texture_read_raw(r->tex, (int)level, (int)(r->dim == D3D11_DIM_TEXTURE3D ? z : layer), (int)x0, (int)y0, (int)(x1 - x0),
                                    (int)(y1 - y0), out + (size_t)(z - z0) * slice_pitch, (int)row_pitch) != 0) {
            SAID("a texture of gfx format %d was not read back\n", (int)texture_format(r->fmt, r->bind));
            return -1;
        }
    return 0;
}

/* ClearUnorderedAccessView*: a texture view's texels, or a buffer view's range (its first word, a typed one's). */
void d3d11d_clear_uav(d3d11_view *v, const uint32_t bits[4]) {
    if (!g_gfx || !v || !v->res) return;
    d3d11_resource *r = v->res;
    if (r->dim != D3D11_DIM_BUFFER) { if (v->hw && g_gfx->clear_image) g_gfx->clear_image(v->hw, bits); return; }
    if (!r->buf || !g_gfx->fill_buffer) return;
    const d3d11_fmt *f = d3d11_format(v->fmt);
    uint32_t elem = v->raw ? 4 : r->stride ? r->stride : f ? f->bytes : 4;
    uint64_t start = (uint64_t)v->first_elem * elem, size = (uint64_t)(v->elems ? v->elems : (r->size - start) / elem) * elem;
    if (start >= r->size) return;
    if (start + size > r->size) size = r->size - start;
    if (f && f->bytes > 4 && !v->raw && !r->stride) SAID("a typed buffer of several words is cleared with the first word\n");
    g_gfx->fill_buffer(r->buf, (size_t)start, (size_t)size, bits[0]);
}

/* ---- queries: occlusion counts through the backend ---- */
uint32_t d3d11d_query_new(void) { return g_gfx && g_caps.queries && g_gfx->query_create ? g_gfx->query_create() : 0; }
void d3d11d_query_begin(uint32_t q) { if (g_gfx && q) g_gfx->query_begin(q); }
void d3d11d_query_end(uint32_t q) { if (g_gfx && q) g_gfx->query_end(q); }
int d3d11d_query_result(uint32_t q, uint64_t *samples, int flush) {
    *samples = 0;
    if (!g_gfx || !q) { *samples = 1u << 20; return 1; }       /* (none: everything is seen) */
    if (!g_gfx->query_result(q, samples, flush)) return 0;
    if (!g_caps.query_exact && *samples) *samples = 1u << 20;   /* (some passed, not how many) */
    return 1;
}
void d3d11d_query_free(uint32_t q) { if (g_gfx && q) g_gfx->query_destroy(q); }

void d3d11d_present(d3d11_resource *back, int sync_interval) {
    if (!g_gfx) return;
    if (back && back->tex) g_gfx->present(back->tex, (int)back->w, (int)back->h, sync_interval > 0);
    g_frame++;
    if (g_log) fprintf(stderr, "[d3d11] frame %u: %d pipelines\n", g_frame, g_npipes);
}
#endif /* HLE_WITH_D3D11 */
