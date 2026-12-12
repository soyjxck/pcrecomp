/*
 * d3d9_draw.c — the Direct3D 9 state of d3d9.c, drawn through a gfx backend
 * (runtime/gfx/gfx.h: OpenGL ES 3 or Vulkan).
 *
 * Fixed-function vertex processing and the eight texture stages are
 * programs written from the state a draw is made with and kept by that
 * state; a vertex or pixel shader is its translation (d3d9_sm.c) between a
 * head and a tail written here. They are written in the backend's shader
 * language (gfx_caps.lang), and end with what its clip space needs
 * (gfx_caps.flip_y, .z_minus1) besides the half pixel between Direct3D's
 * pixel centres and everyone else's.
 *
 * A draw's state becomes a pipeline (programs, vertex layout and the fixed
 * state), a few dynamic states (targets, viewport, scissor, blend colour,
 * stencil reference), two blocks of constants (vertex and pixel, as vec4s)
 * and up to eight textures. What did not change since the draw before is
 * not said again.
 */
#ifdef HLE_WITH_D3D9
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d9_priv.h"

const char *hle_d3d9_title = "Direct3D";
const char *volatile hle_d3d9_doing = "nothing";       /* what the drawing half is in the middle of, for a watchdog */
#define DOING(what) (hle_d3d9_doing = (what))
int hle_d3d9_vsync;
int hle_d3d9_stream = 1, hle_d3d9_read_quarter, hle_d3d9_upload = 2;
int hle_d3d9_pictures = 512;

static const gfx_backend *g_gfx;
static gfx_caps g_caps;
static int g_trace;
static unsigned g_census_frame;                /* HLE_D3D9_CENSUS: every so many frames, one whose draws are counted */
static int g_fills_said = 4000;                /* HLE_D3D9_FILLS=N: fills written to the log so far; below 0, still to pass over */
static unsigned long g_draws;

const gfx_backend *d3d9_draw_backend(void) { return g_gfx; }
static void on_leave(int waiting) { if (g_gfx) g_gfx->leave(waiting); }

/* The backend: hle_d3d9_renderer (a host's setting), else HLE_D3D9_RENDERER,
 * else OpenGL ES; one that does not open gives way to OpenGL ES, in a build
 * that has it.
 *
 * hle_d3d9_host_window: the device's window (CreateDevice's, an HWND of the
 * host's own on a Windows host) is the one drawn into; the backend makes no
 * window of its own. */
const char *hle_d3d9_renderer;
int hle_d3d9_host_window;
const char *hle_d3d9_cache_dir;
static const gfx_backend *backend_named(const char *want) {
#ifdef GFX_WITH_VULKAN
    if (want && !strcmp(want, "vulkan")) return &gfx_vulkan;
#endif
#ifdef GFX_WITH_D3D12
    if (want && !strcmp(want, "d3d12")) return &gfx_d3d12;
#endif
    if (want && strcmp(want, "gles")) fprintf(stderr, "[d3d9] renderer %s is not in this build\n", want);
    return &gfx_gles;
}
int d3d9_draw_open(int w, int h, int headless) {
    const char *want = hle_d3d9_renderer ? hle_d3d9_renderer : getenv("HLE_D3D9_RENDERER");
    const gfx_backend *g = backend_named(want);
#ifdef GFX_NO_GLES
    if (g == &gfx_gles) g = backend_named(want = "vulkan");   /* none named, or one not in this build: the one such a build is sure to have */
#endif
    gfx_open_desc d = { hle_d3d9_title, w, h, headless, hle_d3d9_stream, hle_d3d9_read_quarter };
    d.window = hle_d3d9_host_window && !headless ? (void *)(uintptr_t)d3d9.window : NULL;
    d.cache_dir = hle_d3d9_cache_dir;
    gfx_yield = hle_yield;
    if (g->open(&d) != 0) {
        if (g == &gfx_gles) return -1;
#ifdef GFX_NO_GLES
        /* the other of a build's own backends (Vulkan, Direct3D 12), if it has two */
        const char *other = !strcmp(want, "vulkan") ? "d3d12" : "vulkan";
        const gfx_backend *g2 = backend_named(other);
        fprintf(stderr, "[d3d9] %s did not open%s%s\n", want, g->last_error && g->last_error()[0] ? ": " : "",
                g->last_error ? g->last_error() : "");
        if (g2 == &gfx_gles || g2 == g || g2->open(&d) != 0) return -1;
        fprintf(stderr, "[d3d9] %s instead\n", other);
        g = g2;
        hle_d3d9_renderer = other;
#else
        fprintf(stderr, "[d3d9] %s did not open: OpenGL ES instead\n", want);
        g = &gfx_gles;
        if (g->open(&d) != 0) return -1;
#endif
    }
    g_gfx = g;
    g_gfx->caps(&g_caps);
    hle_leave_hook = on_leave;
    g_trace = getenv("HLE_D3D9_TRACE") != NULL;
    if (getenv("HLE_D3D9_CENSUS")) g_census_frame = (unsigned)atoi(getenv("HLE_D3D9_CENSUS"));
    if (getenv("HLE_D3D9_FILLS")) g_fills_said = -atoi(getenv("HLE_D3D9_FILLS"));
    d3d9_window_open();
    return 0;
}
int d3d9_draw_max_texture(void) { return g_gfx ? g_caps.max_texture : 4096; }
const gfx_caps *d3d9_draw_caps(void) { return g_gfx ? &g_caps : NULL; }

/* ---- occlusion queries ------------------------------------------------------------- */
uint32_t d3d9_draw_query_new(void) { return g_gfx && g_caps.queries && g_gfx->query_create ? g_gfx->query_create() : 0; }
void d3d9_draw_query_begin(uint32_t q) { if (g_gfx && q) g_gfx->query_begin(q); }
void d3d9_draw_query_end(uint32_t q) { if (g_gfx && q) g_gfx->query_end(q); }
int d3d9_draw_query_result(uint32_t q, uint32_t *pixels, int flush) {
    uint64_t n = 0;
    if (!g_gfx || !q) { *pixels = d3d9.vp.w * d3d9.vp.h; return 1; }
    if (!g_gfx->query_result(q, &n, flush)) return 0;
    if (!g_caps.query_exact && n) n = (uint64_t)d3d9.vp.w * d3d9.vp.h;
    *pixels = n > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)n;
    return 1;
}
void d3d9_draw_query_free(uint32_t q) { if (g_gfx && q) g_gfx->query_destroy(q); }

/* ---- targets ---------------------------------------------------------------------- */
/* A 2D texture's level 0 is drawn into as the texture itself; a cube's face
 * drawn into is a target of its own (and the cube is not sampled from it). */
/* A 2D texture's levels and a render-target cube's faces are the texture
 * itself; any other surface drawn into is a target of its own. */
static gfx_texture *hw_of(d3d9_surface *s) {
    return s->kind == D3D9_SURF_LEVEL && (s->tex->type == D3D9_TEX_2D || (s->tex->type == D3D9_TEX_CUBE && (s->tex->usage & D3DUSAGE_RENDERTARGET)))
           ? &s->tex->hw : &s->hw;
}
/* A part of a render-target texture other than a 2D one's first level (a
 * level past it, a cube's face): drawn into through a view of that level and
 * face, so the texture reads what was drawn. */
static int is_part(const d3d9_surface *s) {
    return s && s->kind == D3D9_SURF_LEVEL && s->tex && (s->tex->usage & D3DUSAGE_RENDERTARGET) &&
           (s->tex->type == D3D9_TEX_CUBE || s->level > 0);
}
static int drawn_into(d3d9_surface *s) { return *hw_of(s) != 0; }
/* The levels the backend's texture has: the game's, or more made from the first (AUTOGENMIPMAP). */
static int levels_of(const d3d9_texture *t) { return t->hw_levels > t->levels ? t->hw_levels : t->levels > 0 ? t->levels : 1; }
/* The backend's texture behind a surface that is drawn into, made on first
 * use (opaque black). */
/* A Direct3D 9 format as the backend keeps it: the format, the swizzle a
 * sampled texture reads through (a channel Direct3D 9 lacks reads 1), and
 * how the pixels get there. The formats of the first path (eight bits a
 * channel or less) keep it: row by row into RGBA8 or RGBA4. */
enum { UP_OLD, UP_DIRECT, UP_DECODE };
/* The formats the backend samples and draws into. Before there is one (a
 * game asks IDirect3D9 about formats before it makes a device), what every
 * Vulkan device and desktop-class OpenGL ES driver has: the answer then
 * stands for the device that will be made. */
static uint64_t caps_sampled(void) { return g_gfx ? g_caps.sampled : ~0ull; }
static uint64_t caps_target(void) { return g_gfx ? g_caps.target : ~0ull; }
typedef struct { gfx_format f; uint8_t swz[4]; int up; } tex_format;
static tex_format tex_format_of(int fmt) {
    tex_format r = { GFX_FMT_RGBA8, { 0 }, UP_OLD };
    gfx_format want = GFX_FMT_NONE;
    static const uint8_t r111[4] = { GFX_SWZ_R, GFX_SWZ_ONE, GFX_SWZ_ONE, GFX_SWZ_ONE };
    static const uint8_t rg11[4] = { GFX_SWZ_R, GFX_SWZ_G, GFX_SWZ_ONE, GFX_SWZ_ONE };
    static const uint8_t rrr1[4] = { GFX_SWZ_R, GFX_SWZ_R, GFX_SWZ_R, GFX_SWZ_ONE };
    static const uint8_t bgra[4] = { GFX_SWZ_B, GFX_SWZ_G, GFX_SWZ_R, GFX_SWZ_A };
    const uint8_t *swz = NULL;
    switch (fmt) {
    case D3DFMT_DXT1: want = GFX_FMT_BC1; break;
    case D3DFMT_DXT2: case D3DFMT_DXT3: want = GFX_FMT_BC2; break;
    case D3DFMT_DXT4: case D3DFMT_DXT5: want = GFX_FMT_BC3; break;
    case D3DFMT_ATI1: want = GFX_FMT_BC4, swz = rrr1; break;
    case D3DFMT_ATI2: want = GFX_FMT_BC5, swz = rg11; break;
    case D3DFMT_A16B16G16R16F: want = GFX_FMT_RGBA16F; break;
    case D3DFMT_A32B32G32R32F: want = GFX_FMT_RGBA32F; break;
    case D3DFMT_R16F: want = GFX_FMT_R16F, swz = r111; break;
    case D3DFMT_G16R16F: want = GFX_FMT_RG16F, swz = rg11; break;
    case D3DFMT_R32F: want = GFX_FMT_R32F, swz = r111; break;
    case D3DFMT_G32R32F: want = GFX_FMT_RG32F, swz = rg11; break;
    case D3DFMT_A2B10G10R10: want = GFX_FMT_RGB10A2; break;
    case D3DFMT_A2R10G10B10: want = GFX_FMT_RGB10A2, swz = bgra; break;          /* blue in the low bits */
    case D3DFMT_A16B16G16R16: want = GFX_FMT_RGBA16; break;
    case D3DFMT_G16R16: want = GFX_FMT_RG16, swz = rg11; break;
    case D3DFMT_L16: want = GFX_FMT_R16, swz = rrr1; break;
    default: return r;
    }
    if (caps_sampled() >> want & 1) {
        r.f = want, r.up = UP_DIRECT;
        if (swz) memcpy(r.swz, swz, 4);
    } else r.f = GFX_FMT_RGBA8, r.up = UP_DECODE;                            /* decoded into eight bits a channel */
    return r;
}
/* The format a target of a Direct3D 9 format is drawn into: its own when the
 * backend draws into it, else none (0). */
static gfx_format target_format(int fmt) {
    gfx_format f;
    switch (fmt) {
    case D3DFMT_X8R8G8B8: case D3DFMT_A8R8G8B8: case D3DFMT_X8B8G8R8: case D3DFMT_A8B8G8R8: case D3DFMT_R5G6B5:
    case D3DFMT_X1R5G5B5: case D3DFMT_A1R5G5B5: case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
        return GFX_FMT_RGBA8;
    case D3DFMT_A16B16G16R16F: f = GFX_FMT_RGBA16F; break;
    case D3DFMT_A32B32G32R32F: f = GFX_FMT_RGBA32F; break;
    case D3DFMT_R16F: f = GFX_FMT_R16F; break;
    case D3DFMT_G16R16F: f = GFX_FMT_RG16F; break;
    case D3DFMT_R32F: f = GFX_FMT_R32F; break;
    case D3DFMT_G32R32F: f = GFX_FMT_RG32F; break;
    case D3DFMT_A2B10G10R10: case D3DFMT_A2R10G10B10: f = GFX_FMT_RGB10A2; break;
    case D3DFMT_A16B16G16R16: f = GFX_FMT_RGBA16; break;
    case D3DFMT_G16R16: f = GFX_FMT_RG16; break;
    default: return GFX_FMT_NONE;
    }
    return caps_target() >> f & 1 ? f : GFX_FMT_NONE;
}
int d3d9_draw_format_ok(int fmt, int target) {
    if (target) return target_format(fmt) != GFX_FMT_NONE;
    tex_format tf = tex_format_of(fmt);
    /* a wide format kept in eight bits a channel would lose what it is for: only compressed ones decode */
    return tf.up != UP_DECODE || d3d9_fmt_block(fmt);
}
static gfx_texture target_of(d3d9_surface *s) {
    gfx_texture *h = hw_of(s);
    if (!*h && g_gfx) {
        gfx_format f = target_format(s->fmt);
        gfx_texture_desc d = { s->w, s->h, 1, f ? f : GFX_FMT_RGBA8, GFX_USE_TARGET | GFX_USE_SAMPLED };
        d3d9_texture *t = s->kind == D3D9_SURF_LEVEL ? s->tex : NULL;
        if (t && h == &t->hw) {                /* a render-target texture: every level, and a cube's faces */
            d.w = t->w, d.h = t->h, d.levels = levels_of(t);
            if (t->type == D3D9_TEX_CUBE) d.type = GFX_TEX_CUBE;
        }
        *h = g_gfx->texture_create(&d);
    }
    return *h;
}
/* The surface as a target view: its level and face of its texture, or the whole of it. */
static gfx_view view_of(d3d9_surface *s, gfx_texture h) {
    if (!s->hw_view && h && g_gfx->view_create) {
        gfx_view_desc d = { h, GFX_VIEW_2D, GFX_FMT_NONE, is_part(s) ? s->level : 0, 1, is_part(s) ? s->face : 0, 1 };
        s->hw_view = g_gfx->view_create(&d);
    }
    return s->hw_view;
}
static void view_forget(d3d9_surface *s) {
    if (s && s->hw_view && g_gfx && g_gfx->view_destroy) g_gfx->view_destroy(s->hw_view);
    if (s) s->hw_view = 0;
}
static gfx_format depth_format(int fmt) {
    if (fmt == D3DFMT_D16 || fmt == D3DFMT_D16_LOCKABLE || fmt == D3DFMT_DF16) return GFX_FMT_D16;
    if (fmt == D3DFMT_D32F_LOCKABLE) return GFX_FMT_D32F;
    return GFX_FMT_D24S8;
}
/* A depth buffer: a surface's own, or a depth texture's level (then the
 * backend's depth texture, which draws read: INTZ and its kin as the depth
 * in every channel, the others through a comparison). */
static gfx_texture depth_of(d3d9_surface *s) {
    if (!s || !g_gfx) return 0;
    int tex = s->kind == D3D9_SURF_LEVEL && s->tex;
    gfx_texture *h = tex ? &s->tex->hw : &s->hw;
    if (!*h) {
        gfx_texture_desc d = { s->w, s->h, 1, depth_format(s->fmt), GFX_USE_DEPTH | (tex ? GFX_USE_SAMPLED : 0) };
        if (tex && !d3d9_depth_compared(s->fmt)) d.swizzle[0] = d.swizzle[1] = d.swizzle[2] = d.swizzle[3] = GFX_SWZ_R;
        *h = g_gfx->texture_create(&d);
    }
    return *h;
}
void d3d9_draw_forget_surface(d3d9_surface *s) {
    view_forget(s);
    if (hw_of(s) == &s->hw && s->hw) {
        if (g_gfx) g_gfx->texture_destroy(s->hw);
        s->hw = 0;
    }
}
void d3d9_draw_forget_buffer(d3d9_buffer *b) {
    if (b->hw && g_gfx) g_gfx->buffer_destroy(b->hw);
    b->hw = 0;
}
/* A new back buffer: what the backend made for the old one goes. */
void d3d9_draw_reset(int w, int h) {
    (void)w, (void)h;
    if (!d3d9.back) return;
    d3d9_draw_forget_surface(d3d9.back);
    d3d9_draw_forget_surface(d3d9.back_ds);
}

/* ---- textures the guest fills ---------------------------------------------------- */
static uint8_t *g_scratch;
static size_t g_scratch_cap;
static uint8_t *scratch(size_t n) {
    if (n > g_scratch_cap) { free(g_scratch); g_scratch = malloc(n); g_scratch_cap = g_scratch ? n : 0; }
    return g_scratch;
}
static void swap_rb(uint8_t *px, size_t n) { for (size_t i = 0; i < n; i++, px += 4) { uint8_t t = px[0]; px[0] = px[2], px[2] = t; } }

/* A row of a texture as the backend takes it: R, G, B, A bytes. The formats
 * a game's art is nearly all in go there in one pass (sixteen-bit pixels with
 * four bits a channel are what a sprite sheet is, and a game that keeps a few
 * dozen of them and refills them as its people turn about sends several a
 * second); anything else by way of d3d9_to_bgra. */
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
static void row_to_rgba(int fmt, const uint8_t *src, uint8_t *o, int n) {
    int i = 0;
    switch (fmt) {
    case D3DFMT_A4R4G4B4: case D3DFMT_X4R4G4B4:
#if defined(__aarch64__)
        for (; i + 8 <= n; i += 8) {
            uint16x8_t v = vreinterpretq_u16_u8(vld1q_u8(src + 2 * i)), low = vdupq_n_u16(15);
            uint8x8_t k = vdup_n_u8(17);
            uint8x8x4_t px;
            px.val[0] = vmul_u8(vmovn_u16(vandq_u16(vshrq_n_u16(v, 8), low)), k);
            px.val[1] = vmul_u8(vmovn_u16(vandq_u16(vshrq_n_u16(v, 4), low)), k);
            px.val[2] = vmul_u8(vmovn_u16(vandq_u16(v, low)), k);
            px.val[3] = fmt == D3DFMT_X4R4G4B4 ? vdup_n_u8(255) : vmul_u8(vmovn_u16(vshrq_n_u16(v, 12)), k);
            vst4_u8(o + 4 * i, px);
        }
#endif
        for (; i < n; i++) {                   /* a nibble times 17 is the nibble twice: four of them at once, a byte apart */
            uint16_t v;
            memcpy(&v, src + 2 * i, 2);
            uint32_t x = (uint32_t)(v >> 8 & 15) | (uint32_t)(v >> 4 & 15) << 8 | (uint32_t)(v & 15) << 16 | (uint32_t)(v >> 12) << 24;
            x *= 17;
            if (fmt == D3DFMT_X4R4G4B4) x |= 0xFF000000u;
            o[4 * i] = (uint8_t)x, o[4 * i + 1] = (uint8_t)(x >> 8), o[4 * i + 2] = (uint8_t)(x >> 16), o[4 * i + 3] = (uint8_t)(x >> 24);
        }
        return;
    case D3DFMT_A8R8G8B8: case D3DFMT_X8R8G8B8:
#if defined(__aarch64__)
        for (; i + 16 <= n; i += 16) {
            uint8x16x4_t px = vld4q_u8(src + 4 * i);
            uint8x16_t b = px.val[0];
            px.val[0] = px.val[2], px.val[2] = b;
            if (fmt == D3DFMT_X8R8G8B8) px.val[3] = vdupq_n_u8(255);
            vst4q_u8(o + 4 * i, px);
        }
#endif
        for (; i < n; i++) {
            o[4 * i] = src[4 * i + 2], o[4 * i + 1] = src[4 * i + 1], o[4 * i + 2] = src[4 * i];
            o[4 * i + 3] = fmt == D3DFMT_X8R8G8B8 ? 255 : src[4 * i + 3];
        }
        return;
    }
    d3d9_to_bgra(fmt, src, o, n);
    swap_rb(o, (size_t)n);
}
/* Four bits a channel kept as four bits a channel (GFX_FMT_RGBA4): the same
 * pixels when sampled, a nibble being read as the nibble twice either way, and
 * half the bytes to send. Only the order differs: Direct3D's A, R, G, B from
 * the top bits down against R, G, B, A. */
static int four_bits(int fmt) { return fmt == D3DFMT_A4R4G4B4 || fmt == D3DFMT_X4R4G4B4; }
static void row_to_rgba4(int fmt, const uint8_t *src, uint16_t *o, int n) {
    uint16_t opaque = fmt == D3DFMT_X4R4G4B4 ? 15 : 0;
    int i = 0;
#if defined(__aarch64__)
    uint16x8_t a = vdupq_n_u16(opaque);
    for (; i + 8 <= n; i += 8) {
        uint16x8_t v = vreinterpretq_u16_u8(vld1q_u8(src + 2 * i));
        vst1q_u16(o + i, vorrq_u16(vsriq_n_u16(vshlq_n_u16(v, 4), v, 12), a));
    }
#endif
    for (; i < n; i++) {
        uint16_t v;
        memcpy(&v, src + 2 * i, 2);
        o[i] = (uint16_t)(v << 4 | v >> 12 | opaque);
    }
}

/* ---- pictures the backend has already ---------------------------------------------
 * A game that fills a texture again and again with whole pictures (Trails in
 * the Sky FC: a 256x256 page for each person, a new picture at each step of
 * their animation, some 280 a second in a busy street, out of about 250
 * different ones) has each different picture sent once. When such a texture
 * has been filled whole again, its pixels are looked up among the pictures
 * sent before, compared in full (a hash only finds the candidate), and on a
 * match it is drawn with that picture's texture and nothing is sent. Up to
 * hle_d3d9_pictures of them (512: 128 MB at 256x256 and eight bits a channel,
 * half that again of copies to compare with; 256 held 97% of the fills of
 * standing in a busy street, but only 82% of walking about in it on a
 * console); the one looked up longest ago and drawn by no texture now makes
 * way. A texture whose pictures keep missing (text written afresh, say) fills
 * its own again for a while. */
#define PICTURES 2048                          /* the most hle_d3d9_pictures may ask for */
#define PICTURE_SIDE 256                       /* the largest side looked up */
#define PICTURE_TRIES 16                       /* misses in a row before a texture is left to itself */
#define PICTURE_REST 240                       /* fills it is left to itself before it tries again */
typedef struct d3d9_picture {
    uint64_t hash, used;
    int w, h, fmt, pitch, four;
    uint8_t *bits;                             /* the guest's pixels it was made from */
    gfx_texture hw;
    int refs;                                  /* textures drawn with it now */
} d3d9_picture;
static d3d9_picture g_pictures[PICTURES];
static int g_npictures;
static uint64_t g_picture_clock;

static uint64_t picture_hash(const uint8_t *p, size_t n) {      /* four lanes, so that the multiplies overlap */
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xBF58476D1CE4E5B9ull, c = 0x94D049BB133111EBull, d = n;
    size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        a = (a ^ w[0]) * 0xFF51AFD7ED558CCDull, b = (b ^ w[1]) * 0xC4CEB9FE1A85EC53ull;
        c = (c ^ w[2]) * 0xFF51AFD7ED558CCDull, d = (d ^ w[3]) * 0xC4CEB9FE1A85EC53ull;
    }
    for (; i < n; i++) a = (a ^ p[i]) * 0x100000001B3ull;
    return a ^ (b >> 7 | b << 57) ^ (c >> 19 | c << 45) ^ (d >> 31 | d << 33);
}
static void level_rows(const d3d9_surface *s, int four, int x, int y, int w, int h, uint8_t *px) {
    int bpp = d3d9_fmt_bytes(s->fmt);
    for (int r = 0; r < h; r++) {
        const uint8_t *row = (const uint8_t *)hle_ptr(s->bits) + (size_t)(y + r) * (size_t)s->pitch + (size_t)x * (size_t)bpp;
        if (four) row_to_rgba4(s->fmt, row, (uint16_t *)px + (size_t)r * (size_t)w, w);
        else row_to_rgba(s->fmt, row, px + (size_t)r * (size_t)w * 4, w);
    }
}
static d3d9_picture *picture_find(const d3d9_surface *s, uint64_t hash, int four) {
    size_t n = (size_t)s->pitch * (size_t)s->h;
    for (int i = 0; i < g_npictures; i++) {
        d3d9_picture *p = &g_pictures[i];
        if (p->hash == hash && p->w == s->w && p->h == s->h && p->fmt == s->fmt && p->pitch == s->pitch && p->four == four &&
            !memcmp(p->bits, hle_ptr(s->bits), n))
            return p;
    }
    return NULL;
}
static d3d9_picture *picture_make(const d3d9_surface *s, uint64_t hash, int four) {
    size_t n = (size_t)s->pitch * (size_t)s->h;
    d3d9_picture *p = NULL;
    if (g_npictures < hle_d3d9_pictures && g_npictures < PICTURES) p = &g_pictures[g_npictures++];
    else for (int i = 0; i < g_npictures; i++)
        if (!g_pictures[i].refs && (!p || g_pictures[i].used < p->used)) p = &g_pictures[i];
    if (!p) return NULL;
    int same = p->hw && p->w == s->w && p->h == s->h && p->four == four;
    if (!p->bits || (size_t)p->pitch * (size_t)p->h != n) {
        free(p->bits);
        if ((p->bits = malloc(n)) == NULL) { p->hash = 0, p->w = 0; return NULL; }
    }
    uint8_t *px = scratch((size_t)s->w * (size_t)s->h * (four ? 2 : 4));
    if (!px) return NULL;
    level_rows(s, four, 0, 0, s->w, s->h, px);
    if (!same) {
        if (p->hw) g_gfx->texture_destroy(p->hw);
        gfx_texture_desc d = { s->w, s->h, 1, four ? GFX_FMT_RGBA4 : GFX_FMT_RGBA8, GFX_USE_SAMPLED };
        p->hw = g_gfx->texture_create(&d);
    }
    g_gfx->texture_upload(p->hw, 0, 0, 0, 0, s->w, s->h, px, s->w * (four ? 2 : 4));
    memcpy(p->bits, hle_ptr(s->bits), n);
    p->hash = hash, p->w = s->w, p->h = s->h, p->fmt = s->fmt, p->pitch = s->pitch, p->four = four;
    return p;
}
/* The picture for a texture just filled whole, found or made; NULL to fill its own. */
static d3d9_picture *picture_for(d3d9_texture *t) {
    d3d9_surface *s = t->level[0];
    if (!hle_d3d9_pictures || levels_of(t) != 1 || t->refills < 2 || !s->bits || s->w > PICTURE_SIDE || s->h > PICTURE_SIDE)
        return NULL;
    if (t->picture_misses >= PICTURE_TRIES) {
        if (++t->picture_misses < PICTURE_TRIES + PICTURE_REST) return NULL;
        t->picture_misses = 0;
    }
    int four = (hle_d3d9_upload & 1) && g_caps.rgba4 && four_bits(t->fmt);
    uint64_t hash = picture_hash(hle_ptr(s->bits), (size_t)s->pitch * (size_t)s->h);
    d3d9_picture *p = picture_find(s, hash, four);
    if (p) hle_perf.textures_seen++, t->picture_misses = 0;
    else if ((p = picture_make(s, hash, four)) != NULL) t->picture_misses++;
    if (p) p->used = ++g_picture_clock;
    return p;
}
static void picture_let_go(d3d9_texture *t) {
    if (t->picture) t->picture->refs--, t->picture = NULL;
}
void d3d9_draw_forget_texture(d3d9_texture *t) {
    picture_let_go(t);
    for (int f = 0; f < t->faces; f++)         /* views of its levels go with it */
        for (int i = 0; i < t->levels; i++) view_forget(D3D9_LEVEL(t, f, i));
    if (t->hw && g_gfx) g_gfx->texture_destroy(t->hw);
    t->hw = 0;
}

static gfx_texture drawn_name(const d3d9_texture *t) { return t->picture ? t->picture->hw : t->hw; }
static gfx_texture texture_ready(d3d9_texture *t);
static gfx_texture sampled_texture(d3d9_texture *t) {   /* timed when there is something to fill */
    int made = t->hw_levels > t->levels;      /* levels made from the first (AUTOGENMIPMAP) */
    if (!(t->usage & D3DUSAGE_RENDERTARGET) && t->hw && !t->dirty && !(made && t->mips_stale)) return drawn_name(t);
    if (made && (!t->hw || t->dirty)) t->mips_stale = 1;
    uint64_t t0 = hle_now_ns();
    gfx_texture h = texture_ready(t);
    if (made && h && t->mips_stale && g_gfx->generate_mips) g_gfx->generate_mips(h), t->mips_stale = 0;
    hle_perf.texture_ns += hle_now_ns() - t0, hle_perf.textures++;
    return h;
}
/* A cube's faces or a volume's levels: those written since, whole (a
 * volume's a slice at a time). */
static gfx_texture faces_ready(d3d9_texture *t, int fresh) {
    int four = t->hw_four, bpp = four ? 2 : 4;
    for (int f = 0; f < t->faces; f++)
        for (int i = 0; i < t->levels; i++) {
            d3d9_surface *s = D3D9_LEVEL(t, f, i);
            if (!fresh && !s->dirty) continue;
            s->dirty = 0;
            uint8_t *px = s->bits ? scratch((size_t)s->w * (size_t)s->h * (size_t)bpp) : NULL;
            if (!px) continue;                 /* never written: as the backend made it */
            for (int z = 0; z < s->depth; z++) {
                d3d9_surface slice = *s;
                slice.bits = s->bits + (uint32_t)z * (uint32_t)s->pitch * (uint32_t)s->h;
                level_rows(&slice, four, 0, 0, s->w, s->h, px);
                g_gfx->texture_upload(t->hw, i, t->type == D3D9_TEX_CUBE ? f : z, 0, 0, s->w, s->h, px, s->w * bpp);
            }
        }
    t->dirty = 0;
    return t->hw;
}
/* A texture of the formats past the first path: each level written since,
 * whole, as the backend keeps it (as it is, rows packed; or decoded). */
static gfx_texture texture_ready_wide(d3d9_texture *t, tex_format tf) {
    int fresh = !t->hw;
    if (fresh) {
        gfx_texture_desc d = { t->w, t->h, levels_of(t), tf.f, GFX_USE_SAMPLED,
                               t->type == D3D9_TEX_CUBE ? GFX_TEX_CUBE : t->type == D3D9_TEX_VOLUME ? GFX_TEX_3D : GFX_TEX_2D, t->depth,
                               { tf.swz[0], tf.swz[1], tf.swz[2], tf.swz[3] } };
        if (!(t->hw = g_gfx->texture_create(&d))) return 0;
    }
    int block, bytes = gfx_format_bytes(tf.f, &block);
    for (int f = 0; f < t->faces; f++)
        for (int i = 0; i < t->levels; i++) {
            d3d9_surface *s = D3D9_LEVEL(t, f, i);
            if (!fresh && !s->dirty) continue;
            s->dirty = 0;
            if (!s->bits) continue;                /* never written: as the backend made it */
            for (int z = 0; z < s->depth; z++) {
                uint32_t bits = s->bits + (uint32_t)z * (uint32_t)s->pitch * (uint32_t)s->rows;
                int layer = t->type == D3D9_TEX_CUBE ? f : z;
                if (tf.up == UP_DECODE) {
                    uint8_t *px = scratch((size_t)s->w * (size_t)s->h * 4);
                    if (!px) continue;
                    d3d9_surface_decode(s, bits, 0, 0, s->w, s->h, px);
                    swap_rb(px, (size_t)s->w * (size_t)s->h);
                    g_gfx->texture_upload(t->hw, i, layer, 0, 0, s->w, s->h, px, s->w * 4);
                    continue;
                }
                /* as it is: the guest's rows if they are packed, else packed here */
                size_t packed = (size_t)((s->w + block - 1) / block) * (size_t)bytes;
                const uint8_t *src = (const uint8_t *)hle_ptr(bits);
                if (packed != (size_t)s->pitch) {
                    uint8_t *px = scratch(packed * (size_t)s->rows);
                    if (!px) continue;
                    for (int r = 0; r < s->rows; r++) memcpy(px + (size_t)r * packed, src + (size_t)r * (size_t)s->pitch, packed);
                    src = px;
                }
                g_gfx->texture_upload(t->hw, i, layer, 0, 0, s->w, s->h, src, (int)packed);
            }
        }
    t->dirty = 0;
    return t->hw;
}
static gfx_texture texture_ready(d3d9_texture *t) {
    if (t->usage & D3DUSAGE_DEPTHSTENCIL) return depth_of(t->level[0]);      /* what was drawn into it */
    if (t->usage & D3DUSAGE_RENDERTARGET) return t->type == D3D9_TEX_VOLUME ? 0 : target_of(t->level[0]);
    tex_format tf = tex_format_of(t->fmt);
    if (tf.up != UP_OLD) return texture_ready_wide(t, tf);
    int fresh = !t->hw;
    if (fresh) {
        /* Made once, at the size and format it keeps, and filled again in
         * place: only what was written since. */
        int four = (hle_d3d9_upload & 1) && g_caps.rgba4 && four_bits(t->fmt);
        gfx_texture_desc d = { t->w, t->h, levels_of(t), four ? GFX_FMT_RGBA4 : GFX_FMT_RGBA8, GFX_USE_SAMPLED,
                               t->type == D3D9_TEX_CUBE ? GFX_TEX_CUBE : t->type == D3D9_TEX_VOLUME ? GFX_TEX_3D : GFX_TEX_2D, t->depth };
        if (!(t->hw = g_gfx->texture_create(&d))) return 0;
        t->hw_four = four;
    }
    if (!fresh && !t->dirty) return drawn_name(t);
    if (t->type != D3D9_TEX_2D) return faces_ready(t, fresh);
    d3d9_surface *s0 = t->level[0];
    const int *r0 = s0->dirty_rect;
    int whole0 = s0->dirty && r0[0] == 0 && r0[1] == 0 && r0[2] == s0->w && r0[3] == s0->h;
    if (g_fills_said < 4000 && g_fills_said++ >= 0) {      /* HLE_D3D9_FILLS=N: what four thousand fills are of, after the first N */
        int levels = 0;
        for (int i = 0; i < t->levels; i++) levels += fresh || t->level[i]->dirty;
        fprintf(stderr, "[d3d9] frame %u: a texture filled %s: %dx%d, format %d, %d of %d levels (under sub_%08X); %dx%d of the first written\n",
                d3d9.frame, fresh ? "for the first time" : "again", s0->w, s0->h, s0->fmt, levels, t->levels,
                g_cur_func, s0->dirty ? r0[2] - r0[0] : 0, s0->dirty ? r0[3] - r0[1] : 0);
    }
    if (!fresh && whole0) {
        t->refills++;
        d3d9_picture *p = picture_for(t);
        if (p) {
            if (t->picture != p) picture_let_go(t), p->refs++, t->picture = p;
            s0->dirty = 0, t->dirty = 0;
            return p->hw;
        }
    }
    if (t->picture) {                          /* filled some other way: its own texture is behind on all of it */
        picture_let_go(t);
        d3d9_surface_touched(s0, 0, 0, s0->w, s0->h);
    }
    int four = t->hw_four, in_place = (hle_d3d9_upload & 2) != 0;
    for (int i = 0; i < t->levels; i++) {
        d3d9_surface *s = t->level[i];
        if (!fresh && !s->dirty) continue;
        int whole = fresh || !in_place;
        int x = whole ? 0 : s->dirty_rect[0], y = whole ? 0 : s->dirty_rect[1];
        int w = whole ? s->w : s->dirty_rect[2] - x, h = whole ? s->h : s->dirty_rect[3] - y;
        uint8_t *px = NULL;
        if (s->bits && (px = scratch((size_t)w * (size_t)h * (four ? 2 : 4))) != NULL) level_rows(s, four, x, y, w, h, px);
        g_gfx->texture_upload(t->hw, i, 0, x, y, w, h, px, w * (four ? 2 : 4));
        s->dirty = 0;
    }
    t->dirty = 0;
    return t->hw;
}
/* A stage's sampler state, as the backend takes it. */
static gfx_sampler sampler_now(int stage) {
    const uint32_t *ss = d3d9.ss[stage];
    gfx_sampler s;
    memset(&s, 0, sizeof s);                   /* (compared as bytes by a backend's cache) */
    s.min = ss[D3DSAMP_MINFILTER] >= D3DTEXF_LINEAR ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST;
    s.mag = ss[D3DSAMP_MAGFILTER] >= D3DTEXF_LINEAR ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST;
    s.mip = ss[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? GFX_MIP_NONE : ss[D3DSAMP_MIPFILTER] >= D3DTEXF_LINEAR ? GFX_MIP_LINEAR : GFX_MIP_NEAREST;
    static const uint8_t wrap[] = { GFX_WRAP_REPEAT, GFX_WRAP_REPEAT, GFX_WRAP_MIRROR, GFX_WRAP_CLAMP, GFX_WRAP_BORDER, GFX_WRAP_CLAMP };
    s.u = wrap[ss[D3DSAMP_ADDRESSU] < 6 ? ss[D3DSAMP_ADDRESSU] : 0];
    s.v = wrap[ss[D3DSAMP_ADDRESSV] < 6 ? ss[D3DSAMP_ADDRESSV] : 0];
    s.w = wrap[ss[D3DSAMP_ADDRESSW] < 6 ? ss[D3DSAMP_ADDRESSW] : 0];
    s.aniso = (uint8_t)(ss[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC && ss[D3DSAMP_MAXANISOTROPY] > 1
                        ? (ss[D3DSAMP_MAXANISOTROPY] > 16 ? 16 : ss[D3DSAMP_MAXANISOTROPY]) : 1);
    /* MAXMIPLEVEL: the largest level it may read (0 the first); MIPMAPLODBIAS a float */
    if (ss[D3DSAMP_MAXMIPLEVEL]) s.lod_limits = 1, s.min_lod = (float)(ss[D3DSAMP_MAXMIPLEVEL] > 15 ? 15 : ss[D3DSAMP_MAXMIPLEVEL]), s.max_lod = 1000.0f;
    memcpy(&s.lod_bias, &ss[D3DSAMP_MIPMAPLODBIAS], 4);
    if (s.lod_bias != s.lod_bias) s.lod_bias = 0.0f;
    /* the border: the nearest of clear, black and white */
    uint32_t bc = ss[D3DSAMP_BORDERCOLOR];
    if (s.u == GFX_WRAP_BORDER || s.v == GFX_WRAP_BORDER || s.w == GFX_WRAP_BORDER)
        s.border = (uint8_t)((bc >> 24) < 128 ? GFX_BORDER_CLEAR
                             : ((bc >> 16 & 255) + (bc >> 8 & 255) + (bc & 255)) >= 3 * 128 ? GFX_BORDER_WHITE : GFX_BORDER_BLACK);
    return s;
}

/* ---- pixels of a target, in and out -------------------------------------------------- */
int d3d9_draw_read(d3d9_surface *s, int x, int y, int w, int h, uint8_t *bgra) {
    if (!g_gfx) return -1;
    if (!drawn_into(s)) {                      /* nothing has touched it: black, without making it */
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) bgra[4 * i] = bgra[4 * i + 1] = bgra[4 * i + 2] = 0, bgra[4 * i + 3] = 255;
        return 0;
    }
    if (is_part(s)) {                          /* a level or a face: read as it is kept, if eight bits a channel */
        if (target_format(s->fmt) != GFX_FMT_RGBA8 || !g_gfx->texture_read_raw ||
            g_gfx->texture_read_raw(*hw_of(s), s->level, s->face, x, y, w, h, bgra, w * 4) != 0)
            return -1;
    } else if (g_gfx->texture_read(*hw_of(s), x, y, w, h, bgra) != 0) return -1;
    swap_rb(bgra, (size_t)w * (size_t)h);
    if (!d3d9_fmt_alpha(s->fmt)) for (size_t i = 0; i < (size_t)w * (size_t)h; i++) bgra[4 * i + 3] = 255;
    return 0;
}
void d3d9_draw_upload(d3d9_surface *s, int x, int y, int w, int h, const uint8_t *bgra) {
    if (!g_gfx) return;
    if (target_format(s->fmt) != GFX_FMT_RGBA8) {      /* a wide target: its pixels are not eight bits a channel */
        static int said;
        if (!said++) fprintf(stderr, "[d3d9] not done: pixels written into a target of format %d\n", s->fmt);
        return;
    }
    uint8_t *px = scratch((size_t)w * (size_t)h * 4);
    if (!px) return;
    memcpy(px, bgra, (size_t)w * (size_t)h * 4);
    swap_rb(px, (size_t)w * (size_t)h);
    if (!d3d9_fmt_alpha(s->fmt)) for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[4 * i + 3] = 255;
    int part = is_part(s);
    g_gfx->texture_upload(target_of(s), part ? s->level : 0, part ? s->face : 0, x, y, w, h, px, w * 4);
}
void d3d9_draw_blit(d3d9_surface *from, const int *fr, d3d9_surface *to, const int *tr, int linear) {
    if (!g_gfx) return;
    if (is_part(from) || is_part(to)) {        /* a level or a face: copied where nothing is scaled */
        int w = fr[2] - fr[0], h = fr[3] - fr[1];
        if (w == tr[2] - tr[0] && h == tr[3] - tr[1] && g_gfx->texture_copy) {
            int pf = is_part(from), pt = is_part(to);
            g_gfx->texture_copy(target_of(from), pf ? from->level : 0, pf ? from->face : 0, fr[0], fr[1], target_of(to),
                                pt ? to->level : 0, pt ? to->face : 0, tr[0], tr[1], w, h);
        } else {
            static int said;
            if (!said++) fprintf(stderr, "[d3d9] not done: a scaled StretchRect to or from a texture's level or a cube's face\n");
        }
        return;
    }
    g_gfx->blit(target_of(from), fr, target_of(to), tr, linear);
}

/* ---- state ------------------------------------------------------------------------ */
static void color_of(uint32_t c, float *f) {   /* a D3DCOLOR as r, g, b, a */
    f[0] = (float)((c >> 16) & 255) / 255.0f, f[1] = (float)((c >> 8) & 255) / 255.0f;
    f[2] = (float)(c & 255) / 255.0f, f[3] = (float)(c >> 24) / 255.0f;
}
static float rs_float(int which) { float f; memcpy(&f, &d3d9.rs[which], 4); return f; }
static uint8_t blend_of(uint32_t b, int dest) {
    switch (b) {
    case 1: return GFX_BLEND_ZERO;
    case 2: return GFX_BLEND_ONE;
    case 3: return GFX_BLEND_SRC_COLOR;
    case 4: return GFX_BLEND_INV_SRC_COLOR;
    case 5: return GFX_BLEND_SRC_ALPHA;
    case 6: return GFX_BLEND_INV_SRC_ALPHA;
    case 7: return GFX_BLEND_DST_ALPHA;
    case 8: return GFX_BLEND_INV_DST_ALPHA;
    case 9: return GFX_BLEND_DST_COLOR;
    case 10: return GFX_BLEND_INV_DST_COLOR;
    case 11: return GFX_BLEND_SRC_ALPHA_SAT;
    case 12: return dest ? GFX_BLEND_INV_SRC_ALPHA : GFX_BLEND_SRC_ALPHA;     /* both source alpha */
    case 13: return dest ? GFX_BLEND_SRC_ALPHA : GFX_BLEND_INV_SRC_ALPHA;
    case 14: return GFX_BLEND_CONSTANT;
    case 15: return GFX_BLEND_INV_CONSTANT;
    }
    return dest ? GFX_BLEND_ZERO : GFX_BLEND_ONE;
}
static uint8_t blendop_of(uint32_t op) { return op >= 1 && op <= 5 ? (uint8_t)(op - 1) : GFX_BLENDOP_ADD; }
/* D3DSTENCILOP (KEEP = 1) and D3DCMPFUNC (NEVER = 1): the interface's orders, one lower. */
static gfx_stencil_face stencil_face(uint32_t fail, uint32_t zfail, uint32_t pass, uint32_t func) {
    gfx_stencil_face f;
    f.fail = (uint8_t)(fail >= 1 && fail <= 8 ? fail - 1 : GFX_STENCIL_KEEP);
    f.zfail = (uint8_t)(zfail >= 1 && zfail <= 8 ? zfail - 1 : GFX_STENCIL_KEEP);
    f.pass = (uint8_t)(pass >= 1 && pass <= 8 ? pass - 1 : GFX_STENCIL_KEEP);
    f.func = (uint8_t)(func >= 1 && func <= 8 ? func - 1 : GFX_CMP_ALWAYS);
    return f;
}

/* The colour targets a draw writes: target 0, then 1 to 3 up to the last
 * one set (a gap, or one not the size of the first, is none). */
static int targets_now(gfx_texture *c) {
    int n = 1, most = g_caps.max_targets > 1 ? g_caps.max_targets : 1;
    memset(c, 0, GFX_MAX_TARGETS * sizeof *c);
    if (d3d9.rt && d3d9.rt->fmt == D3DFMT_NULL) return 0;          /* no colour: depth alone */
    c[0] = target_of(d3d9.rt);
    for (int i = 0; i < 3 && i + 1 < most; i++) {
        d3d9_surface *s = d3d9.rt_more[i];
        if (!s) continue;
        if (s->w == d3d9.rt->w && s->h == d3d9.rt->h) c[i + 1] = target_of(s);
        n = i + 2;
    }
    return n;
}
/* The targets: the textures themselves, or (when one is a part of a
 * texture: a level, a cube's face) a view of each, the depth buffer's too. */
static void targets_set(const gfx_texture *c, int n) {
    d3d9_surface *s[GFX_MAX_TARGETS] = { d3d9.rt, d3d9.rt_more[0], d3d9.rt_more[1], d3d9.rt_more[2] };
    int parts = 0;
    for (int i = 0; i < n && i < GFX_MAX_TARGETS; i++) {
        parts |= c[i] && is_part(s[i]);
        if (c[i] && s[i] && s[i]->kind == D3D9_SURF_LEVEL && s[i]->tex && s[i]->tex->hw_levels > s[i]->tex->levels)
            s[i]->tex->mips_stale = 1;         /* drawn into: its made levels are behind */
    }
    gfx_texture z = depth_of(d3d9.ds);
    if (!parts || !g_gfx->set_target_views) { g_gfx->set_targets(c, n, z); return; }
    gfx_view v[GFX_MAX_TARGETS] = { 0 };
    for (int i = 0; i < n && i < GFX_MAX_TARGETS; i++) if (c[i] && s[i]) v[i] = view_of(s[i], c[i]);
    g_gfx->set_target_views(v, n, z ? view_of(d3d9.ds, z) : 0);
}
/* The targets, viewport, scissor and stencil reference: dynamic in every backend. */
static void dynamic_state(const gfx_texture *c, int n) {
    targets_set(c, n);
    g_gfx->set_stencil_ref(d3d9.rs[D3DRS_STENCILREF] & 255);
    g_gfx->set_viewport((int)d3d9.vp.x, (int)d3d9.vp.y, (int)d3d9.vp.w, (int)d3d9.vp.h, d3d9.vp.minz, d3d9.vp.maxz);
    g_gfx->set_scissor(d3d9.rs[D3DRS_SCISSORTESTENABLE] != 0, d3d9.scissor[0], d3d9.scissor[1],
                       d3d9.scissor[2] - d3d9.scissor[0], d3d9.scissor[3] - d3d9.scissor[1]);
    if (d3d9.rs[D3DRS_ALPHABLENDENABLE]) {
        float f[4];
        color_of(d3d9.rs[D3DRS_BLENDFACTOR], f);
        g_gfx->set_blend_color(f);
    }
}

/* Direct3D 9 clears the viewport, or the rectangles given within it, and
 * within the scissor rectangle when the scissor test is on; every target. */
void d3d9_draw_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil, const int32_t *rects, int nrects) {
    if (!g_gfx) return;
    uint64_t t0 = hle_now_ns();
    DOING("clearing");
    float f[4];
    color_of(color, f);
    if (!d3d9_fmt_alpha(d3d9.rt->fmt)) f[3] = 1.0f;
    gfx_texture c[GFX_MAX_TARGETS];
    int n = targets_now(c);
    targets_set(c, n);
    unsigned fl = (flags & D3DCLEAR_TARGET ? GFX_CLEAR_COLOR : 0) | (flags & D3DCLEAR_ZBUFFER ? GFX_CLEAR_DEPTH : 0) |
                  (flags & D3DCLEAR_STENCIL ? GFX_CLEAR_STENCIL : 0);
    int64_t l = d3d9.vp.x, t = d3d9.vp.y, r = (int64_t)d3d9.vp.x + d3d9.vp.w, b = (int64_t)d3d9.vp.y + d3d9.vp.h;
    if (d3d9.rs[D3DRS_SCISSORTESTENABLE]) {
        if (d3d9.scissor[0] > l) l = d3d9.scissor[0];
        if (d3d9.scissor[1] > t) t = d3d9.scissor[1];
        if (d3d9.scissor[2] < r) r = d3d9.scissor[2];
        if (d3d9.scissor[3] < b) b = d3d9.scissor[3];
    }
    for (int i = 0; i < (nrects > 0 ? nrects : 1); i++) {
        int64_t x0 = l, y0 = t, x1 = r, y1 = b;
        if (nrects > 0) {
            const int32_t *q = rects + 4 * i;
            if (q[0] > x0) x0 = q[0];
            if (q[1] > y0) y0 = q[1];
            if (q[2] < x1) x1 = q[2];
            if (q[3] < y1) y1 = q[3];
        }
        if (x1 > x0 && y1 > y0) g_gfx->clear(fl, f, z, stencil, (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0));
    }
    hle_perf.clear_ns += hle_now_ns() - t0;
    DOING("nothing");
}

/* ---- programs --------------------------------------------------------------------------- */
enum { MODE_RHW, MODE_FIXED, MODE_SHADER };
enum { FOG_OFF, FOG_LINEAR, FOG_EXP, FOG_EXP2, FOG_OWN };
enum { FOG_BY_W, FOG_BY_Z, FOG_BY_EYE };
/* A fixed-function texture stage as a program needs it: its operations and
 * arguments (those it does not read as D3DTA_CURRENT, so that they make no
 * new program), where its result goes, the kind of texture it reads, and
 * where its coordinate comes from: a set the vertex carries or one made in
 * camera space (gen: D3DTSS_TCI_* >> 16), the stage's matrix (xform: the
 * count of coordinates, + 8 projected) and the set's size (for the matrix). */
typedef struct {
    uint8_t cop, ca0, ca1, ca2, aop, aa0, aa1, aa2;
    uint8_t temp;                                      /* the result goes to D3DTA_TEMP, not D3DTA_CURRENT */
    uint8_t kind;                                      /* 0: no texture read; else 1 + D3D9_TEX_* */
    uint8_t coord, gen, xform, insize;
} ffp_stage;
typedef struct {
    uint8_t mode, diffuse, specular, normal;           /* how vertices come, and what they carry */
    uint8_t tex;                                       /* texture coordinate sets the vertices carry, a bit each */
    uint8_t lighting, light[4];                        /* fixed function: lights on, and the kind of each of four */
    uint8_t dsrc, asrc;                                /* where a lit vertex's diffuse and ambient come from */
    uint8_t fog, fog_by;
    ffp_stage st[8];                                   /* the texture stages, settled */
    uint8_t nstages;                                   /* those before the first disabled one */
    uint8_t atest, spec_add;
    uint8_t targets;                                   /* colour targets a pixel shader writes (oC0 to oC3) */
    uint8_t clip;                                      /* the user clip planes on, a bit each */
    uint16_t shadow;                                   /* pixel shader samplers with a depth texture to compare, a bit each */
    uint16_t srgb;                                     /* pixel shader samplers read as sRGB (D3DSAMP_SRGBTEXTURE), a bit each */
    uint8_t srgb_vs;                                   /* the vertex shader's */
    uint8_t srgb_write;                                /* what is written encoded as sRGB (D3DRS_SRGBWRITEENABLE) */
    int32_t vs, decl, ps;                              /* the shaders' numbers (0: fixed function) */
    uint32_t colors;                                   /* shader inputs that are D3DCOLOR, a bit each */
} prog_key;
typedef struct {
    prog_key key;
    gfx_shader vs, fs;
    int nconst;                                        /* a vertex shader's float constants */
    int vc_ci, vc_cb, nvc;                             /* where its integer and bool constants are in u_vc, and its size */
    int npc, pc_fog, pc_aref, pc_ci, pc_cb;            /* a pixel shader's: float constants, then the rest, in u_pc */
    int vc_clip;                                       /* where a vertex shader's clip planes are in u_vc */
} prog;
static prog g_prog[512];
static int g_nprog;

/* The vertex constants (u_vc), by vec4. Fixed function and transformed
 * vertices: */
enum { VC_VIEW = 0, VC_FOG, VC_WVP, VC_WV = VC_WVP + 4, VC_MAT = VC_WV + 4, VC_AMB = VC_MAT + 4, VC_LPOS, VC_LDIR = VC_LPOS + 4,
       VC_LDIF = VC_LDIR + 4, VC_LAMB = VC_LDIF + 4, VC_LATT = VC_LAMB + 4, VC_LSPOT = VC_LATT + 4, VC_LIT = VC_LSPOT + 4 };
#define VC_RHW   2          /* view, fog */
#define VC_UNLIT VC_MAT     /* and the two matrices */
#define VC_FFP_MAX (VC_LIT + 32 + 6)   /* and after all of those, the stages' texture matrices when one is used, then the clip planes */
/* A vertex shader's: its own constants first, then view and fog. The pixel
 * constants (u_pc): the texture factor, the fog colour, the alpha reference,
 * each stage's constant (D3DTSS_CONSTANT). */
enum { PC_TFACTOR = 0, PC_FOGCOLOR, PC_AREF, PC_CONST0, PC_COUNT = PC_CONST0 + 8 };
/* where a fixed-function program's texture matrices start in u_vc (4 vec4s a stage), and its block's size */
static int ffp_vc_base(const prog_key *k) { return k->mode == MODE_RHW ? VC_RHW : k->lighting ? VC_LIT : VC_UNLIT; }
static int ffp_vc_clip(const prog_key *k) {         /* where its clip planes are */
    for (int i = 0; i < 8; i++) if (k->st[i].xform & 7) return ffp_vc_base(k) + 32;
    return ffp_vc_base(k);
}
static int ffp_vc_size(const prog_key *k) { return ffp_vc_clip(k) + (k->clip ? 6 : 0); }

typedef struct { char *s; size_t n, cap; } sbuf;
static void sb(sbuf *b, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int k = vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (k >= 0 && (size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
        b->cap = b->cap * 2 + (size_t)(k > 0 ? k : 0) + 256;
        b->s = realloc(b->s, b->cap);
    }
}

typedef struct { int offset, type, usage, index, stream; } elem;
static int elems_from_fvf(uint32_t fvf, elem *e) {
    int n = 0, off = 12;
    uint32_t pos = fvf & D3DFVF_POSITION_MASK;
    if (pos == D3DFVF_XYZRHW) e[n++] = (elem){ 0, D3DDECLTYPE_FLOAT4, 9, 0 }, off = 16;        /* a transformed position */
    else if (pos == D3DFVF_XYZW) e[n++] = (elem){ 0, D3DDECLTYPE_FLOAT4, 0, 0 }, off = 16;
    else {
        e[n++] = (elem){ 0, D3DDECLTYPE_FLOAT3, 0, 0 };
        if (pos >= D3DFVF_XYZB1 && pos <= D3DFVF_XYZB5) off += 4 * (int)((pos - D3DFVF_XYZB1) / 2 + 1);   /* blend weights: not used */
    }
    if (fvf & D3DFVF_NORMAL) e[n++] = (elem){ off, D3DDECLTYPE_FLOAT3, 3, 0 }, off += 12;
    if (fvf & D3DFVF_PSIZE) off += 4;
    if (fvf & D3DFVF_DIFFUSE) e[n++] = (elem){ off, D3DDECLTYPE_D3DCOLOR, 10, 0 }, off += 4;
    if (fvf & D3DFVF_SPECULAR) e[n++] = (elem){ off, D3DDECLTYPE_D3DCOLOR, 10, 1 }, off += 4;
    int ntex = (int)((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT);
    for (int i = 0; i < ntex && i < 8; i++) {
        static const int comps[] = { 2, 3, 4, 1 };
        int c = comps[(fvf >> (16 + 2 * i)) & 3];
        e[n++] = (elem){ off, D3DDECLTYPE_FLOAT1 + c - 1, 5, i }, off += 4 * c;
    }
    return n;
}
static const elem *find_elem(const elem *e, int n, int usage, int index) {
    for (int i = 0; i < n; i++) if (e[i].usage == usage && e[i].index == index) return &e[i];
    return NULL;
}

/* An argument of stage `stage`, its colour (rgb) or alpha (a) or, with
 * `part` 2, the alpha of a colour argument (the ops that mix the two). */
static const char *stage_arg(int arg, int part, int stage) {
    static char out[8][64];
    static int turn;
    static const char *const base[] = { "dif", "cur", "tex", "u_tfactor", "v_d1", "tmp" };
    char *o = out[turn++ & 7], cn[16];
    int sel = arg & D3DTA_SELECTMASK;
    const char *b = sel <= D3DTA_TEMP ? base[sel] : "cur";
    if (sel == D3DTA_CONSTANT) snprintf(cn, sizeof cn, "u_pc[%d]", PC_CONST0 + stage), b = cn;
    const char *sw = part ? ".a" : (arg & D3DTA_ALPHAREPLICATE) ? ".aaa" : ".rgb";
    if (arg & D3DTA_COMPLEMENT) snprintf(o, 64, "(1.0 - %s%s)", b, sw);
    else snprintf(o, 64, "%s%s", b, sw);
    return o;
}
static void stage_op(sbuf *b, const char *dst, int op, int a0, int a1, int a2, int alpha, int stage) {
    const char *x = stage_arg(a1, alpha, stage), *y = stage_arg(a2, alpha, stage), *z = stage_arg(a0, alpha, stage);
    const char *xa = stage_arg(a1, 1, stage);           /* arg 1's alpha, for the colour ops that read it */
    switch (op) {
    case D3DTOP_SELECTARG1: sb(b, "  %s = %s;\n", dst, x); break;
    case D3DTOP_SELECTARG2: sb(b, "  %s = %s;\n", dst, y); break;
    case D3DTOP_MODULATE:   sb(b, "  %s = %s * %s;\n", dst, x, y); break;
    case D3DTOP_MODULATE2X: sb(b, "  %s = %s * %s * 2.0;\n", dst, x, y); break;
    case D3DTOP_MODULATE4X: sb(b, "  %s = %s * %s * 4.0;\n", dst, x, y); break;
    case D3DTOP_ADD:        sb(b, "  %s = %s + %s;\n", dst, x, y); break;
    case D3DTOP_ADDSIGNED:  sb(b, "  %s = %s + %s - 0.5;\n", dst, x, y); break;
    case D3DTOP_ADDSIGNED2X: sb(b, "  %s = (%s + %s - 0.5) * 2.0;\n", dst, x, y); break;
    case D3DTOP_SUBTRACT:   sb(b, "  %s = %s - %s;\n", dst, x, y); break;
    case D3DTOP_ADDSMOOTH:  sb(b, "  %s = %s + %s - %s * %s;\n", dst, x, y, x, y); break;
    case D3DTOP_BLENDDIFFUSEALPHA: sb(b, "  %s = mix(%s, %s, dif.a);\n", dst, y, x); break;
    case D3DTOP_BLENDTEXTUREALPHA: sb(b, "  %s = mix(%s, %s, tex.a);\n", dst, y, x); break;
    case D3DTOP_BLENDFACTORALPHA:  sb(b, "  %s = mix(%s, %s, u_tfactor.a);\n", dst, y, x); break;
    case D3DTOP_BLENDTEXTUREALPHAPM: sb(b, "  %s = %s + %s * (1.0 - tex.a);\n", dst, x, y); break;
    case D3DTOP_BLENDCURRENTALPHA: sb(b, "  %s = mix(%s, %s, cur.a);\n", dst, y, x); break;
    case D3DTOP_MODULATEALPHA_ADDCOLOR:    if (!alpha) sb(b, "  %s = %s + %s * %s;\n", dst, x, xa, y); break;
    case D3DTOP_MODULATECOLOR_ADDALPHA:    if (!alpha) sb(b, "  %s = %s * %s + %s;\n", dst, x, y, xa); break;
    case D3DTOP_MODULATEINVALPHA_ADDCOLOR: if (!alpha) sb(b, "  %s = %s + (1.0 - %s) * %s;\n", dst, x, xa, y); break;
    case D3DTOP_MODULATEINVCOLOR_ADDALPHA: if (!alpha) sb(b, "  %s = (1.0 - %s) * %s + %s;\n", dst, x, y, xa); break;
    case D3DTOP_DOTPRODUCT3:               /* signed, times four, in every channel (alpha too: see the caller) */
        if (alpha) sb(b, "  %s = clamp(4.0 * (%s - 0.5) * (%s - 0.5), 0.0, 1.0);\n", dst, x, y);
        else sb(b, "  %s = vec3(clamp(4.0 * dot(%s - 0.5, %s - 0.5), 0.0, 1.0));\n", dst, x, y);
        break;
    case D3DTOP_MULTIPLYADD: sb(b, "  %s = %s + %s * %s;\n", dst, z, x, y); break;
    case D3DTOP_LERP:        sb(b, "  %s = mix(%s, %s, %s);\n", dst, y, x, z); break;
    default: break;                            /* disabled (or not done): what came in goes out */
    }
}
/* The heads of the programs, in the backend's language: the constants, the
 * texture and the varyings between the two stages. */
static int vk_lang(void) { return g_caps.lang == GFX_LANG_GLSL_VK450; }

/* What passes from the vertex stage to the pixel stage, a bit each: the two
 * colours, eight texture coordinates, the fog factor, eight more for what a
 * model 3 shader names otherwise (normals, tangents, binormals, positions
 * past the first), and the distances to the user clip planes (OpenGL ES 3.0
 * has no gl_ClipDistance: a pixel on the wrong side of one is discarded).
 * A program declares only those its pixel stage reads; in Vulkan each has
 * the location of its number, so the two stages agree. */
enum { VARY_D0 = 0, VARY_D1 = 1, VARY_T0 = 2, VARY_FOG = 10, VARY_X0 = 11, VARY_CLIP0 = 19, VARY_CLIP1 = 20, VARY_COUNT = 21 };
static const char *vary_name(int v, char *buf, size_t cap) {
    if (v == VARY_D0) return "v_d0";
    if (v == VARY_D1) return "v_d1";
    if (v == VARY_FOG) return "v_fog";
    if (v == VARY_CLIP0) return "v_clip0";
    if (v == VARY_CLIP1) return "v_clip1";
    if (v >= VARY_T0 && v < VARY_T0 + 8) snprintf(buf, cap, "v_t%d", v - VARY_T0);
    else snprintf(buf, cap, "v_x%d", v - VARY_X0);
    return buf;
}
/* The varying a model 3 input or output of a D3DDECLUSAGE and index goes through; -1: none. */
static int vary_of_usage(int usage, int index) {
    switch (usage) {
    case 10: return index <= 1 ? VARY_D0 + index : -1;                  /* COLOR */
    case 5:  return index <= 7 ? VARY_T0 + index : -1;                  /* TEXCOORD */
    case 11: return VARY_FOG;                                            /* FOG */
    case 3:  return index <= 1 ? VARY_X0 + index : -1;                  /* NORMAL */
    case 6:  return index <= 1 ? VARY_X0 + 2 + index : -1;              /* TANGENT */
    case 7:  return index <= 1 ? VARY_X0 + 4 + index : -1;              /* BINORMAL */
    case 0:  return index >= 1 && index <= 2 ? VARY_X0 + 5 + index : -1; /* POSITION1, 2 */
    }
    return -1;
}
static uint32_t varyings_read(const prog_key *k, const d3d9_vshader *ps) {
    uint32_t v = (k->clip & 15 ? 1u << VARY_CLIP0 : 0) | (k->clip & 0x30 ? 1u << VARY_CLIP1 : 0);
    if (!ps) {
        v |= 1u << VARY_D0 | 1u << VARY_D1;
        for (int i = 0; i < k->nstages; i++) if (k->st[i].kind) v |= 1u << (VARY_T0 + i);
        if (k->fog) v |= 1u << VARY_FOG;
        return v;
    }
    const d3d9_sm_info *in = &ps->info;
    if (in->major < 3) {
        if (in->in[0].declared) v |= 1u << VARY_D0;
        if (in->in[1].declared) v |= 1u << VARY_D1;
        for (int i = 0; i < 8; i++) if (in->texcoords >> i & 1) v |= 1u << (VARY_T0 + i);
        if (k->fog) v |= 1u << VARY_FOG;                  /* fog is still the device's below model 3 */
    } else {
        for (int i = 0; i < 10; i++) {
            if (!in->in[i].declared) continue;
            int s = vary_of_usage(in->in[i].usage, in->in[i].usage_index);
            if (s >= 0) v |= 1u << s;
        }
    }
    return v;
}
static void varyings(sbuf *b, uint32_t set, int out) {
    char nb[16];
    for (int v = 0; v < VARY_COUNT; v++) {
        if (!(set >> v & 1)) continue;
        const char *ty = v == VARY_FOG ? "float" : "vec4";
        if (vk_lang()) sb(b, "layout(location = %d) %s %s %s;\n", v, out ? "out" : "in", ty, vary_name(v, nb, sizeof nb));
        else sb(b, "%s %s %s;\n", out ? "out" : "in", ty, vary_name(v, nb, sizeof nb));
    }
}

/* The heads of the programs, in the backend's language: the constants and
 * the varyings between the two stages. */
static void vertex_head(sbuf *b, int nvc, uint32_t set) {
    if (vk_lang()) sb(b, "#version 450\nlayout(set = 0, binding = 0, std140) uniform VC { vec4 u_vc[%d]; };\n", nvc);
    else sb(b, "#version 300 es\nprecision highp float;\nprecision highp int;\nuniform vec4 u_vc[%d];\n", nvc);
    varyings(b, set, 1);
}
static void fragment_head(sbuf *b, int npc, uint32_t set) {
    if (vk_lang())
        sb(b, "#version 450\nlayout(set = 0, binding = 1, std140) uniform PC { vec4 u_pc[%d]; };\nlayout(location = 0) out vec4 o_color;\n", npc);
    else
        sb(b, "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler3D;\nprecision highp samplerCube;\n"
              "uniform vec4 u_pc[%d];\nlayout(location = 0) out vec4 o_color;\n", npc);
    varyings(b, set, 0);
}
static void sampler_decl(sbuf *b, int slot, int type) {
    const char *ty = type == D3D9_SM_TEX_CUBE ? "samplerCube" : type == D3D9_SM_TEX_VOLUME ? "sampler3D" : "sampler2D";
    if (vk_lang()) sb(b, "layout(set = 0, binding = %d) uniform %s u_t%d;\n", 2 + slot, ty, slot);
    else sb(b, "uniform highp %s u_t%d;\n", ty, slot);
}
/* sRGB: a value read decoded, a colour written encoded (the exact curve). */
static const char g_srgb_glsl[] =
    "vec4 srgb_dec(vec4 c) { vec3 x = max(c.rgb, vec3(0.0));\n"
    "  return vec4(mix(pow((x + 0.055) / 1.055, vec3(2.4)), x / 12.92, vec3(lessThanEqual(x, vec3(0.04045)))), c.a); }\n"
    "vec4 srgb_enc(vec4 c) { vec3 x = max(c.rgb, vec3(0.0));\n"
    "  return vec4(mix(1.055 * pow(x, vec3(1.0 / 2.4)) - 0.055, x * 12.92, vec3(lessThanEqual(x, vec3(0.0031308)))), c.a); }\n";
/* A shader's sampler sN at texture slot `slot` (a pixel sampler's own
 * number, a vertex sampler's after the sixteen): its declaration, and its
 * lookups as d3d9_sm.c writes them: a 2D one's a texture's or (shadow) a
 * depth comparison with the coordinate's z (hardware shadows), each other
 * through SRGB_sN, which decodes from sRGB where the sampler says so. */
static void shader_sampler(sbuf *b, int s, int slot, int type, int shadow, int srgb) {
    if (shadow) {
        if (vk_lang()) sb(b, "layout(set = 0, binding = %d) uniform sampler2DShadow u_t%d;\n", 2 + slot, slot);
        else sb(b, "uniform highp sampler2DShadow u_t%d;\n", slot);
    } else sampler_decl(b, slot, type);
    sb(b, "#define s%d u_t%d\n#define SRGB_s%d(x) %s\n", s, slot, s, srgb && !shadow ? "srgb_dec(x)" : "(x)");
    if (type != D3D9_SM_TEX_2D) return;
    if (shadow)
        sb(b, "#define TEX2D_s%d(c) vec4(texture(s%d, (c).xyz))\n#define TEX2DP_s%d(c) vec4(textureProj(s%d, (c)))\n"
              "#define TEX2DB_s%d(c) vec4(texture(s%d, (c).xyz))\n#define TEX2DL_s%d(c) vec4(textureLod(s%d, (c).xyz, (c).w))\n"
              "#define TEX2DD_s%d(c, x, y) vec4(textureGrad(s%d, (c).xyz, (x).xy, (y).xy))\n", s, s, s, s, s, s, s, s, s, s);
    else
        sb(b, "#define TEX2D_s%d(c) SRGB_s%d(texture(s%d, (c).xy))\n#define TEX2DP_s%d(c) SRGB_s%d(textureProj(s%d, (c)))\n"
              "#define TEX2DB_s%d(c) SRGB_s%d(texture(s%d, (c).xy, (c).w))\n#define TEX2DL_s%d(c) SRGB_s%d(textureLod(s%d, (c).xy, (c).w))\n"
              "#define TEX2DD_s%d(c, x, y) SRGB_s%d(textureGrad(s%d, (c).xy, (x).xy, (y).xy))\n", s, s, s, s, s, s, s, s, s, s, s, s, s, s, s);
}
/* What Direct3D 9 does after the pixel stage, shader or not: the alpha test
 * against u_aref, and below model 3 the fog (u_fogcolor, v_fog). */
static void fragment_end(sbuf *b, const prog_key *k, int fog) {
    static const char *const cmp[] = { "", "false", "a8 < u_aref", "a8 == u_aref", "a8 <= u_aref", "a8 > u_aref", "a8 != u_aref", "a8 >= u_aref", "true" };
    for (int i = 0; i < 6; i++)                /* the user clip planes: a pixel behind one goes */
        if (k->clip >> i & 1) sb(b, "  if (v_clip%d.%c < 0.0) discard;\n", i >> 2, "xyzw"[i & 3]);
    if (k->atest) sb(b, "  float a8 = floor(cur.a * 255.0 + 0.5);\n  if (!(%s)) discard;\n", cmp[k->atest]);
    if (fog) sb(b, "  cur.rgb = mix(u_fogcolor.rgb, cur.rgb, clamp(v_fog, 0.0, 1.0));\n");
    if (k->srgb_write) sb(b, "  cur = srgb_enc(cur);\n");
    sb(b, "  o_color = cur;\n}\n");
}

/* The texture coordinate a stage samples with: two for a 2D texture, three
 * for a cube or a volume, divided by the last one the matrix made when the
 * stage asks for projection. */
static void stage_lookup(sbuf *b, const ffp_stage *s, int i) {
    static const char last[4] = { 'x', 'y', 'z', 'w' };
    int count = s->xform & 7, proj = (s->xform & 8) && count >= 2;
    if (s->kind - 1 == D3D9_TEX_2D) {
        if (proj) sb(b, "  tex = texture(u_t%d, v_t%d.xy / v_t%d.%c);\n", i, i, i, last[count - 1]);
        else sb(b, "  tex = texture(u_t%d, v_t%d.xy);\n", i, i);
    } else if (s->kind - 1 == D3D9_TEX_VOLUME && proj && count == 4) sb(b, "  tex = texture(u_t%d, v_t%d.xyz / v_t%d.w);\n", i, i, i);
    else sb(b, "  tex = texture(u_t%d, v_t%d.xyz);\n", i, i);
}
static char *fragment_ffp(const prog_key *k, uint32_t set) {
    sbuf b = { 0 };
    fragment_head(&b, PC_COUNT, set);
    if (k->srgb_write) sb(&b, "%s", g_srgb_glsl);
    for (int i = 0; i < k->nstages; i++) if (k->st[i].kind) sampler_decl(&b, i, D3D9_SM_TEX_2D + k->st[i].kind - 1);
    sb(&b, "#define u_tfactor u_pc[%d]\n#define u_fogcolor u_pc[%d]\n#define u_aref u_pc[%d].x\nvoid main() {\n"
           "  vec4 dif = v_d0;\n  vec4 cur = dif;\n  vec4 tmp = vec4(0.0);\n  vec4 tex;\n  vec3 rgb;\n  float a;\n", PC_TFACTOR, PC_FOGCOLOR, PC_AREF);
    /* Stage by stage, as Direct3D's texture blending: each reads its texture,
     * works its colour and alpha from its arguments, and leaves the result in
     * CURRENT (or TEMP). A stage that reads no texture sees white. */
    for (int i = 0; i < k->nstages; i++) {
        const ffp_stage *s = &k->st[i];
        if (s->kind) stage_lookup(&b, s, i);
        else sb(&b, "  tex = vec4(1.0);\n");
        sb(&b, "  rgb = cur.rgb;\n  a = cur.a;\n");
        stage_op(&b, "rgb", s->cop, s->ca0, s->ca1, s->ca2, 0, i);
        stage_op(&b, "a", s->aop, s->aa0, s->aa1, s->aa2, 1, i);
        if (s->cop == D3DTOP_DOTPRODUCT3) sb(&b, "  a = rgb.r;\n");
        sb(&b, "  %s = clamp(vec4(rgb, a), 0.0, 1.0);\n", s->temp ? "tmp" : "cur");
    }
    if (k->spec_add) sb(&b, "  cur.rgb = min(cur.rgb + v_d1.rgb, 1.0);\n");
    fragment_end(&b, k, k->fog != 0);
    return b.s;
}

/* Where a shader's own constants end and the wrapper's begin (the integer
 * and bool registers, as vec4s of floats, only when it reads them). */
static int block_layout(const d3d9_sm_info *in, int limit, int extra, int *n, int *ci, int *cb) {
    *n = in->consts > 0 ? (in->consts > limit ? limit : in->consts) : 1;
    int at = *n + extra;
    *ci = in->iconsts || in->nidefs ? at : -1;
    if (*ci >= 0) at += 16;
    *cb = in->bconsts || in->nbdefs ? at : -1;
    if (*cb >= 0) at += 16;
    return at;
}
static void int_bool_macros(sbuf *b, const char *block, int ci, int cb) {
    if (ci >= 0) sb(b, "#define ci(k) ivec4(%s[%d + (k)])\n", block, ci);
    if (cb >= 0) sb(b, "#define cb(k) (%s[%d + (k)].x != 0.0)\n", block, cb);
}

static char *fragment_shader(const prog_key *k, const d3d9_vshader *ps, uint32_t set, prog *p) {
    const d3d9_sm_info *in = &ps->info;
    int n;
    p->npc = block_layout(in, 224, 2, &n, &p->pc_ci, &p->pc_cb);
    p->pc_fog = n, p->pc_aref = n + 1;
    sbuf b = { 0 };
    fragment_head(&b, p->npc, set);
    for (int i = 1; i < k->targets; i++) sb(&b, "layout(location = %d) out vec4 o_color%d;\n", i, i);
    if (k->srgb || k->srgb_write) sb(&b, "%s", g_srgb_glsl);
    for (int s = 0; s < 16; s++)
        if (in->sampler[s])
            shader_sampler(&b, s, s, in->sampler[s], in->sampler[s] == D3D9_SM_TEX_2D && (k->shadow >> s & 1), k->srgb >> s & 1);
    sb(&b, "#define c u_pc\n#define u_fogcolor u_pc[%d]\n#define u_aref u_pc[%d].x\n", p->pc_fog, p->pc_aref);
    int_bool_macros(&b, "u_pc", p->pc_ci, p->pc_cb);
    sb(&b, "#define ddx(x) dFdx(x)\n#define ddy(x) dFdy(x)\n");     /* both backends' y runs down the picture */
    if (in->major < 3) sb(&b, "vec4 v0 = vec4(1.0), v1 = vec4(0.0), t0, t1, t2, t3, t4, t5, t6, t7;\n");
    else for (int i = 0; i < 10; i++) if (in->in[i].declared) sb(&b, "vec4 v%d;\n", i);
    sb(&b, "vec4 vPos;\nfloat vFace;\nvec4 oC0, oC1, oC2, oC3;\nfloat oDepth;\n%s\nvoid main() {\n", ps->globals);
    sb(&b, "  vPos = vec4(gl_FragCoord.xy - 0.5, 0.0, 0.0);\n  vFace = gl_FrontFacing ? 1.0 : -1.0;\n  oC0 = vec4(0.0);\n  oDepth = gl_FragCoord.z;\n");
    char nb[16];
    if (in->major < 3) {
        if (set >> VARY_D0 & 1) sb(&b, "  v0 = v_d0;\n");
        if (set >> VARY_D1 & 1) sb(&b, "  v1 = v_d1;\n");
        for (int i = 0; i < 8; i++) if (set >> (VARY_T0 + i) & 1) sb(&b, "  t%d = v_t%d;\n", i, i);
    } else for (int i = 0; i < 10; i++) {
        if (!in->in[i].declared) continue;
        int s = vary_of_usage(in->in[i].usage, in->in[i].usage_index);
        if (s < 0) sb(&b, "  v%d = vec4(0.0);\n", i);
        else if (s == VARY_FOG) sb(&b, "  v%d = vec4(v_fog);\n", i);
        else sb(&b, "  v%d = %s;\n", i, vary_name(s, nb, sizeof nb));
    }
    sb(&b, "%s  vec4 cur = oC0;\n", ps->glsl);
    for (int i = 1; i < k->targets; i++) sb(&b, k->srgb_write ? "  o_color%d = srgb_enc(oC%d);\n" : "  o_color%d = oC%d;\n", i, i);
    if (in->outputs & 0x10u) sb(&b, "  gl_FragDepth = oDepth;\n");
    fragment_end(&b, k, k->fog && in->major < 3);
    return b.s;
}

/* The fog factor (1: none) from a depth d, when the pixel stage reads it. */
static void fog_lines(sbuf *b, const prog_key *k, uint32_t set, const char *own, const char *w, const char *z, const char *eye) {
    if (!(set >> VARY_FOG & 1)) return;
    const char *d = k->fog_by == FOG_BY_W ? w : k->fog_by == FOG_BY_Z ? z : eye;
    switch (k->fog) {
    case FOG_LINEAR: sb(b, "  v_fog = (u_fog.y - (%s)) / (u_fog.y - u_fog.x);\n", d); break;
    case FOG_EXP:    sb(b, "  v_fog = exp(-u_fog.z * (%s));\n", d); break;
    case FOG_EXP2:   sb(b, "  v_fog = exp(-(u_fog.z * (%s)) * (u_fog.z * (%s)));\n", d, d); break;
    case FOG_OWN:    sb(b, "  v_fog = %s;\n", own); break;
    default:         sb(b, "  v_fog = 1.0;\n"); break;
    }
}
/* The last line: Direct3D's clip-space p, moved half a pixel to where the
 * backend's pixel centres are (u_view.xy: 1 / the viewport's size), then as
 * the backend's clip space wants it. */
static void tail(sbuf *b, const prog_key *k, int planes) {
    /* the distances to the user clip planes (u_vc[planes + i], in Direct3D's clip space) */
    for (int h = 0; h < 2; h++) {
        if (!(k->clip >> (4 * h) & 15)) continue;
        sb(b, "  v_clip%d = vec4(", h);
        for (int j = 0; j < 4; j++) {
            int i = 4 * h + j;
            if (i < 6 && (k->clip >> i & 1)) sb(b, "dot(u_vc[%d], p)%s", planes + i, j < 3 ? ", " : "");
            else sb(b, "1.0%s", j < 3 ? ", " : "");
        }
        sb(b, ");\n");
    }
    sb(b, "  gl_Position = vec4(p.x + p.w * u_view.x, %s, %s, p.w);\n}\n",
       g_caps.flip_y ? "p.w * u_view.y - p.y" : "p.y - p.w * u_view.y", g_caps.z_minus1 ? "2.0 * p.z - p.w" : "p.z");
}
/* The varyings a vertex stage writes from Direct3D's outputs (oD0, oT3, ...). */
static void vertex_outputs(sbuf *b, uint32_t set, const char *d0, const char *d1, const char *const *t) {
    if (set >> VARY_D0 & 1) sb(b, "  v_d0 = %s;\n", d0);
    if (set >> VARY_D1 & 1) sb(b, "  v_d1 = %s;\n", d1);
    for (int i = 0; i < 8; i++) if (set >> (VARY_T0 + i) & 1) sb(b, "  v_t%d = %s;\n", i, t[i] ? t[i] : "vec4(0.0, 0.0, 0.0, 1.0)");
}

static char *vertex_shader(const prog_key *k, const d3d9_vshader *vs, uint32_t set, prog *p) {
    const d3d9_sm_info *in = &vs->info;
    for (int s = 4; s < 16; s++) if (in->sampler[s]) return NULL;          /* (a vertex shader has four samplers) */
    int n;
    p->nvc = block_layout(in, 256, 2 + (k->clip ? 6 : 0), &n, &p->vc_ci, &p->vc_cb);
    p->nconst = n, p->vc_clip = n + 2;
    sbuf b = { 0 };
    vertex_head(&b, p->nvc, set);
    for (int i = 0; i < 16; i++) if (in->in[i].declared) sb(&b, "layout(location = %d) in vec4 a_v%d;\nvec4 v%d;\n", i, i, i);
    if (k->srgb_vs) sb(&b, "%s", g_srgb_glsl);
    for (int s = 0; s < 4; s++)                        /* vertex texture fetch: the slots after the pixel stage's */
        if (in->sampler[s]) shader_sampler(&b, s, D3D9_VERTEX_SAMPLER0 + s, in->sampler[s], 0, k->srgb_vs >> s & 1);
    sb(&b, "#define c u_vc\n#define u_view u_vc[%d]\n#define u_fog u_vc[%d]\n", n, n + 1);
    int_bool_macros(&b, "u_vc", p->vc_ci, p->vc_cb);
    sb(&b, "vec4 oPos, oD0, oD1, oFog, oPts, oT0, oT1, oT2, oT3, oT4, oT5, oT6, oT7;\n");
    if (in->major >= 3) sb(&b, "vec4 o0, o1, o2, o3, o4, o5, o6, o7, o8, o9, o10, o11;\n");
    sb(&b, "%s\nvoid main() {\n", vs->globals);
    for (int i = 0; i < 16; i++) if (in->in[i].declared) sb(&b, "  v%d = a_v%d%s;\n", i, i, (k->colors >> i) & 1 ? ".zyxw" : "");
    sb(&b, "  oPos = vec4(0.0, 0.0, 0.0, 1.0);\n  oD0 = vec4(1.0);\n  oD1 = vec4(0.0);\n  oFog = vec4(1.0);\n  oPts = vec4(1.0);\n");
    for (int i = 0; i < 8; i++) sb(&b, "  oT%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
    if (in->major >= 3) for (int i = 0; i < 12; i++) sb(&b, "  o%d = vec4(0.0);\n", i);
    sb(&b, "%s", vs->glsl);
    if (in->major >= 3) {                              /* model 3's outputs by their dcl */
        char nb[16];
        for (int i = 0; i < 12; i++) {
            if (!in->out[i].declared) continue;
            int u = in->out[i].usage, x = in->out[i].usage_index;
            if (u == 0 && x == 0) sb(&b, "  oPos = o%d;\n", i);
            else if (u == 10 && x <= 1) sb(&b, "  oD%d = o%d;\n", x, i);
            else if (u == 5 && x <= 7) sb(&b, "  oT%d = o%d;\n", x, i);
            else if (u == 11) sb(&b, "  oFog = o%d;\n", i);
            else if (u == 4) sb(&b, "  oPts = o%d;\n", i);
            else {
                int s = vary_of_usage(u, x);
                if (s >= VARY_X0 && (set >> s & 1)) sb(&b, "  %s = o%d;\n", vary_name(s, nb, sizeof nb), i);
            }
        }
    }
    static const char *const ot[8] = { "oT0", "oT1", "oT2", "oT3", "oT4", "oT5", "oT6", "oT7" };
    sb(&b, "  vec4 p = oPos;\n");
    vertex_outputs(&b, set, "clamp(oD0, 0.0, 1.0)", "clamp(oD1, 0.0, 1.0)", ot);
    if (in->major < 3) for (int s = VARY_X0; s < VARY_X0 + 8; s++) if (set >> s & 1) sb(&b, "  v_x%d = vec4(0.0);\n", s - VARY_X0);
    fog_lines(&b, k, set, "oFog.x", "p.w", "p.z / p.w", "p.w");
    tail(&b, k, p->vc_clip);
    return b.s;
}

/* Stage i's texture coordinate (tcN), as Direct3D's fixed function makes it:
 * a set the vertex carries, or a vector in camera space (the normal, the
 * position, the reflection of the eye about the normal, or a sphere map
 * from it), then the stage's matrix. Before the matrix a coordinate is made
 * four long the way Direct3D does: a 1 after its last component, 0 after
 * that (so a 2D one's matrix moves it by its third row). */
static void ffp_coord(sbuf *b, const prog_key *k, int i, int rhw) {
    const ffp_stage *s = &k->st[i];
    int gen = rhw ? 0 : s->gen, xf = (s->xform & 7) != 0;
    switch (gen) {
    case 1: sb(b, "  vec4 tc%d = vec4(n, 1.0);\n", i); break;
    case 2: sb(b, "  vec4 tc%d = vec4(eye, 1.0);\n", i); break;
    case 3: sb(b, "  vec4 tc%d = vec4(reflect(normalize(eye), n), 1.0);\n", i); break;
    case 4:
        sb(b, "  vec3 r%d = reflect(normalize(eye), n);\n  float m%d = 2.0 * sqrt(r%d.x * r%d.x + r%d.y * r%d.y + (r%d.z + 1.0) * (r%d.z + 1.0));\n"
              "  vec4 tc%d = vec4(r%d.xy / max(m%d, 0.000001) + 0.5, %s);\n", i, i, i, i, i, i, i, i, i, i, i, xf ? "1.0, 0.0" : "0.0, 1.0");
        break;
    default: {
        int c = s->coord;
        if (!(k->tex >> c & 1)) { sb(b, "  vec4 tc%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i); break; }
        static const char *const pad[5] = { "a_t%d", "vec4(a_t%d.x, 1.0, 0.0, 0.0)", "vec4(a_t%d.xy, 1.0, 0.0)", "vec4(a_t%d.xyz, 1.0)", "a_t%d" };
        char e[48];
        snprintf(e, sizeof e, pad[xf && s->insize <= 4 ? s->insize : 0], c);
        sb(b, "  vec4 tc%d = %s;\n", i, e);
    } }
    if (xf) {
        int m = ffp_vc_base(k) + 4 * i;
        sb(b, "  tc%d = mat4(u_vc[%d], u_vc[%d], u_vc[%d], u_vc[%d]) * tc%d;\n", i, m, m + 1, m + 2, m + 3, i);
    }
}
static char *vertex_ffp(const prog_key *k, uint32_t set) {
    sbuf b = { 0 };
    vertex_head(&b, ffp_vc_size(k), set);
    sb(&b, "#define u_view u_vc[%d]\n#define u_fog u_vc[%d]\n", VC_VIEW, VC_FOG);
    sb(&b, "layout(location = 0) in vec4 a_pos;\nlayout(location = 1) in vec3 a_normal;\nlayout(location = 2) in vec4 a_d0;\n"
           "layout(location = 3) in vec4 a_d1;\n");
    /* the stages whose coordinate the pixel stage reads, and the sets they come from */
    int rhw = k->mode == MODE_RHW, normal = k->lighting;
    unsigned sets = 0;
    for (int i = 0; i < 8; i++) {
        if (!(set >> (VARY_T0 + i) & 1)) continue;
        int gen = rhw ? 0 : k->st[i].gen;
        if (!gen && (k->tex >> k->st[i].coord & 1)) sets |= 1u << k->st[i].coord;
        if (gen == 1 || gen >= 3) normal = 1;
    }
    for (int c = 0; c < 8; c++) if (sets >> c & 1) sb(&b, "layout(location = %d) in vec4 a_t%d;\n", 4 + c, c);
    char tn[8][8];
    const char *t[8] = { NULL };
    for (int i = 0; i < 8; i++) if (set >> (VARY_T0 + i) & 1) snprintf(tn[i], sizeof tn[i], "tc%d", i), t[i] = tn[i];
    const char *d0 = k->diffuse ? "a_d0.zyxw" : "vec4(1.0)", *d1 = k->specular ? "a_d1.zyxw" : "vec4(0.0, 0.0, 0.0, 1.0)";
    if (k->mode == MODE_RHW) {
        /* Already in pixels: the viewport is undone here so that the
         * backend's puts them back, and w is what the vertex says it was.
         * Pixel row 0 is the top: clip-space -1 where rows are stored
         * bottom first (the picture is drawn upside down there), +1 else. */
        sb(&b, "void main() {\n  float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;\n"
               "  vec2 q = (a_pos.xy + 0.5 - u_view.zw) * u_view.xy - 1.0;\n%s", g_caps.flip_y ? "" : "  q.y = -q.y;\n");
        for (int i = 0; i < 8; i++) if (t[i]) ffp_coord(&b, k, i, 1);
        vertex_outputs(&b, set, d0, d1, t);
        fog_lines(&b, k, set, k->specular ? "a_d1.w" : "1.0", "w", "a_pos.z", "w");
        sb(&b, "  gl_Position = vec4(q * w, %s, w);\n}\n", g_caps.z_minus1 ? "(a_pos.z * 2.0 - 1.0) * w" : "a_pos.z * w");
        return b.s;
    }
    sb(&b, "void main() {\n  mat4 u_wvp = mat4(u_vc[%d], u_vc[%d], u_vc[%d], u_vc[%d]);\n"
           "  mat4 u_wv = mat4(u_vc[%d], u_vc[%d], u_vc[%d], u_vc[%d]);\n"
           "  vec4 pos = vec4(a_pos.xyz, 1.0);\n  vec4 p = u_wvp * pos;\n  vec3 eye = (u_wv * pos).xyz;\n",
       VC_WVP, VC_WVP + 1, VC_WVP + 2, VC_WVP + 3, VC_WV, VC_WV + 1, VC_WV + 2, VC_WV + 3);
    if (normal) sb(&b, "  vec3 n = %s;\n", k->normal ? "normalize(mat3(u_wv) * a_normal)" : "vec3(0.0)");
    for (int i = 0; i < 8; i++) if (t[i]) ffp_coord(&b, k, i, 0);
    if (!k->lighting) vertex_outputs(&b, set, d0, d1, t);
    else {
        char mat0[16], mat1[16];
        snprintf(mat0, sizeof mat0, "u_vc[%d]", VC_MAT), snprintf(mat1, sizeof mat1, "u_vc[%d]", VC_MAT + 1);
        sb(&b, "  vec4 dsrc = %s;\n  vec4 asrc = %s;\n", k->dsrc == D3DMCS_COLOR1 ? d0 : k->dsrc == D3DMCS_COLOR2 ? d1 : mat0,
           k->asrc == D3DMCS_COLOR1 ? d0 : k->asrc == D3DMCS_COLOR2 ? d1 : mat1);
        sb(&b, "  vec3 col = u_vc[%d].rgb + asrc.rgb * u_vc[%d].rgb;\n", VC_MAT + 3, VC_AMB);
        for (int i = 0; i < 4; i++) {
            int pos = VC_LPOS + i, dir = VC_LDIR + i, dif = VC_LDIF + i, amb = VC_LAMB + i, att = VC_LATT + i, spot = VC_LSPOT + i;
            if (k->light[i] == D3DLIGHT_DIRECTIONAL)
                sb(&b, "  col += asrc.rgb * u_vc[%d].rgb + dsrc.rgb * u_vc[%d].rgb * max(dot(n, -u_vc[%d].xyz), 0.0);\n", amb, dif, dir);
            else if (k->light[i]) {
                sb(&b, "  {\n    vec3 to = u_vc[%d].xyz - eye;\n    float dist = length(to);\n    vec3 l = to / max(dist, 0.000001);\n"
                       "    float att = dist > u_vc[%d].x ? 0.0 : 1.0 / (u_vc[%d].y + u_vc[%d].z * dist + u_vc[%d].w * dist * dist);\n",
                   pos, att, att, att, att);
                if (k->light[i] == D3DLIGHT_SPOT)
                    sb(&b, "    float rho = dot(-l, u_vc[%d].xyz);\n"
                           "    att *= rho > u_vc[%d].x ? 1.0 : rho <= u_vc[%d].y ? 0.0 : "
                           "pow((rho - u_vc[%d].y) / (u_vc[%d].x - u_vc[%d].y), u_vc[%d].z);\n", dir, spot, spot, spot, spot, spot, spot);
                sb(&b, "    col += att * (asrc.rgb * u_vc[%d].rgb + dsrc.rgb * u_vc[%d].rgb * max(dot(n, l), 0.0));\n  }\n", amb, dif);
            }
        }
        vertex_outputs(&b, set, "clamp(vec4(col, dsrc.a), 0.0, 1.0)", "vec4(0.0, 0.0, 0.0, 1.0)", t);
    }
    for (int s = VARY_X0; s < VARY_X0 + 8; s++) if (set >> s & 1) sb(&b, "  v_x%d = vec4(0.0);\n", s - VARY_X0);
    fog_lines(&b, k, set, k->specular && !k->lighting ? "a_d1.w" : "1.0", "p.w", "p.z / p.w", "abs(eye.z)");
    tail(&b, k, ffp_vc_clip(k));
    return b.s;
}

static prog *program_new(const prog_key *k, const d3d9_vshader *vs, const d3d9_vshader *ps) {
    if (g_nprog >= 512) return NULL;
    prog *p = &g_prog[g_nprog++];
    memset(p, 0, sizeof *p);
    memcpy(&p->key, k, sizeof *k);             /* with its padding: keys are compared as bytes */
    uint32_t set = varyings_read(k, ps);
    char *vsrc = vs ? vertex_shader(k, vs, set, p) : vertex_ffp(k, set);
    char *fsrc = ps ? fragment_shader(k, ps, set, p) : fragment_ffp(k, set);
    if (!vsrc || !fsrc) {
        fprintf(stderr, "[d3d9] a program for vertex shader %d and pixel shader %d cannot be made (a vertex texture, or a sampler past s7): left out\n",
                k->vs, k->ps);
        free(vsrc), free(fsrc);
        return p;
    }
    DOING("compiling a vertex program");
    p->vs = g_gfx->shader_create(GFX_STAGE_VERTEX, vsrc);
    DOING("compiling a pixel program");
    p->fs = g_gfx->shader_create(GFX_STAGE_FRAGMENT, fsrc);
    if (g_trace) fprintf(stderr, "[d3d9] program %d: mode %d, vertex shader %d, pixel shader %d, declaration %d\n%s\n%s\n",
                         g_nprog, k->mode, k->vs, k->ps, k->decl, vsrc, fsrc);
    free(vsrc), free(fsrc);
    return p;
}
static prog *program_for(const prog_key *k, const d3d9_vshader *vs, const d3d9_vshader *ps) {      /* timed when one has to be made */
    static prog *last;                         /* a draw mostly wants the program of the draw before */
    if (last && !memcmp(&last->key, k, sizeof *k)) return last;
    for (int i = 0; i < g_nprog; i++) if (!memcmp(&g_prog[i].key, k, sizeof *k)) return last = &g_prog[i];
    uint64_t t0 = hle_now_ns();
    prog *p = program_new(k, vs, ps);
    hle_perf.program_ns += hle_now_ns() - t0, hle_perf.programs++;
    return last = p;
}

/* The pipelines already made, by what they were made from. */
#define PIPES 4096
static struct { gfx_pipeline_desc d; gfx_pipeline h; } g_pipes[PIPES];
static int g_npipes;
static uint64_t desc_hash(const gfx_pipeline_desc *d) {
    const uint8_t *p = (const uint8_t *)d;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof *d; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static gfx_pipeline pipeline_for(const gfx_pipeline_desc *d) {
    static gfx_pipeline_desc last;
    static gfx_pipeline last_h;
    if (last_h && !memcmp(&last, d, sizeof *d)) return last_h;
    static int16_t table[PIPES * 2];           /* open addressing: index + 1 */
    uint32_t at = (uint32_t)desc_hash(d) & (PIPES * 2 - 1);
    for (; table[at]; at = (at + 1) & (PIPES * 2 - 1))
        if (!memcmp(&g_pipes[table[at] - 1].d, d, sizeof *d)) { last = *d; return last_h = g_pipes[table[at] - 1].h; }
    if (g_npipes >= PIPES) return g_gfx->pipeline_create(d);
    uint64_t t0 = hle_now_ns();
    DOING("making a pipeline");
    gfx_pipeline h = g_gfx->pipeline_create(d);
    hle_perf.program_ns += hle_now_ns() - t0;
    g_pipes[g_npipes].d = *d, g_pipes[g_npipes].h = h;
    table[at] = (int16_t)(++g_npipes);
    last = *d;
    return last_h = h;
}

/* a * b, both as Direct3D keeps them (rows, vectors on the left) */
static void mat_mul(float *r, const float *a, const float *b) {
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
}

/* The texture stages as they will really be worked. One operation's
 * arguments, those it does not read made D3DTA_CURRENT; whether it reads
 * the texture. */
#define IS_TEX(a) (((a) & D3DTA_SELECTMASK) == D3DTA_TEXTURE)
static int settle_op(int *op, int *a0, int *a1, int *a2) {
    if (*op == D3DTOP_BUMPENVMAP || *op == D3DTOP_BUMPENVMAPLUMINANCE) {
        static int said;
        if (!said++) fprintf(stderr, "[d3d9] not done: bump mapping in the texture stages (the stage passes on what it gets)\n");
        *op = D3DTOP_DISABLE;
    }
    if (*op == D3DTOP_PREMODULATE || *op < D3DTOP_DISABLE || *op > D3DTOP_LERP) *op = D3DTOP_DISABLE;
    if (*op == D3DTOP_DISABLE) { *a0 = *a1 = *a2 = D3DTA_CURRENT; return 0; }
    if (*op != D3DTOP_MULTIPLYADD && *op != D3DTOP_LERP) *a0 = D3DTA_CURRENT;
    if (*op == D3DTOP_SELECTARG1) *a2 = D3DTA_CURRENT;
    else if (*op == D3DTOP_SELECTARG2) *a1 = D3DTA_CURRENT;
    return IS_TEX(*a0) || IS_TEX(*a1) || IS_TEX(*a2) || *op == D3DTOP_BLENDTEXTUREALPHA || *op == D3DTOP_BLENDTEXTUREALPHAPM;
}
/* Texture stage i, settled. 0 when its colour operation is off, which ends
 * the stages. A stage that would read a texture it does not have (or one of
 * a kind it cannot) passes on what it gets. */
static int settle_stage(ffp_stage *st, int i, const d3d9_texture *tex) {
    const uint32_t *t = d3d9.tss[i];
    int cop = (int)t[D3DTSS_COLOROP], aop = (int)t[D3DTSS_ALPHAOP];
    int ca0 = (int)t[D3DTSS_COLORARG0], ca1 = (int)t[D3DTSS_COLORARG1], ca2 = (int)t[D3DTSS_COLORARG2];
    int aa0 = (int)t[D3DTSS_ALPHAARG0], aa1 = (int)t[D3DTSS_ALPHAARG1], aa2 = (int)t[D3DTSS_ALPHAARG2];
    if (cop <= D3DTOP_DISABLE || cop > D3DTOP_LERP) return 0;
    int has = tex && !(tex->type != D3D9_TEX_2D && (tex->usage & D3DUSAGE_RENDERTARGET));
    int cuses = settle_op(&cop, &ca0, &ca1, &ca2), auses = settle_op(&aop, &aa0, &aa1, &aa2);
    if (!has && cuses) cop = D3DTOP_SELECTARG1, ca0 = ca1 = ca2 = D3DTA_CURRENT, cuses = 0;
    if (!has && auses) aop = D3DTOP_SELECTARG1, aa0 = aa1 = aa2 = D3DTA_CURRENT, auses = 0;
    st->cop = (uint8_t)cop, st->ca0 = (uint8_t)ca0, st->ca1 = (uint8_t)ca1, st->ca2 = (uint8_t)ca2;
    st->aop = (uint8_t)aop, st->aa0 = (uint8_t)aa0, st->aa1 = (uint8_t)aa1, st->aa2 = (uint8_t)aa2;
    st->temp = (uint8_t)((t[D3DTSS_RESULTARG] & D3DTA_SELECTMASK) == D3DTA_TEMP);
    st->kind = (uint8_t)(cuses || auses ? 1 + tex->type : 0);
    return 1;
}
#undef IS_TEX
/* Where stage i's coordinate comes from (fixed-function vertices only). */
static void stage_coords(ffp_stage *st, int i, const elem *const *sets) {
    static const uint8_t size[] = { 1, 2, 3, 4, 4, 4, 2, 4, 4, 2, 4, 2, 4 };   /* by D3DDECLTYPE, FLOAT1 to USHORT4N */
    const uint32_t *t = d3d9.tss[i];
    uint32_t tci = t[D3DTSS_TEXCOORDINDEX], ttf = t[D3DTSS_TEXTURETRANSFORMFLAGS];
    st->coord = (uint8_t)(tci & 7), st->gen = (uint8_t)(tci >> 16 <= 4 ? tci >> 16 : 0);
    int count = (int)(ttf & 0xFF) <= 4 ? (int)(ttf & 0xFF) : 4;
    st->xform = (uint8_t)(count | ((ttf & D3DTTFF_PROJECTED) ? 8 : 0));
    const elem *e = sets[st->coord];
    st->insize = (uint8_t)(count && !st->gen && e && e->type <= D3DDECLTYPE_USHORT4N ? size[e->type] : 0);
}

/* A stage's constants, with a version that moves only when they change: the
 * backend sends a program what it does not already have. One counter for
 * every block of a stage, so that two blocks never share a version. */
static uint32_t g_cversion[GFX_CONST_STAGES];
static void constants(gfx_stage st, const float *v, int n) {
    static float last[GFX_CONST_STAGES][VC_FFP_MAX][4];
    static int last_n[GFX_CONST_STAGES];
    static uint32_t version[GFX_CONST_STAGES];
    if (n > VC_FFP_MAX) n = VC_FFP_MAX;
    if (n != last_n[st] || version[st] != g_cversion[st] || memcmp(last[st], v, (size_t)n * 16)) {
        memcpy(last[st], v, (size_t)n * 16);
        last_n[st] = n, version[st] = ++g_cversion[st];
    }
    g_gfx->set_constants(st, &last[st][0][0], n, version[st]);
}

/* Fixed function's user clip planes are in world space: as planes in clip
 * space, where p_clip = p_world * view * projection, they are the inverse of
 * view * projection times each (as a column). None if it has no inverse. */
static int invert4(const float *m, float *r) {
    float a[4][8];
    for (int i = 0; i < 4; i++) for (int j = 0; j < 8; j++) a[i][j] = j < 4 ? m[i * 4 + j] : (j - 4 == i ? 1.0f : 0.0f);
    for (int c = 0; c < 4; c++) {
        int best = c;
        for (int i = c + 1; i < 4; i++) if (fabsf(a[i][c]) > fabsf(a[best][c])) best = i;
        if (fabsf(a[best][c]) < 1e-12f) return 0;
        if (best != c) for (int j = 0; j < 8; j++) { float t = a[c][j]; a[c][j] = a[best][j], a[best][j] = t; }
        float d = a[c][c];
        for (int j = 0; j < 8; j++) a[c][j] /= d;
        for (int i = 0; i < 4; i++) {
            if (i == c || a[i][c] == 0.0f) continue;
            float f = a[i][c];
            for (int j = 0; j < 8; j++) a[i][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) r[i * 4 + j] = a[i][4 + j];
    return 1;
}
static void clip_planes(float (*out)[4]) {
    float vp[16], inv[16];
    mat_mul(vp, d3d9.view, d3d9.proj);
    if (!invert4(vp, inv)) { memset(out, 0, 6 * 16); for (int i = 0; i < 6; i++) out[i][3] = 1.0f; return; }    /* nothing clipped */
    for (int i = 0; i < 6; i++)
        for (int r = 0; r < 4; r++)
            out[i][r] = inv[r * 4] * d3d9.clip[i][0] + inv[r * 4 + 1] * d3d9.clip[i][1] + inv[r * 4 + 2] * d3d9.clip[i][2] + inv[r * 4 + 3] * d3d9.clip[i][3];
}

/* A shader's integer and bool registers, the device's with the shader's own
 * defi/defb in place, as vec4s of floats in its block (at ci and cb; -1:
 * the shader reads none). */
static void int_bool_block(float (*c)[4], int ci, int cb, int32_t (*ints)[4], const uint8_t *bools, const d3d9_sm_info *in) {
    if (ci >= 0) {
        for (int k = 0; k < 16; k++) for (int j = 0; j < 4; j++) c[ci + k][j] = (float)ints[k][j];
        for (int i = 0; i < in->nidefs; i++)
            if (in->idef[i].reg >= 0 && in->idef[i].reg < 16) for (int j = 0; j < 4; j++) c[ci + in->idef[i].reg][j] = (float)in->idef[i].v[j];
    }
    if (cb >= 0) {
        for (int k = 0; k < 16; k++) c[cb + k][0] = bools[k] ? 1.0f : 0.0f, c[cb + k][1] = c[cb + k][2] = c[cb + k][3] = 0.0f;
        for (int i = 0; i < in->nbdefs; i++)
            if (in->bdef[i].reg >= 0 && in->bdef[i].reg < 16) c[cb + in->bdef[i].reg][0] = in->bdef[i].v ? 1.0f : 0.0f;
    }
}

/* HLE_D3D9_CENSUS=N: what the draws of every Nth frame were, in a few lines of the
 * log: how many of each kind, how large, and how many came with the same
 * program, texture and state as the draw before them (the ones that could
 * be drawn together). */
static struct {
    unsigned n, rhw, fixed, shader, user, dynamic, kept, indexed, upto4, upto16, upto64, more, lists, strips, fans, other;
    unsigned same_state, same_all, textured, sends, sent;
    uint64_t last_state, last_all;
} g_census;
static uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }
static void census_draw(const d3d9_draw *d, gfx_pipeline pl, int mode, gfx_texture tex, int streamed) {
    static const int which[] = { D3DRS_ALPHAREF, D3DRS_TEXTUREFACTOR, D3DRS_FOGSTART, D3DRS_FOGEND, D3DRS_FOGCOLOR };
    uint64_t h = mix(mix(1469598103934665603ull, pl), tex);
    for (unsigned i = 0; i < sizeof which / sizeof which[0]; i++) h = mix(h, d3d9.rs[which[i]]);
    h = mix(mix(mix(mix(h, d3d9.vp.x), d3d9.vp.y), d3d9.vp.w), d3d9.vp.h);
    h = mix(mix(h, (uintptr_t)d3d9.rt), (uintptr_t)d3d9.ds);
    h = mix(h, (uint64_t)d->prim);
    uint64_t all = h;
    if (mode == MODE_FIXED) {
        const uint32_t *w = (const uint32_t *)d3d9.world, *v = (const uint32_t *)d3d9.view, *pr = (const uint32_t *)d3d9.proj;
        for (int i = 0; i < 16; i++) all = mix(mix(mix(all, w[i]), v[i]), pr[i]);
    } else if (mode == MODE_SHADER) all = mix(all, d3d9.vsc_serial);
    g_census.n++;
    if (mode == MODE_RHW) g_census.rhw++; else if (mode == MODE_FIXED) g_census.fixed++; else g_census.shader++;
    if (d->user_verts) g_census.user++; else if (streamed) g_census.dynamic++; else g_census.kept++;
    if (d->indexed) g_census.indexed++;
    if (tex) g_census.textured++;
    if (d->num_vertices <= 4) g_census.upto4++; else if (d->num_vertices <= 16) g_census.upto16++; else if (d->num_vertices <= 64) g_census.upto64++; else g_census.more++;
    if (d->prim == D3DPT_TRIANGLELIST) g_census.lists++; else if (d->prim == D3DPT_TRIANGLESTRIP) g_census.strips++;
    else if (d->prim == D3DPT_TRIANGLEFAN) g_census.fans++; else g_census.other++;
    if (g_census.n > 1 && h == g_census.last_state) g_census.same_state++;
    if (g_census.n > 1 && all == g_census.last_all) g_census.same_all++;
    g_census.last_state = h, g_census.last_all = all;
}
static void census_say(void) {
    fprintf(stderr, "[d3d9] frame %u: %u draws; already transformed %u, fixed function %u, vertex shader %u; with a texture %u\n",
            d3d9.frame, g_census.n, g_census.rhw, g_census.fixed, g_census.shader, g_census.textured);
    fprintf(stderr, "[d3d9]   vertices with the draw %u, from a buffer the game rewrites %u, from one the backend keeps %u; indexed %u\n",
            g_census.user, g_census.dynamic, g_census.kept, g_census.indexed);
    fprintf(stderr, "[d3d9]   up to 4 vertices %u, up to 16 %u, up to 64 %u, more %u; lists %u, strips %u, fans %u, lines and points %u\n",
            g_census.upto4, g_census.upto16, g_census.upto64, g_census.more, g_census.lists, g_census.strips, g_census.fans, g_census.other);
    fprintf(stderr, "[d3d9]   as the draw before: pipeline, texture and state %u; and matrices or constants too %u\n",
            g_census.same_state, g_census.same_all);
    fprintf(stderr, "[d3d9]   a shader's constants sent %u times, %u of them each time\n",
            g_census.sends, g_census.sends ? g_census.sent / g_census.sends : 0);
    memset(&g_census, 0, sizeof g_census);
}

/* What a vertex is made of and which of it a program reads, worked out once
 * for each pairing of a layout (a declaration, or an FVF code) with a vertex
 * shader (or none) and kept: for every draw it was forty searches of the
 * layout, in a frame of nine hundred draws. */
typedef struct {
    int32_t decl;                   /* the declaration's number, or minus the FVF code */
    const d3d9_vshader *vs;
    int32_t vs_id;
    int nel;
    elem el[40];
    const elem *pos, *post, *d0, *d1, *n, *t0;
    const elem *arr[16];            /* what each of the program's inputs reads; NULL: nothing */
    unsigned colors;                /* the inputs that read a D3DCOLOR */
} layout;
static layout g_layout[64];
static int g_nlayout;
static const layout *layout_for(const d3d9_vshader *vs) {
    static const layout *last;
    static unsigned turn;
    int32_t decl = d3d9.decl ? d3d9.decl->id : -(int32_t)(d3d9.fvf & 0x7FFFFFFF), vs_id = vs ? vs->id : 0;
    if (last && last->decl == decl && last->vs == vs && last->vs_id == vs_id) return last;
    for (int i = 0; i < g_nlayout; i++)
        if (g_layout[i].decl == decl && g_layout[i].vs == vs && g_layout[i].vs_id == vs_id) return last = &g_layout[i];
    layout *l = &g_layout[g_nlayout < 64 ? g_nlayout++ : (int)(turn++ & 63)];      /* full: the seats are used again in turn */
    memset(l, 0, sizeof *l);
    l->decl = decl, l->vs = vs, l->vs_id = vs_id;
    if (d3d9.decl) {
        for (int i = 0; i < d3d9.decl->n && l->nel < 40; i++)
            if (d3d9.decl->el[i].stream < 16)
                l->el[l->nel++] = (elem){ d3d9.decl->el[i].offset, d3d9.decl->el[i].type, d3d9.decl->el[i].usage, d3d9.decl->el[i].index,
                                          d3d9.decl->el[i].stream };
    } else l->nel = elems_from_fvf(d3d9.fvf, l->el);
    l->pos = find_elem(l->el, l->nel, 0, 0), l->post = find_elem(l->el, l->nel, 9, 0);
    l->d0 = find_elem(l->el, l->nel, 10, 0), l->d1 = find_elem(l->el, l->nel, 10, 1);
    l->n = find_elem(l->el, l->nel, 3, 0), l->t0 = find_elem(l->el, l->nel, 5, 0);
    if (vs) {
        for (int i = 0; i < 16; i++)
            l->arr[i] = vs->info.in[i].declared ? find_elem(l->el, l->nel, vs->info.in[i].usage, vs->info.in[i].usage_index) : NULL;
    } else {
        l->arr[0] = l->post ? l->post : l->pos, l->arr[1] = l->n, l->arr[2] = l->d0, l->arr[3] = l->d1;
        for (int i = 0; i < 8; i++) l->arr[4 + i] = find_elem(l->el, l->nel, 5, i);    /* texture coordinate sets */
    }
    for (unsigned i = 0; i < 16; i++)
        if (l->arr[i] && l->arr[i]->type == D3DDECLTYPE_D3DCOLOR) l->colors |= 1u << i;
    return last = l;
}
static uint8_t vertex_format_of(int d3d_type) {
    static const uint8_t f[] = { GFX_VF_FLOAT1, GFX_VF_FLOAT2, GFX_VF_FLOAT3, GFX_VF_FLOAT4, GFX_VF_UBYTE4N, GFX_VF_UBYTE4,
                                 GFX_VF_SHORT2, GFX_VF_SHORT4, GFX_VF_UBYTE4N, GFX_VF_SHORT2N, GFX_VF_SHORT4N, GFX_VF_USHORT2N,
                                 GFX_VF_USHORT4N };
    return d3d_type >= 0 && d3d_type <= D3DDECLTYPE_USHORT4N ? f[d3d_type] : GFX_VF_COUNT;
}

/* A buffer the backend keeps, sent again when the guest has written it. */
static gfx_buffer static_buffer(d3d9_buffer *b, gfx_buffer_kind kind) {
    if (!b->hw) b->hw = g_gfx->buffer_create(kind, (size_t)b->size, hle_ptr(b->data)), b->dirty = 0;
    else if (b->dirty) g_gfx->buffer_update(b->hw, 0, (size_t)b->size, hle_ptr(b->data)), b->dirty = 0;
    return b->hw;
}

static void draw_one(const d3d9_draw *d);
void d3d9_draw_prims(const d3d9_draw *d) {
    hle_perf.draws++;
    if (!hle_perf_on) { draw_one(d); return; }
    uint64_t t0 = hle_now_ns();
    draw_one(d);
    hle_perf.draw_ns += hle_now_ns() - t0;
}
#define PHASE(i) do { if (tp) { uint64_t now_ = hle_now_ns(); hle_perf.phase_ns[i] += now_ - tp, tp = now_; } } while (0)
static void draw_one(const d3d9_draw *d) {
    uint64_t tp = hle_perf_phases ? hle_now_ns() : 0;
    const uint32_t *rs = d3d9.rs;
    if (!g_gfx || d->prim < 1 || d->prim > 6) return;

    /* what a vertex is made of */
    d3d9_vshader *vs = d3d9.vs, *ps = d3d9.ps;
    if ((vs && !vs->glsl) || (ps && !ps->glsl)) return;
    const layout *lay = layout_for(vs);
    /* The streams the program reads, each with its data (DrawPrimitiveUP's
     * vertices are stream 0, and only it), its stride, and whether it moves
     * per instance. Direct3D 9's instancing (SetStreamSourceFreq) draws an
     * indexed draw's vertices as many times as a stream's
     * D3DSTREAMSOURCE_INDEXEDDATA says, the D3DSTREAMSOURCE_INSTANCEDATA
     * streams an element each time. A stream with a stride of 0 gives every
     * vertex its first element: read here as per-instance at instance 0. An
     * input whose stream has no buffer reads 0, 0, 0, 1. */
    int up = d->user_verts != NULL, ninst = 1, strides[16] = { 0 };
    unsigned used = 0, per_inst = 0;
    for (int s = 0; s < 16 && d->indexed && !up; s++)
        if ((d3d9.stream[s].freq & D3DSTREAMSOURCE_INDEXEDDATA) && (d3d9.stream[s].freq & 0x3FFFFFFF) > 1) ninst = (int)(d3d9.stream[s].freq & 0x3FFFFFFF);
    for (int i = 0; i < 16; i++) {
        const elem *e = lay->arr[i];
        if (e && e->type <= D3DDECLTYPE_USHORT4N && (up ? e->stream == 0 : d3d9.stream[e->stream].vb != NULL)) used |= 1u << e->stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(used >> s & 1)) continue;
        strides[s] = up ? d->user_stride : (int)d3d9.stream[s].stride;
        if (!strides[s] || (ninst > 1 && (d3d9.stream[s].freq & D3DSTREAMSOURCE_INSTANCEDATA))) per_inst |= 1u << s;
    }
    int stride = strides[0];
    if (!lay->nel || !used || strides[0] < 0 || (up && stride <= 0)) return;

    /* the programs for this draw's state */
    prog_key k;
    memset(&k, 0, sizeof k);
    const elem *e_pos = lay->pos, *e_post = lay->post, *e_d0 = lay->d0, *e_d1 = lay->d1, *e_n = lay->n;
    gfx_texture targets[GFX_MAX_TARGETS];
    int nt = targets_now(targets);
    if (ps) {
        k.ps = ps->id, k.targets = (uint8_t)nt;
        for (int s = 0; s < 16; s++)                 /* hardware shadows: a 2D sampler with a depth texture to compare */
            if (ps->info.sampler[s] == D3D9_SM_TEX_2D && d3d9.tex[s] && (d3d9.tex[s]->usage & D3DUSAGE_DEPTHSTENCIL) &&
                d3d9_depth_compared(d3d9.tex[s]->fmt))
                k.shadow |= (uint16_t)(1u << s);
    }
    else                                        /* a pixel shader takes the texture stages' place */
        while (k.nstages < 8 && settle_stage(&k.st[k.nstages], k.nstages, d3d9.tex[k.nstages])) k.nstages++;
    /* sRGB: the samplers read decoded, the targets written encoded */
    if (ps) for (int s = 0; s < 16; s++) if (ps->info.sampler[s] && d3d9.ss[s][D3DSAMP_SRGBTEXTURE]) k.srgb |= (uint16_t)(1u << s);
    if (vs) for (int s = 0; s < 4; s++)
        if (vs->info.sampler[s] && d3d9.ss[D3D9_VERTEX_SAMPLER0 + s][D3DSAMP_SRGBTEXTURE]) k.srgb_vs |= (uint8_t)(1u << s);
    k.srgb_write = rs[D3DRS_SRGBWRITEENABLE] != 0;
    int perspective = d3d9.proj[3] != 0.0f || d3d9.proj[7] != 0.0f || d3d9.proj[11] != 0.0f || d3d9.proj[15] != 1.0f;
    if (rs[D3DRS_FOGENABLE]) {
        uint32_t table = rs[D3DRS_FOGTABLEMODE], vertex = rs[D3DRS_FOGVERTEXMODE];
        uint32_t m = table ? table : vertex;
        k.fog = (uint8_t)(m == D3DFOG_LINEAR ? FOG_LINEAR : m == D3DFOG_EXP ? FOG_EXP : m == D3DFOG_EXP2 ? FOG_EXP2 : FOG_OWN);
        k.fog_by = (uint8_t)(table ? (perspective ? FOG_BY_W : FOG_BY_Z) : FOG_BY_EYE);
        if (vs && !table) k.fog = FOG_OWN;     /* a vertex shader's fog is the number it writes */
    }
    if (rs[D3DRS_CLIPPING]) k.clip = (uint8_t)(rs[D3DRS_CLIPPLANEENABLE] & 63);
    k.atest = (uint8_t)(rs[D3DRS_ALPHATESTENABLE] ? (rs[D3DRS_ALPHAFUNC] >= 1 && rs[D3DRS_ALPHAFUNC] <= 7 ? rs[D3DRS_ALPHAFUNC] : 0) : 0);
    k.spec_add = (uint8_t)(rs[D3DRS_SPECULARENABLE] != 0);
    if (vs) {
        k.mode = MODE_SHADER, k.vs = vs->id, k.decl = lay->decl;
        k.colors = lay->colors;
    } else {
        if (!e_pos && !e_post) return;
        k.mode = (uint8_t)(e_post ? MODE_RHW : MODE_FIXED);
        if (k.mode == MODE_RHW) k.clip = 0;    /* transformed vertices are not clipped */
        k.diffuse = e_d0 != NULL, k.specular = e_d1 != NULL, k.normal = e_n != NULL;
        for (int i = 0; i < 8; i++) if (lay->arr[4 + i]) k.tex |= (uint8_t)(1u << i);
        /* each stage's coordinate the pixel stage reads: a sampling stage's, or a pixel shader's tN */
        uint32_t reads = varyings_read(&k, ps);
        for (int i = 0; i < 8; i++) if (reads >> (VARY_T0 + i) & 1) stage_coords(&k.st[i], i, &lay->arr[4]);
        if (k.mode == MODE_FIXED && rs[D3DRS_LIGHTING]) {
            k.lighting = 1;
            for (int i = 0; i < 4; i++) k.light[i] = (uint8_t)(d3d9.light[i].enabled ? d3d9.light[i].type : 0);
            int cv = rs[D3DRS_COLORVERTEX] != 0;
            k.dsrc = (uint8_t)(cv ? rs[D3DRS_DIFFUSEMATERIALSOURCE] : D3DMCS_MATERIAL);
            k.asrc = (uint8_t)(cv ? rs[D3DRS_AMBIENTMATERIALSOURCE] : D3DMCS_MATERIAL);
            if ((k.dsrc == D3DMCS_COLOR1 && !e_d0) || (k.dsrc == D3DMCS_COLOR2 && !e_d1)) k.dsrc = D3DMCS_MATERIAL;
            if ((k.asrc == D3DMCS_COLOR1 && !e_d0) || (k.asrc == D3DMCS_COLOR2 && !e_d1)) k.asrc = D3DMCS_MATERIAL;
        }
    }
    DOING("finding the program");
    prog *p = program_for(&k, vs, ps);
    if (!p || !p->vs || !p->fs) return;

    DOING("filling a texture");
    gfx_texture hwtex[GFX_TEX_SLOTS] = { 0 };     /* each slot's texture: a stage's, or a shader sampler's */
    /* a sampler's texture, if it is of the kind the shader declares (D3D9_SM_TEX_2D, _CUBE, _VOLUME in D3D9_TEX_* order) */
    if (ps) for (int s = 0; s < 16; s++) {
        if (ps->info.sampler[s] && d3d9.tex[s] && ps->info.sampler[s] - D3D9_SM_TEX_2D == d3d9.tex[s]->type) hwtex[s] = sampled_texture(d3d9.tex[s]);
    } else for (int s = 0; s < k.nstages; s++) if (k.st[s].kind) hwtex[s] = sampled_texture(d3d9.tex[s]);
    if (vs) for (int s = 0; s < 4; s++) {             /* the vertex samplers' */
        d3d9_texture *t = d3d9.tex[D3D9_VERTEX_SAMPLER0 + s];
        if (vs->info.sampler[s] && t && vs->info.sampler[s] - D3D9_SM_TEX_2D == t->type) hwtex[D3D9_VERTEX_SAMPLER0 + s] = sampled_texture(t);
    }
    PHASE(0);

    /* the pipeline: programs, the vertex layout, the fixed state */
    DOING("setting the state");
    gfx_pipeline_desc pd;
    memset(&pd, 0, sizeof pd);
    pd.vs = p->vs, pd.fs = p->fs;
    for (int s = 0; s < 16; s++) pd.stride[s] = (uint16_t)strides[s];
    pd.per_instance = (uint16_t)per_inst;
    for (unsigned i = 0; i < 16; i++) {
        const elem *e = lay->arr[i];
        if (!e || e->type > D3DDECLTYPE_USHORT4N || !(used >> e->stream & 1)) continue;
        pd.attrib[pd.nattribs].location = (uint8_t)i;
        pd.attrib[pd.nattribs].format = vertex_format_of(e->type);
        pd.attrib[pd.nattribs].stream = (uint8_t)e->stream;
        pd.attrib[pd.nattribs].offset = (uint16_t)e->offset;
        pd.nattribs++;
    }
    pd.topology = d->prim == D3DPT_POINTLIST ? GFX_TOPO_POINTS : d->prim <= D3DPT_LINESTRIP ? GFX_TOPO_LINES : GFX_TOPO_TRIANGLES;
    pd.cull = rs[D3DRS_CULLMODE] == D3DCULL_CW ? GFX_CULL_CW : rs[D3DRS_CULLMODE] == D3DCULL_CCW ? GFX_CULL_CCW : GFX_CULL_NONE;
    if (rs[D3DRS_FILLMODE] == 2 && g_caps.wireframe) pd.fill = 1;      /* D3DFILL_WIREFRAME */
    if (rs[D3DRS_ZENABLE] && d3d9.ds) {
        pd.depth_test = 1;
        pd.depth_func = (uint8_t)(rs[D3DRS_ZFUNC] >= 1 && rs[D3DRS_ZFUNC] <= 8 ? rs[D3DRS_ZFUNC] - 1 : GFX_CMP_ALWAYS);
        pd.depth_write = rs[D3DRS_ZWRITEENABLE] != 0;
    }
    if (rs[D3DRS_ALPHABLENDENABLE]) {
        int separate = rs[D3DRS_SEPARATEALPHABLENDENABLE] != 0;
        pd.blend = 1;
        pd.src = blend_of(rs[D3DRS_SRCBLEND], 0), pd.dst = blend_of(rs[D3DRS_DESTBLEND], 1);
        pd.src_a = separate ? blend_of(rs[D3DRS_SRCBLENDALPHA], 0) : pd.src;
        pd.dst_a = separate ? blend_of(rs[D3DRS_DESTBLENDALPHA], 1) : pd.dst;
        pd.op = blendop_of(rs[D3DRS_BLENDOP]), pd.op_a = separate ? blendop_of(rs[D3DRS_BLENDOPALPHA]) : pd.op;
    }
    static const int cwrs[GFX_MAX_TARGETS] = { D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1, D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3 };
    pd.ntargets = (uint8_t)nt;
    for (int i = 0; i < nt; i++) {             /* alpha is not written where the format keeps none */
        d3d9_surface *s = i ? d3d9.rt_more[i - 1] : d3d9.rt;
        uint32_t cw = rs[cwrs[i]];
        pd.write_mask[i] = (uint8_t)((cw & 7) | ((cw & 8) && s && d3d9_fmt_alpha(s->fmt) ? 8 : 0));
        gfx_format tf = s ? target_format(s->fmt) : GFX_FMT_NONE;
        pd.color_fmt[i] = (uint8_t)(tf ? tf : GFX_FMT_RGBA8);           /* the target's own (Vulkan checks the two agree) */
    }
    pd.depth_fmt = (uint8_t)(!d3d9.ds ? GFX_FMT_NONE : depth_format(d3d9.ds->fmt));
    if (pd.depth_test) {
        /* DEPTHBIAS is a share of the depth range; ours is in the format's steps
         * (a float format's: as for 23 bits, as DXVK takes it) */
        float bias = rs_float(D3DRS_DEPTHBIAS), slope = rs_float(D3DRS_SLOPESCALEDEPTHBIAS);
        float steps = pd.depth_fmt == GFX_FMT_D16 ? 65536.0f : pd.depth_fmt == GFX_FMT_D24S8 ? 16777216.0f : 8388608.0f;
        if (bias == bias && bias != 0.0f) pd.depth_bias = bias * steps;
        if (slope == slope && slope != 0.0f) pd.depth_bias_slope = slope;
    }
    if (rs[D3DRS_STENCILENABLE] && gfx_format_has_stencil((gfx_format)pd.depth_fmt)) {
        /* Clockwise faces take the stencil states; with two-sided stencil the
         * counter-clockwise ones take the CCW_ states, else the same. */
        pd.stencil = 1;
        pd.front = stencil_face(rs[D3DRS_STENCILFAIL], rs[D3DRS_STENCILZFAIL], rs[D3DRS_STENCILPASS], rs[D3DRS_STENCILFUNC]);
        pd.back = rs[D3DRS_TWOSIDEDSTENCILMODE]
                  ? stencil_face(rs[D3DRS_CCW_STENCILFAIL], rs[D3DRS_CCW_STENCILZFAIL], rs[D3DRS_CCW_STENCILPASS], rs[D3DRS_CCW_STENCILFUNC])
                  : pd.front;
        pd.stencil_read = (uint8_t)rs[D3DRS_STENCILMASK], pd.stencil_write = (uint8_t)rs[D3DRS_STENCILWRITEMASK];
    }
    gfx_pipeline pl = pipeline_for(&pd);
    if (!pl) return;
    dynamic_state(targets, nt);
    g_gfx->set_pipeline(pl);
    for (int s = 0; s < GFX_TEX_SLOTS; s++) {
        gfx_sampler sm = sampler_now(s);
        if (s < 16 && (k.shadow >> s & 1)) sm.compare = 1 + GFX_CMP_LEQUAL;     /* lit where the pixel is no farther than what the map saw */
        g_gfx->set_texture(s, hwtex[s], hwtex[s] ? &sm : NULL);
    }

    PHASE(1);
    DOING("setting uniforms");
    /* the constants: each block re-sent only when it changed */
    float vw = (float)(d3d9.vp.w ? d3d9.vp.w : 1), vh = (float)(d3d9.vp.h ? d3d9.vp.h : 1);
    float view[4], fog[4] = { rs_float(D3DRS_FOGSTART), rs_float(D3DRS_FOGEND), rs_float(D3DRS_FOGDENSITY), 0.0f };
    if (k.mode == MODE_RHW) view[0] = 2.0f / vw, view[1] = 2.0f / vh, view[2] = (float)d3d9.vp.x, view[3] = (float)d3d9.vp.y;
    else view[0] = 1.0f / vw, view[1] = 1.0f / vh, view[2] = view[3] = 0.0f;
    if (k.mode == MODE_SHADER) {
        /* A shader's block is its constants, which the game rewrites in
         * bursts: it is made again only when they, the shader, the view or
         * the fog have moved. Constants the shader defines itself win over
         * the device's. */
        static float c[258 + 6 + 32][4];
        static int32_t made_vs = -1;
        static unsigned made_serial;
        static float made_view[4], made_fog[4], made_clip[6][4];
        static uint8_t made_clipon;
        static uint32_t made_version;
        int n = p->nconst;
        if (made_vs != vs->id || made_serial != d3d9.vsc_serial || memcmp(made_view, view, 16) || memcmp(made_fog, fog, 16) ||
            made_clipon != k.clip || (k.clip && memcmp(made_clip, d3d9.clip, sizeof made_clip))) {
            memcpy(c, d3d9.vsc, (size_t)n * 16);
            for (int i = 0; i < vs->info.ndefs; i++)
                if (vs->info.def[i].reg >= 0 && vs->info.def[i].reg < n) memcpy(c[vs->info.def[i].reg], vs->info.def[i].v, 16);
            memcpy(c[n], view, 16), memcpy(c[n + 1], fog, 16);
            if (k.clip) memcpy(c[p->vc_clip], d3d9.clip, sizeof d3d9.clip);      /* a shader's planes are in clip space already */
            memcpy(made_clip, d3d9.clip, sizeof made_clip), made_clipon = k.clip;
            int_bool_block(c, p->vc_ci, p->vc_cb, d3d9.vsci, d3d9.vscb, &vs->info);
            made_vs = vs->id, made_serial = d3d9.vsc_serial;
            memcpy(made_view, view, 16), memcpy(made_fog, fog, 16);
            made_version = ++g_cversion[GFX_STAGE_VERTEX];
            if (g_census_frame && (d3d9.frame + 1) % g_census_frame == 0) g_census.sends++, g_census.sent += (unsigned)n;
        }
        g_gfx->set_constants(GFX_STAGE_VERTEX, &c[0][0], p->nvc, made_version);
    } else {
        float b[VC_FFP_MAX][4];
        memcpy(b[VC_VIEW], view, 16), memcpy(b[VC_FOG], fog, 16);
        int n = VC_RHW;
        if (k.mode == MODE_FIXED) {
            float wv[16], wvp[16];
            mat_mul(wv, d3d9.world, d3d9.view);
            mat_mul(wvp, wv, d3d9.proj);
            memcpy(b[VC_WVP], wvp, 64), memcpy(b[VC_WV], wv, 64);         /* rows here are columns there: the vector moves to the right */
            n = VC_UNLIT;
            if (k.lighting) {
                memset(b[VC_LPOS], 0, (size_t)(VC_LIT - VC_LPOS) * 16);
                const float *V = d3d9.view;
                for (int i = 0; i < 4; i++) {
                    const float *v = d3d9.light[i].v;
                    if (!k.light[i]) continue;
                    memcpy(b[VC_LDIF + i], v, 16), memcpy(b[VC_LAMB + i], v + 8, 16);
                    for (int j = 0; j < 3; j++) {
                        b[VC_LPOS + i][j] = v[12] * V[j] + v[13] * V[4 + j] + v[14] * V[8 + j] + V[12 + j];
                        b[VC_LDIR + i][j] = v[15] * V[j] + v[16] * V[4 + j] + v[17] * V[8 + j];
                    }
                    float len = sqrtf(b[VC_LDIR + i][0] * b[VC_LDIR + i][0] + b[VC_LDIR + i][1] * b[VC_LDIR + i][1] + b[VC_LDIR + i][2] * b[VC_LDIR + i][2]);
                    if (len > 0.0f) b[VC_LDIR + i][0] /= len, b[VC_LDIR + i][1] /= len, b[VC_LDIR + i][2] /= len;
                    b[VC_LATT + i][0] = v[18], b[VC_LATT + i][1] = v[20], b[VC_LATT + i][2] = v[21], b[VC_LATT + i][3] = v[22];
                    b[VC_LSPOT + i][0] = cosf(v[23] * 0.5f), b[VC_LSPOT + i][1] = cosf(v[24] * 0.5f), b[VC_LSPOT + i][2] = v[19];
                }
                memcpy(b[VC_MAT], d3d9.material, 64);
                color_of(rs[D3DRS_AMBIENT], b[VC_AMB]);
                n = VC_LIT;
            }
        }
        if (ffp_vc_clip(&k) > n)                /* the stages' texture matrices, a row a vec4 (the vector on the left) */
            for (int i = 0; i < 8; i++) memcpy(b[n + 4 * i], d3d9.texm[i], 64);
        n = ffp_vc_clip(&k);
        if (k.clip) {                           /* the planes, from world space into clip space */
            clip_planes(b + n);
            n += 6;
        }
        constants(GFX_STAGE_VERTEX, &b[0][0], n);
    }
    if (ps) {
        /* A pixel shader's block: its constants (its own defs in place),
         * the fog colour and alpha reference the device still applies, its
         * integer and bool registers. Made again only when one moved. */
        static float c[224 + 2 + 32][4];
        static int32_t made_ps = -1;
        static unsigned made_serial;
        static uint32_t made_fogc, made_aref, made_version;
        int n = p->pc_fog;
        uint32_t fogc = rs[D3DRS_FOGCOLOR], aref = rs[D3DRS_ALPHAREF] & 255;
        if (made_ps != ps->id || made_serial != d3d9.psc_serial || made_fogc != fogc || made_aref != aref) {
            memcpy(c, d3d9.psc, (size_t)n * 16);
            for (int i = 0; i < ps->info.ndefs; i++)
                if (ps->info.def[i].reg >= 0 && ps->info.def[i].reg < n) memcpy(c[ps->info.def[i].reg], ps->info.def[i].v, 16);
            color_of(fogc, c[p->pc_fog]);
            c[p->pc_aref][0] = (float)aref, c[p->pc_aref][1] = c[p->pc_aref][2] = c[p->pc_aref][3] = 0.0f;
            int_bool_block(c, p->pc_ci, p->pc_cb, d3d9.psci, d3d9.pscb, &ps->info);
            made_ps = ps->id, made_serial = d3d9.psc_serial, made_fogc = fogc, made_aref = aref;
            made_version = ++g_cversion[GFX_STAGE_FRAGMENT];
        }
        g_gfx->set_constants(GFX_STAGE_FRAGMENT, &c[0][0], p->npc, made_version);
    } else {
        float pc[PC_COUNT][4] = { { 0 } };
        color_of(rs[D3DRS_TEXTUREFACTOR], pc[PC_TFACTOR]);
        color_of(rs[D3DRS_FOGCOLOR], pc[PC_FOGCOLOR]);
        pc[PC_AREF][0] = (float)(rs[D3DRS_ALPHAREF] & 255);
        for (int i = 0; i < 8; i++) color_of(d3d9.tss[i][D3DTSS_CONSTANT], pc[PC_CONST0 + i]);
        constants(GFX_STAGE_FRAGMENT, &pc[0][0], PC_COUNT);
    }

    /* Vertices. A buffer the guest keeps rewriting, and vertices handed over
     * with the draw, are sent as just the vertices this draw uses, into the
     * stream; any other buffer is the backend's own copy. Either way vertex
     * 0 is the buffer's start (or the draw's base) and the draw says which
     * vertex is its first, so that draw after draw from one buffer says
     * nothing of arrays. */
    PHASE(2);
    DOING("sending vertices");
    int nidx = d->indexed ? (d->prim == D3DPT_TRIANGLELIST ? d->nprims * 3 : d->prim == D3DPT_LINELIST ? d->nprims * 2 :
                             d->prim == D3DPT_POINTLIST ? d->nprims : d->prim == D3DPT_LINESTRIP ? d->nprims + 1 : d->nprims + 2) : 0;
    d3d9_buffer *ib = d3d9.ib, *vb = d3d9.stream[0].vb;
    uint32_t vb_offset = d3d9.stream[0].offset;
    /* One stream (the common case, and the one the ring is cheapest for) or several */
    int single = used == 1 && !per_inst, streamed = up;
    if (single) streamed = up || (vb->usage & D3DUSAGE_DYNAMIC) || vb->pool == D3DPOOL_SYSTEMMEM;
    else for (int s = 0; s < 16; s++) {
        d3d9_buffer *b = d3d9.stream[s].vb;
        if ((used & ~per_inst) >> s & 1) streamed |= !up && ((b->usage & D3DUSAGE_DYNAMIC) || b->pool == D3DPOOL_SYSTEMMEM);
    }
    int first_vertex = d->indexed ? d->base + d->min_vertex : d->first;
    if (d->indexed && !d->user_index && !ib) return;
    if (g_census_frame && (d3d9.frame + 1) % g_census_frame == 0) census_draw(d, pl, k.mode, hwtex[0], streamed);
    gfx_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.prim = (uint8_t)(d->prim - 1);
    dd.instances = ninst;
    int first;                                 /* the first vertex of this draw, or what an index of 0 means */
    if (single && streamed) {
        const uint8_t *src = up ? d->user_verts + (size_t)(d->indexed ? d->min_vertex : 0) * (size_t)stride
                                : (const uint8_t *)hle_ptr(vb->data) + vb_offset + (size_t)first_vertex * (size_t)stride;
        size_t bytes = (size_t)d->num_vertices * (size_t)stride, at;
        if (!up && vb_offset + (size_t)(first_vertex + d->num_vertices) * (size_t)stride > (size_t)vb->size) return;
        g_gfx->stream(GFX_BUF_VERTEX, src, bytes, (size_t)stride, &dd.vb[0], &at);
        dd.vb_offset[0] = 0;
        first = (int)(at / (size_t)stride);
    } else if (single) {
        dd.vb[0] = static_buffer(vb, GFX_BUF_VERTEX);
        if (d->indexed) dd.vb_offset[0] = vb_offset + (size_t)d->base * (size_t)stride, first = 0;     /* its indices count from there */
        else dd.vb_offset[0] = vb_offset, first = d->first;
    } else {
        /* Several streams: each where its element 0 is. When one is
         * rewritten by the guest, this draw's vertices of every per-vertex
         * stream go through the ring (so that one index finds the same vertex
         * in all of them) and the indices count from the first of them. */
        for (int s = 0; s < 16; s++) {
            if (!(used >> s & 1)) continue;
            d3d9_buffer *b = up ? NULL : d3d9.stream[s].vb;
            size_t off = up ? 0 : d3d9.stream[s].offset, st = (size_t)strides[s], at;
            int dyn = up || (b->usage & D3DUSAGE_DYNAMIC) || b->pool == D3DPOOL_SYSTEMMEM;
            if (per_inst >> s & 1) {           /* from its element 0: instance data, or the one element of a stride of 0 */
                if (!dyn) { dd.vb[s] = static_buffer(b, GFX_BUF_VERTEX), dd.vb_offset[s] = off; continue; }
                size_t bytes = st ? st * (size_t)ninst : 256;
                if (off >= (size_t)b->size) return;
                if (off + bytes > (size_t)b->size) bytes = (size_t)b->size - off;
                g_gfx->stream(GFX_BUF_VERTEX, (const uint8_t *)hle_ptr(b->data) + off, bytes, 4, &dd.vb[s], &at);
                dd.vb_offset[s] = at;
            } else if (streamed) {
                const uint8_t *src = up ? d->user_verts + (size_t)(d->indexed ? d->min_vertex : 0) * st
                                        : (const uint8_t *)hle_ptr(b->data) + off + (size_t)first_vertex * st;
                if (!up && off + (size_t)(first_vertex + d->num_vertices) * st > (size_t)b->size) return;
                g_gfx->stream(GFX_BUF_VERTEX, src, (size_t)d->num_vertices * st, 4, &dd.vb[s], &at);
                dd.vb_offset[s] = at;
            } else {
                dd.vb[s] = static_buffer(b, GFX_BUF_VERTEX);
                dd.vb_offset[s] = off + (d->indexed ? (size_t)d->base * st : 0);
            }
        }
        first = streamed || d->indexed ? 0 : d->first;
    }

    PHASE(3);
    DOING("the draw call");
    if (!d->indexed) {
        dd.first = first, dd.count = d->num_vertices;
    } else if (streamed || d->user_index || (ib->usage & D3DUSAGE_DYNAMIC) || ib->pool == D3DPOOL_SYSTEMMEM) {
        /* The indices are sent with the draw too: as 32-bit ones, each moved
         * to where this draw's vertices are in the stream. */
        int bytes = d->user_index ? d->index_bytes : ib->fmt == D3DFMT_INDEX32 ? 4 : 2;
        const uint8_t *src = d->user_index ? d->user_index : (const uint8_t *)hle_ptr(ib->data) + (size_t)d->first * (size_t)bytes;
        uint32_t move = (uint32_t)first - (uint32_t)(streamed ? d->min_vertex : 0);
        if (!d->user_index && (size_t)(d->first + nidx) * (size_t)bytes > (size_t)ib->size) return;
        uint32_t *tmp = (uint32_t *)(void *)scratch((size_t)nidx * 4);
        if (!tmp) return;
        if (bytes == 2) for (int i = 0; i < nidx; i++) { uint16_t v; memcpy(&v, src + 2 * i, 2); tmp[i] = (uint32_t)v + move; }
        else for (int i = 0; i < nidx; i++) { uint32_t v; memcpy(&v, src + 4 * i, 4); tmp[i] = v + move; }
        g_gfx->stream(GFX_BUF_INDEX, tmp, (size_t)nidx * 4, 4, &dd.ib, &dd.ib_offset);
        dd.index_size = 4, dd.count = nidx;
    } else {
        int bytes = ib->fmt == D3DFMT_INDEX32 ? 4 : 2;
        dd.ib = static_buffer(ib, GFX_BUF_INDEX), dd.ib_offset = (size_t)d->first * (size_t)bytes, dd.index_size = (uint8_t)bytes, dd.count = nidx;
    }
    g_gfx->draw(&dd);
    PHASE(4);
    g_draws++;
    DOING("nothing");
}
#undef PHASE

/* ---- the picture, shown and saved --------------------------------------------------- */
void d3d9_draw_present(void) {
    if (!g_gfx) return;
    d3d9_window_due();
    uint64_t t0 = hle_now_ns(), t1;
    if (g_census.n) census_say();
    DOING("presenting");
    t1 = hle_now_ns();
    g_gfx->present(target_of(d3d9.back), d3d9.w, d3d9.h, hle_d3d9_vsync);
    hle_perf.swap_ns += hle_now_ns() - t1;
    d3d9_window_pump();
    hle_perf.present_ns += hle_now_ns() - t0;
    DOING("nothing");
}

/* A host's own picture (a frame of a movie it is playing itself): `rgba` is
 * w by h, top row first. It takes the place of the game's frame, as large as
 * fits with its shape kept, and is presented like one. Before a device
 * exists there is nowhere to show it. */
int hle_d3d9_show_picture(const uint8_t *rgba, int w, int h) {
    static gfx_texture pic;
    static int pw, ph;
    if (!d3d9.open || !g_gfx || w <= 0 || h <= 0) return -1;
    if (!pic || pw != w || ph != h) {
        if (pic) g_gfx->texture_destroy(pic);
        gfx_texture_desc d = { w, h, 1, GFX_FMT_RGBA8, GFX_USE_SAMPLED };
        pic = g_gfx->texture_create(&d), pw = w, ph = h;
        if (!pic) return -1;
    }
    g_gfx->texture_upload(pic, 0, 0, 0, 0, w, h, rgba, w * 4);
    int dw = d3d9.w, dh = d3d9.w * h / w;                     /* as large as fits the back buffer */
    if (dh > d3d9.h) dh = d3d9.h, dw = d3d9.h * w / h;
    gfx_texture back = target_of(d3d9.back);
    static const float black[4] = { 0, 0, 0, 1 };
    g_gfx->set_targets(&back, 1, 0);
    g_gfx->clear(GFX_CLEAR_COLOR, black, 1.0f, 0, 0, 0, d3d9.w, d3d9.h);
    int fr[4] = { 0, 0, w, h }, tr[4] = { (d3d9.w - dw) / 2, (d3d9.h - dh) / 2, (d3d9.w - dw) / 2 + dw, (d3d9.h - dh) / 2 + dh };
    g_gfx->blit(pic, fr, back, tr, 1);
    d3d9_draw_present();
    d3d9.frame++;
    if (hle_d3d9_frame_hook) hle_d3d9_frame_hook(d3d9.frame);
    return 0;
}

static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    static uint32_t tab[256];
    if (!tab[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; tab[i] = c; }
    crc = ~crc;
    while (n--) crc = tab[(crc ^ *p++) & 255] ^ (crc >> 8);
    return ~crc;
}
static void chunk(FILE *f, const char *type, const uint8_t *data, size_t n) {
    uint8_t len[4] = { (uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n };
    uint32_t crc = crc32_of(crc32_of(0, (const uint8_t *)type, 4), data, n);
    uint8_t tail_[4] = { (uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc };
    fwrite(len, 1, 4, f), fwrite(type, 1, 4, f);
    if (n) fwrite(data, 1, n, f);
    fwrite(tail_, 1, 4, f);
}
/* The back buffer as a PNG (not compressed: this is for test runs). */
int hle_d3d9_save_png(const char *path) {
    if (!d3d9.open || !g_gfx) return -1;
    int w = d3d9.w, h = d3d9.h;
    size_t row = 1 + (size_t)w * 3, raw = row * (size_t)h, blocks = (raw + 65534) / 65535;
    uint8_t *px = malloc((size_t)w * (size_t)h * 4), *z = malloc(2 + raw + blocks * 5 + 4);
    FILE *f = px && z ? fopen(path, "wb") : NULL;
    if (!f) { free(px), free(z); return -1; }
    if (g_gfx->texture_read(target_of(d3d9.back), 0, 0, w, h, px) != 0) memset(px, 0, (size_t)w * (size_t)h * 4);
    size_t n = 0, done = 0;
    uint32_t a = 1, b = 0;
    z[n++] = 0x78, z[n++] = 0x01;
    uint8_t *line = malloc(row);
    size_t in_block = 0;
    for (int y = 0; y < h; y++) {
        line[0] = 0;
        for (int x = 0; x < w; x++) memcpy(line + 1 + 3 * x, px + ((size_t)y * (size_t)w + (size_t)x) * 4, 3);
        for (size_t i = 0; i < row; i++) {
            if (!in_block) {
                size_t len = raw - done > 65535 ? 65535 : raw - done;
                z[n++] = done + len == raw, z[n++] = (uint8_t)len, z[n++] = (uint8_t)(len >> 8), z[n++] = (uint8_t)~len, z[n++] = (uint8_t)(~len >> 8);
                in_block = len;
            }
            z[n++] = line[i], in_block--, done++;
            a = (a + line[i]) % 65521, b = (b + a) % 65521;
        }
    }
    z[n++] = (uint8_t)(b >> 8), z[n++] = (uint8_t)b, z[n++] = (uint8_t)(a >> 8), z[n++] = (uint8_t)a;
    uint8_t head[13] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                         (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 2, 0, 0, 0 };
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    chunk(f, "IHDR", head, 13), chunk(f, "IDAT", z, n), chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(px), free(z), free(line);
    return 0;
}
unsigned long hle_d3d9_draws(void) { return g_draws; }
#endif /* HLE_WITH_D3D9 */
