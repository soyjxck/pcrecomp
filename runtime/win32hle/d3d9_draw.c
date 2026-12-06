/*
 * d3d9_draw.c — the Direct3D 9 state of d3d9.c, drawn through a gfx backend
 * (runtime/gfx/gfx.h; OpenGL ES 3 now).
 *
 * Fixed-function vertex processing and the one texture stage games of that
 * time used are programs written from the state a draw is made with and kept
 * by that state; an assembly vertex shader is its translation (d3d9_vs.c)
 * between the same head and tail. They are written in the backend's shader
 * language (gfx_caps.lang), and end with what its clip space needs
 * (gfx_caps.flip_y, .z_minus1) besides the half pixel between Direct3D's
 * pixel centres and everyone else's.
 *
 * A draw's state becomes a pipeline (programs, vertex layout and the fixed
 * state), a few dynamic states (targets, viewport, scissor, blend colour),
 * two blocks of constants (vertex and pixel, as vec4s) and a texture. What
 * did not change since the draw before is not said again.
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
 * else OpenGL ES; one that does not open gives way to OpenGL ES. */
const char *hle_d3d9_renderer;
int d3d9_draw_open(int w, int h, int headless) {
    const char *want = hle_d3d9_renderer ? hle_d3d9_renderer : getenv("HLE_D3D9_RENDERER");
    const gfx_backend *g = &gfx_gles;
#ifdef GFX_WITH_VULKAN
    if (want && !strcmp(want, "vulkan")) g = &gfx_vulkan;
#else
    if (want && strcmp(want, "gles")) fprintf(stderr, "[d3d9] renderer %s is not in this build: OpenGL ES\n", want);
#endif
    gfx_open_desc d = { hle_d3d9_title, w, h, headless, hle_d3d9_stream, hle_d3d9_read_quarter };
    gfx_yield = hle_yield;
    if (g->open(&d) != 0) {
        if (g == &gfx_gles) return -1;
        fprintf(stderr, "[d3d9] %s did not open: OpenGL ES instead\n", want);
        g = &gfx_gles;
        if (g->open(&d) != 0) return -1;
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

/* ---- targets ---------------------------------------------------------------------- */
static gfx_texture *hw_of(d3d9_surface *s) { return s->kind == D3D9_SURF_LEVEL ? &s->tex->hw : &s->hw; }
static int drawn_into(d3d9_surface *s) { return *hw_of(s) != 0; }
/* The backend's texture behind a surface that is drawn into, made on first
 * use (opaque black). */
static gfx_texture target_of(d3d9_surface *s) {
    gfx_texture *h = hw_of(s);
    if (!*h && g_gfx) {
        gfx_texture_desc d = { s->w, s->h, 1, GFX_FMT_RGBA8, GFX_USE_TARGET | GFX_USE_SAMPLED };
        *h = g_gfx->texture_create(&d);
    }
    return *h;
}
static gfx_texture depth_of(d3d9_surface *s) {
    if (!s || !g_gfx) return 0;
    if (!s->hw) {
        gfx_texture_desc d = { s->w, s->h, 1, s->fmt == D3DFMT_D16 || s->fmt == D3DFMT_D16_LOCKABLE ? GFX_FMT_D16 : GFX_FMT_D24S8,
                               GFX_USE_DEPTH };
        s->hw = g_gfx->texture_create(&d);
    }
    return s->hw;
}
void d3d9_draw_forget_surface(d3d9_surface *s) {
    if (s->kind != D3D9_SURF_LEVEL && s->hw) {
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
    g_gfx->texture_upload(p->hw, 0, 0, 0, s->w, s->h, px, s->w * (four ? 2 : 4));
    memcpy(p->bits, hle_ptr(s->bits), n);
    p->hash = hash, p->w = s->w, p->h = s->h, p->fmt = s->fmt, p->pitch = s->pitch, p->four = four;
    return p;
}
/* The picture for a texture just filled whole, found or made; NULL to fill its own. */
static d3d9_picture *picture_for(d3d9_texture *t) {
    d3d9_surface *s = t->level[0];
    if (!hle_d3d9_pictures || t->levels != 1 || t->refills < 2 || !s->bits || s->w > PICTURE_SIDE || s->h > PICTURE_SIDE)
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
    if (t->hw && g_gfx) g_gfx->texture_destroy(t->hw);
    t->hw = 0;
}

static gfx_texture drawn_name(const d3d9_texture *t) { return t->picture ? t->picture->hw : t->hw; }
static gfx_texture texture_ready(d3d9_texture *t);
static gfx_texture sampled_texture(d3d9_texture *t) {   /* timed when there is something to fill */
    if (!(t->usage & D3DUSAGE_RENDERTARGET) && t->hw && !t->dirty) return drawn_name(t);
    uint64_t t0 = hle_now_ns();
    gfx_texture h = texture_ready(t);
    hle_perf.texture_ns += hle_now_ns() - t0, hle_perf.textures++;
    return h;
}
static gfx_texture texture_ready(d3d9_texture *t) {
    if (t->usage & D3DUSAGE_RENDERTARGET) return target_of(t->level[0]);
    int fresh = !t->hw;
    if (fresh) {
        /* Made once, at the size and format it keeps, and filled again in
         * place: only what was written since. */
        int four = (hle_d3d9_upload & 1) && g_caps.rgba4 && four_bits(t->fmt);
        gfx_texture_desc d = { t->w, t->h, t->levels, four ? GFX_FMT_RGBA4 : GFX_FMT_RGBA8, GFX_USE_SAMPLED };
        if (!(t->hw = g_gfx->texture_create(&d))) return 0;
        t->hw_four = four;
    }
    if (!fresh && !t->dirty) return drawn_name(t);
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
        g_gfx->texture_upload(t->hw, i, x, y, w, h, px, w * (four ? 2 : 4));
        s->dirty = 0;
    }
    t->dirty = 0;
    return t->hw;
}
/* Sampler state 0, as the backend takes it. */
static gfx_sampler sampler_now(void) {
    const uint32_t *ss = d3d9.ss[0];
    gfx_sampler s;
    s.min = ss[D3DSAMP_MINFILTER] >= D3DTEXF_LINEAR ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST;
    s.mag = ss[D3DSAMP_MAGFILTER] >= D3DTEXF_LINEAR ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST;
    s.mip = ss[D3DSAMP_MIPFILTER] == D3DTEXF_NONE ? GFX_MIP_NONE : ss[D3DSAMP_MIPFILTER] >= D3DTEXF_LINEAR ? GFX_MIP_LINEAR : GFX_MIP_NEAREST;
    static const uint8_t wrap[] = { GFX_WRAP_REPEAT, GFX_WRAP_REPEAT, GFX_WRAP_MIRROR, GFX_WRAP_CLAMP, GFX_WRAP_BORDER, GFX_WRAP_CLAMP };
    s.u = wrap[ss[D3DSAMP_ADDRESSU] < 6 ? ss[D3DSAMP_ADDRESSU] : 0];
    s.v = wrap[ss[D3DSAMP_ADDRESSV] < 6 ? ss[D3DSAMP_ADDRESSV] : 0];
    s.aniso = (uint8_t)(ss[D3DSAMP_MINFILTER] == D3DTEXF_ANISOTROPIC && ss[D3DSAMP_MAXANISOTROPY] > 1
                        ? (ss[D3DSAMP_MAXANISOTROPY] > 16 ? 16 : ss[D3DSAMP_MAXANISOTROPY]) : 1);
    return s;
}

/* ---- pixels of a target, in and out -------------------------------------------------- */
int d3d9_draw_read(d3d9_surface *s, int x, int y, int w, int h, uint8_t *bgra) {
    if (!g_gfx) return -1;
    if (!drawn_into(s)) {                      /* nothing has touched it: black, without making it */
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) bgra[4 * i] = bgra[4 * i + 1] = bgra[4 * i + 2] = 0, bgra[4 * i + 3] = 255;
        return 0;
    }
    if (g_gfx->texture_read(*hw_of(s), x, y, w, h, bgra) != 0) return -1;
    swap_rb(bgra, (size_t)w * (size_t)h);
    if (!d3d9_fmt_alpha(s->fmt)) for (size_t i = 0; i < (size_t)w * (size_t)h; i++) bgra[4 * i + 3] = 255;
    return 0;
}
void d3d9_draw_upload(d3d9_surface *s, int x, int y, int w, int h, const uint8_t *bgra) {
    if (!g_gfx) return;
    uint8_t *px = scratch((size_t)w * (size_t)h * 4);
    if (!px) return;
    memcpy(px, bgra, (size_t)w * (size_t)h * 4);
    swap_rb(px, (size_t)w * (size_t)h);
    if (!d3d9_fmt_alpha(s->fmt)) for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[4 * i + 3] = 255;
    g_gfx->texture_upload(target_of(s), 0, x, y, w, h, px, w * 4);
}
void d3d9_draw_blit(d3d9_surface *from, const int *fr, d3d9_surface *to, const int *tr, int linear) {
    if (!g_gfx) return;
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

/* The targets, viewport and scissor: dynamic in every backend. */
static void dynamic_state(void) {
    g_gfx->set_targets(target_of(d3d9.rt), depth_of(d3d9.ds));
    g_gfx->set_viewport((int)d3d9.vp.x, (int)d3d9.vp.y, (int)d3d9.vp.w, (int)d3d9.vp.h, d3d9.vp.minz, d3d9.vp.maxz);
    g_gfx->set_scissor(d3d9.rs[D3DRS_SCISSORTESTENABLE] != 0, d3d9.scissor[0], d3d9.scissor[1],
                       d3d9.scissor[2] - d3d9.scissor[0], d3d9.scissor[3] - d3d9.scissor[1]);
    if (d3d9.rs[D3DRS_ALPHABLENDENABLE]) {
        float f[4];
        color_of(d3d9.rs[D3DRS_BLENDFACTOR], f);
        g_gfx->set_blend_color(f);
    }
    if (d3d9.rs[D3DRS_STENCILENABLE]) { static int said; if (!said++) fprintf(stderr, "[d3d9] not done: the stencil buffer\n"); }
}

void d3d9_draw_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil) {
    if (!g_gfx) return;
    uint64_t t0 = hle_now_ns();
    DOING("clearing");
    float f[4];
    color_of(color, f);
    if (!d3d9_fmt_alpha(d3d9.rt->fmt)) f[3] = 1.0f;
    g_gfx->set_targets(target_of(d3d9.rt), depth_of(d3d9.ds));
    unsigned fl = (flags & D3DCLEAR_TARGET ? GFX_CLEAR_COLOR : 0) | (flags & D3DCLEAR_ZBUFFER ? GFX_CLEAR_DEPTH : 0) |
                  (flags & D3DCLEAR_STENCIL ? GFX_CLEAR_STENCIL : 0);
    g_gfx->clear(fl, f, z, stencil, (int)d3d9.vp.x, (int)d3d9.vp.y, (int)d3d9.vp.w, (int)d3d9.vp.h);   /* Direct3D clears the viewport */
    hle_perf.clear_ns += hle_now_ns() - t0;
    DOING("nothing");
}

/* ---- programs --------------------------------------------------------------------------- */
enum { MODE_RHW, MODE_FIXED, MODE_SHADER };
enum { FOG_OFF, FOG_LINEAR, FOG_EXP, FOG_EXP2, FOG_OWN };
enum { FOG_BY_W, FOG_BY_Z, FOG_BY_EYE };
typedef struct {
    uint8_t mode, diffuse, specular, tex, normal;      /* how vertices come, and what they carry */
    uint8_t lighting, light[4];                        /* fixed function: lights on, and the kind of each of four */
    uint8_t dsrc, asrc;                                /* where a lit vertex's diffuse and ambient come from */
    uint8_t fog, fog_by;
    uint8_t cop, ca1, ca2, aop, aa1, aa2, sample;      /* texture stage 0, settled */
    uint8_t atest, spec_add;
    int32_t vs, decl;
    uint32_t colors;                                   /* shader inputs that are D3DCOLOR, a bit each */
} prog_key;
typedef struct {
    prog_key key;
    gfx_shader vs, fs;
    int nconst;                                        /* a vertex shader's constants */
} prog;
static prog g_prog[512];
static int g_nprog;

/* The vertex constants (u_vc), by vec4. Fixed function and transformed
 * vertices: */
enum { VC_VIEW = 0, VC_FOG, VC_WVP, VC_WV = VC_WVP + 4, VC_MAT = VC_WV + 4, VC_AMB = VC_MAT + 4, VC_LPOS, VC_LDIR = VC_LPOS + 4,
       VC_LDIF = VC_LDIR + 4, VC_LAMB = VC_LDIF + 4, VC_LATT = VC_LAMB + 4, VC_LSPOT = VC_LATT + 4, VC_LIT = VC_LSPOT + 4 };
#define VC_RHW   2          /* view, fog */
#define VC_UNLIT VC_MAT     /* and the two matrices */
/* A vertex shader's: its own constants first, then view and fog. The pixel
 * constants (u_pc): the texture factor, the fog colour, the alpha reference. */
enum { PC_TFACTOR = 0, PC_FOGCOLOR, PC_AREF, PC_COUNT };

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

typedef struct { int offset, type, usage, index; } elem;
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

static const char *stage_arg(int arg, int alpha) {
    static char out[4][48];
    static int turn;
    static const char *const base[] = { "dif", "cur", "tex", "u_tfactor", "v_d1" };
    char *o = out[turn++ & 3];
    int sel = arg & D3DTA_SELECTMASK;
    const char *b = sel < 5 ? base[sel] : "cur";
    const char *part = alpha || (arg & D3DTA_ALPHAREPLICATE) ? (alpha ? ".a" : ".aaa") : ".rgb";
    if (arg & D3DTA_COMPLEMENT) snprintf(o, 48, "(1.0 - %s%s)", b, part);
    else snprintf(o, 48, "%s%s", b, part);
    return o;
}
static void stage_op(sbuf *b, const char *dst, int op, int a1, int a2, int alpha) {
    const char *x = stage_arg(a1, alpha), *y = stage_arg(a2, alpha);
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
    default: break;                            /* disabled: what came in goes out */
    }
}
/* The heads of the programs, in the backend's language: the constants, the
 * texture and the varyings between the two stages. */
static int vk_lang(void) { return g_caps.lang == GFX_LANG_GLSL_VK450; }
static void vertex_head(sbuf *b, int nvc) {
    if (vk_lang())
        sb(b, "#version 450\nlayout(set = 0, binding = 0, std140) uniform VC { vec4 u_vc[%d]; };\n"
              "layout(location = 0) out vec4 v_d0;\nlayout(location = 1) out vec4 v_d1;\nlayout(location = 2) out vec4 v_t0;\n"
              "layout(location = 3) out float v_fog;\n", nvc);
    else
        sb(b, "#version 300 es\nprecision highp float;\nuniform vec4 u_vc[%d];\n"
              "out vec4 v_d0;\nout vec4 v_d1;\nout vec4 v_t0;\nout float v_fog;\n", nvc);
}
static void fragment_head(sbuf *b) {
    if (vk_lang())
        sb(b, "#version 450\nlayout(set = 0, binding = 2) uniform sampler2D u_t0;\n"
              "layout(set = 0, binding = 1, std140) uniform PC { vec4 u_pc[%d]; };\n"
              "layout(location = 0) in vec4 v_d0;\nlayout(location = 1) in vec4 v_d1;\nlayout(location = 2) in vec4 v_t0;\n"
              "layout(location = 3) in float v_fog;\nlayout(location = 0) out vec4 o_color;\n", PC_COUNT);
    else
        sb(b, "#version 300 es\nprecision highp float;\nuniform sampler2D u_t0;\nuniform vec4 u_pc[%d];\n"
              "in vec4 v_d0;\nin vec4 v_d1;\nin vec4 v_t0;\nin float v_fog;\nout vec4 o_color;\n", PC_COUNT);
}
static char *fragment_source(const prog_key *k) {
    sbuf b = { 0 };
    static const char *const cmp[] = { "", "false", "a8 < u_aref", "a8 == u_aref", "a8 <= u_aref", "a8 > u_aref", "a8 != u_aref", "a8 >= u_aref", "true" };
    fragment_head(&b);
    sb(&b, "#define u_tfactor u_pc[%d]\n#define u_fogcolor u_pc[%d]\n#define u_aref u_pc[%d].x\nvoid main() {\n"
           "  vec4 dif = v_d0;\n  vec4 cur = dif;\n", PC_TFACTOR, PC_FOGCOLOR, PC_AREF);
    sb(&b, k->sample ? "  vec4 tex = texture(u_t0, v_t0.xy);\n" : "  vec4 tex = vec4(1.0);\n");
    sb(&b, "  vec3 rgb = cur.rgb;\n  float a = cur.a;\n");
    stage_op(&b, "rgb", k->cop, k->ca1, k->ca2, 0);
    stage_op(&b, "a", k->aop, k->aa1, k->aa2, 1);
    sb(&b, "  cur = clamp(vec4(rgb, a), 0.0, 1.0);\n");
    if (k->atest) sb(&b, "  float a8 = floor(cur.a * 255.0 + 0.5);\n  if (!(%s)) discard;\n", cmp[k->atest]);
    if (k->spec_add) sb(&b, "  cur.rgb = min(cur.rgb + v_d1.rgb, 1.0);\n");
    if (k->fog) sb(&b, "  cur.rgb = mix(u_fogcolor.rgb, cur.rgb, clamp(v_fog, 0.0, 1.0));\n");
    sb(&b, "  o_color = cur;\n}\n");
    return b.s;
}
/* The fog factor (1: none) from a depth d. */
static void fog_lines(sbuf *b, const prog_key *k, const char *own, const char *w, const char *z, const char *eye) {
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
static void tail(sbuf *b) {
    sb(b, "  gl_Position = vec4(p.x + p.w * u_view.x, %s, %s, p.w);\n}\n",
       g_caps.flip_y ? "p.w * u_view.y - p.y" : "p.y - p.w * u_view.y", g_caps.z_minus1 ? "2.0 * p.z - p.w" : "p.z");
}
static char *vertex_source(const prog_key *k, const d3d9_vshader *vs) {
    sbuf b = { 0 };
    if (k->mode == MODE_SHADER) {
        int n = vs->info.consts > 0 ? (vs->info.consts > 256 ? 256 : vs->info.consts) : 1;
        vertex_head(&b, n + 2);
        sb(&b, "#define c u_vc\n#define u_view u_vc[%d]\n#define u_fog u_vc[%d]\n", n, n + 1);
        for (int i = 0; i < 16; i++) if (vs->info.in[i].declared) sb(&b, "layout(location = %d) in vec4 a_v%d;\n", i, i);
        sb(&b, "void main() {\n");
        for (int i = 0; i < 16; i++)
            if (vs->info.in[i].declared) sb(&b, "  vec4 v%d = a_v%d%s;\n", i, i, (k->colors >> i) & 1 ? ".zyxw" : "");
            else sb(&b, "  vec4 v%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
        sb(&b, "  vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0), oD0 = vec4(1.0), oD1 = vec4(0.0), oFog = vec4(1.0), oPts = vec4(1.0);\n");
        for (int i = 0; i < 8; i++) sb(&b, "  vec4 oT%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
        sb(&b, "%s\n", vs->glsl);
        sb(&b, "  vec4 p = oPos;\n  v_d0 = clamp(oD0, 0.0, 1.0);\n  v_d1 = clamp(oD1, 0.0, 1.0);\n  v_t0 = oT0;\n");
        fog_lines(&b, k, "oFog.x", "p.w", "p.z / p.w", "p.w");
        tail(&b);
        return b.s;
    }
    int n = k->mode == MODE_RHW ? VC_RHW : k->lighting ? VC_LIT : VC_UNLIT;
    vertex_head(&b, n);
    sb(&b, "#define u_view u_vc[%d]\n#define u_fog u_vc[%d]\n", VC_VIEW, VC_FOG);
    sb(&b, "layout(location = 0) in vec4 a_pos;\nlayout(location = 1) in vec3 a_normal;\nlayout(location = 2) in vec4 a_d0;\n"
           "layout(location = 3) in vec4 a_d1;\nlayout(location = 4) in vec4 a_t0;\n");
    const char *d0 = k->diffuse ? "a_d0.zyxw" : "vec4(1.0)", *d1 = k->specular ? "a_d1.zyxw" : "vec4(0.0, 0.0, 0.0, 1.0)";
    if (k->mode == MODE_RHW) {
        /* Already in pixels: the viewport is undone here so that the
         * backend's puts them back, and w is what the vertex says it was.
         * Pixel row 0 is the top: clip-space -1 where rows are stored
         * bottom first (the picture is drawn upside down there), +1 else. */
        sb(&b, "void main() {\n  float w = a_pos.w != 0.0 ? 1.0 / a_pos.w : 1.0;\n"
               "  vec2 q = (a_pos.xy + 0.5 - u_view.zw) * u_view.xy - 1.0;\n%s"
               "  v_d0 = %s;\n  v_d1 = %s;\n  v_t0 = %s;\n", g_caps.flip_y ? "" : "  q.y = -q.y;\n",
           d0, d1, k->tex ? "a_t0" : "vec4(0.0, 0.0, 0.0, 1.0)");
        fog_lines(&b, k, "v_d1.a", "w", "a_pos.z", "w");
        sb(&b, "  gl_Position = vec4(q * w, %s, w);\n}\n", g_caps.z_minus1 ? "(a_pos.z * 2.0 - 1.0) * w" : "a_pos.z * w");
        return b.s;
    }
    sb(&b, "void main() {\n  mat4 u_wvp = mat4(u_vc[%d], u_vc[%d], u_vc[%d], u_vc[%d]);\n"
           "  mat4 u_wv = mat4(u_vc[%d], u_vc[%d], u_vc[%d], u_vc[%d]);\n"
           "  vec4 pos = vec4(a_pos.xyz, 1.0);\n  vec4 p = u_wvp * pos;\n  vec3 eye = (u_wv * pos).xyz;\n",
       VC_WVP, VC_WVP + 1, VC_WVP + 2, VC_WVP + 3, VC_WV, VC_WV + 1, VC_WV + 2, VC_WV + 3);
    if (!k->lighting) sb(&b, "  v_d0 = %s;\n  v_d1 = %s;\n", d0, d1);
    else {
        char mat0[16], mat1[16];
        snprintf(mat0, sizeof mat0, "u_vc[%d]", VC_MAT), snprintf(mat1, sizeof mat1, "u_vc[%d]", VC_MAT + 1);
        sb(&b, "  vec3 n = %s;\n", k->normal ? "normalize(mat3(u_wv) * a_normal)" : "vec3(0.0)");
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
        sb(&b, "  v_d0 = clamp(vec4(col, dsrc.a), 0.0, 1.0);\n  v_d1 = vec4(0.0, 0.0, 0.0, 1.0);\n");
    }
    sb(&b, "  v_t0 = %s;\n", k->tex ? "a_t0" : "vec4(0.0, 0.0, 0.0, 1.0)");
    fog_lines(&b, k, "v_d1.a", "p.w", "p.z / p.w", "abs(eye.z)");
    tail(&b);
    return b.s;
}
static prog *program_new(const prog_key *k, const d3d9_vshader *vs) {
    if (g_nprog >= 512) return NULL;
    prog *p = &g_prog[g_nprog++];
    memset(p, 0, sizeof *p);
    memcpy(&p->key, k, sizeof *k);             /* with its padding: keys are compared as bytes */
    char *vsrc = vertex_source(k, vs), *fsrc = fragment_source(k);
    DOING("compiling a vertex program");
    p->vs = g_gfx->shader_create(GFX_STAGE_VERTEX, vsrc);
    DOING("compiling a pixel program");
    p->fs = g_gfx->shader_create(GFX_STAGE_FRAGMENT, fsrc);
    if (g_trace) fprintf(stderr, "[d3d9] program %d: mode %d, shader %d, declaration %d\n%s\n%s\n", g_nprog, k->mode, k->vs, k->decl, vsrc, fsrc);
    free(vsrc), free(fsrc);
    p->nconst = vs ? (vs->info.consts > 256 ? 256 : vs->info.consts > 0 ? vs->info.consts : 1) : 0;
    return p;
}
static prog *program_for(const prog_key *k, const d3d9_vshader *vs) {      /* timed when one has to be made */
    static prog *last;                         /* a draw mostly wants the program of the draw before */
    if (last && !memcmp(&last->key, k, sizeof *k)) return last;
    for (int i = 0; i < g_nprog; i++) if (!memcmp(&g_prog[i].key, k, sizeof *k)) return last = &g_prog[i];
    uint64_t t0 = hle_now_ns();
    prog *p = program_new(k, vs);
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

/* Texture stage 0 as it will really be worked: a stage that names a texture
 * when none is set passes on what came in, as Direct3D does. */
static void settle_stage(prog_key *k, int has_tex) {
    const uint32_t *t = d3d9.tss[0];
    int cop = (int)t[D3DTSS_COLOROP], aop = (int)t[D3DTSS_ALPHAOP];
    int ca1 = (int)t[D3DTSS_COLORARG1], ca2 = (int)t[D3DTSS_COLORARG2], aa1 = (int)t[D3DTSS_ALPHAARG1], aa2 = (int)t[D3DTSS_ALPHAARG2];
    if (cop == D3DTOP_DISABLE) { k->cop = k->aop = D3DTOP_DISABLE; return; }
#define IS_TEX(a) (((a) & D3DTA_SELECTMASK) == D3DTA_TEXTURE)
    if (!has_tex) {
        if ((IS_TEX(ca1) && cop != D3DTOP_SELECTARG2) || (IS_TEX(ca2) && cop != D3DTOP_SELECTARG1)) cop = D3DTOP_SELECTARG1, ca1 = D3DTA_CURRENT;
        if ((IS_TEX(aa1) && aop != D3DTOP_SELECTARG2) || (IS_TEX(aa2) && aop != D3DTOP_SELECTARG1)) aop = D3DTOP_SELECTARG1, aa1 = D3DTA_CURRENT;
    }
    int uses = 0;
    if (cop == D3DTOP_SELECTARG1) ca2 = D3DTA_CURRENT; else if (cop == D3DTOP_SELECTARG2) ca1 = D3DTA_CURRENT;
    if (aop == D3DTOP_SELECTARG1) aa2 = D3DTA_CURRENT; else if (aop == D3DTOP_SELECTARG2) aa1 = D3DTA_CURRENT;
    if (aop == D3DTOP_DISABLE) aa1 = aa2 = D3DTA_CURRENT;
    uses = IS_TEX(ca1) || IS_TEX(ca2) || (aop != D3DTOP_DISABLE && (IS_TEX(aa1) || IS_TEX(aa2))) ||
           cop == D3DTOP_BLENDTEXTUREALPHA || aop == D3DTOP_BLENDTEXTUREALPHA;
#undef IS_TEX
    k->cop = (uint8_t)cop, k->ca1 = (uint8_t)ca1, k->ca2 = (uint8_t)ca2, k->aop = (uint8_t)aop, k->aa1 = (uint8_t)aa1, k->aa2 = (uint8_t)aa2;
    k->sample = (uint8_t)(uses && has_tex);
}

/* A stage's constants, with a version that moves only when they change: the
 * backend sends a program what it does not already have. One counter for
 * every block of a stage, so that two blocks never share a version. */
static uint32_t g_cversion[GFX_STAGES];
static void constants(gfx_stage st, const float *v, int n) {
    static float last[GFX_STAGES][VC_LIT][4];
    static int last_n[GFX_STAGES];
    static uint32_t version[GFX_STAGES];
    if (n > VC_LIT) n = VC_LIT;
    if (n != last_n[st] || version[st] != g_cversion[st] || memcmp(last[st], v, (size_t)n * 16)) {
        memcpy(last[st], v, (size_t)n * 16);
        last_n[st] = n, version[st] = ++g_cversion[st];
    }
    g_gfx->set_constants(st, &last[st][0][0], n, version[st]);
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
            if (d3d9.decl->el[i].stream == 0)
                l->el[l->nel++] = (elem){ d3d9.decl->el[i].offset, d3d9.decl->el[i].type, d3d9.decl->el[i].usage, d3d9.decl->el[i].index };
    } else l->nel = elems_from_fvf(d3d9.fvf, l->el);
    l->pos = find_elem(l->el, l->nel, 0, 0), l->post = find_elem(l->el, l->nel, 9, 0);
    l->d0 = find_elem(l->el, l->nel, 10, 0), l->d1 = find_elem(l->el, l->nel, 10, 1);
    l->n = find_elem(l->el, l->nel, 3, 0), l->t0 = find_elem(l->el, l->nel, 5, 0);
    if (vs) {
        for (int i = 0; i < 16; i++)
            l->arr[i] = vs->info.in[i].declared ? find_elem(l->el, l->nel, vs->info.in[i].usage, vs->info.in[i].usage_index) : NULL;
    } else l->arr[0] = l->post ? l->post : l->pos, l->arr[1] = l->n, l->arr[2] = l->d0, l->arr[3] = l->d1, l->arr[4] = l->t0;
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
    d3d9_vshader *vs = d3d9.vs;
    if (vs && !vs->glsl) return;
    const layout *lay = layout_for(vs);
    int stride = d->user_verts ? d->user_stride : (int)d3d9.vb_stride;
    if (!lay->nel || stride <= 0 || (!d->user_verts && !d3d9.vb)) return;

    /* the programs for this draw's state */
    prog_key k;
    memset(&k, 0, sizeof k);
    const elem *e_pos = lay->pos, *e_post = lay->post, *e_d0 = lay->d0, *e_d1 = lay->d1, *e_n = lay->n, *e_t0 = lay->t0;
    d3d9_texture *tex = d3d9.tex[0];
    settle_stage(&k, tex != NULL);
    int perspective = d3d9.proj[3] != 0.0f || d3d9.proj[7] != 0.0f || d3d9.proj[11] != 0.0f || d3d9.proj[15] != 1.0f;
    if (rs[D3DRS_FOGENABLE]) {
        uint32_t table = rs[D3DRS_FOGTABLEMODE], vertex = rs[D3DRS_FOGVERTEXMODE];
        uint32_t m = table ? table : vertex;
        k.fog = (uint8_t)(m == D3DFOG_LINEAR ? FOG_LINEAR : m == D3DFOG_EXP ? FOG_EXP : m == D3DFOG_EXP2 ? FOG_EXP2 : FOG_OWN);
        k.fog_by = (uint8_t)(table ? (perspective ? FOG_BY_W : FOG_BY_Z) : FOG_BY_EYE);
        if (vs && !table) k.fog = FOG_OWN;     /* a vertex shader's fog is the number it writes */
    }
    k.atest = (uint8_t)(rs[D3DRS_ALPHATESTENABLE] ? (rs[D3DRS_ALPHAFUNC] >= 1 && rs[D3DRS_ALPHAFUNC] <= 7 ? rs[D3DRS_ALPHAFUNC] : 0) : 0);
    k.spec_add = (uint8_t)(rs[D3DRS_SPECULARENABLE] != 0);
    if (vs) {
        k.mode = MODE_SHADER, k.vs = vs->id, k.decl = lay->decl;
        k.colors = lay->colors;
    } else {
        if (!e_pos && !e_post) return;
        k.mode = (uint8_t)(e_post ? MODE_RHW : MODE_FIXED);
        k.diffuse = e_d0 != NULL, k.specular = e_d1 != NULL, k.tex = e_t0 != NULL, k.normal = e_n != NULL;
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
    prog *p = program_for(&k, vs);
    if (!p || !p->vs || !p->fs) return;

    DOING("filling a texture");
    gfx_texture hwtex = k.sample ? sampled_texture(tex) : 0;
    PHASE(0);

    /* the pipeline: programs, the vertex layout, the fixed state */
    DOING("setting the state");
    gfx_pipeline_desc pd;
    memset(&pd, 0, sizeof pd);
    pd.vs = p->vs, pd.fs = p->fs;
    pd.stride = (uint16_t)stride;
    for (unsigned i = 0; i < 16; i++) {
        const elem *e = lay->arr[i];
        if (!e || e->type > D3DDECLTYPE_USHORT4N) continue;
        pd.attrib[pd.nattribs].location = (uint8_t)i;
        pd.attrib[pd.nattribs].format = vertex_format_of(e->type);
        pd.attrib[pd.nattribs].offset = (uint16_t)e->offset;
        pd.nattribs++;
    }
    pd.topology = d->prim == D3DPT_POINTLIST ? GFX_TOPO_POINTS : d->prim <= D3DPT_LINESTRIP ? GFX_TOPO_LINES : GFX_TOPO_TRIANGLES;
    pd.cull = rs[D3DRS_CULLMODE] == D3DCULL_CW ? GFX_CULL_CW : rs[D3DRS_CULLMODE] == D3DCULL_CCW ? GFX_CULL_CCW : GFX_CULL_NONE;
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
    uint32_t cw = rs[D3DRS_COLORWRITEENABLE];
    pd.write_mask = (uint8_t)((cw & 7) | ((cw & 8) && d3d9_fmt_alpha(d3d9.rt->fmt) ? 8 : 0));
    pd.color_fmt = GFX_FMT_RGBA8;
    pd.depth_fmt = (uint8_t)(!d3d9.ds ? GFX_FMT_NONE : d3d9.ds->fmt == D3DFMT_D16 || d3d9.ds->fmt == D3DFMT_D16_LOCKABLE ? GFX_FMT_D16 : GFX_FMT_D24S8);
    gfx_pipeline pl = pipeline_for(&pd);
    if (!pl) return;
    dynamic_state();
    g_gfx->set_pipeline(pl);
    if (k.sample) {
        gfx_sampler s = sampler_now();
        g_gfx->set_texture(0, hwtex, &s);
    } else g_gfx->set_texture(0, 0, NULL);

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
        static float c[258][4];
        static int32_t made_vs = -1;
        static unsigned made_serial;
        static float made_view[4], made_fog[4];
        static uint32_t made_version;
        int n = p->nconst;
        if (made_vs != vs->id || made_serial != d3d9.vsc_serial || memcmp(made_view, view, 16) || memcmp(made_fog, fog, 16)) {
            memcpy(c, d3d9.vsc, (size_t)n * 16);
            for (int i = 0; i < vs->info.ndefs; i++)
                if (vs->info.def[i].reg >= 0 && vs->info.def[i].reg < n) memcpy(c[vs->info.def[i].reg], vs->info.def[i].v, 16);
            memcpy(c[n], view, 16), memcpy(c[n + 1], fog, 16);
            made_vs = vs->id, made_serial = d3d9.vsc_serial;
            memcpy(made_view, view, 16), memcpy(made_fog, fog, 16);
            made_version = ++g_cversion[GFX_STAGE_VERTEX];
            if (g_census_frame && (d3d9.frame + 1) % g_census_frame == 0) g_census.sends++, g_census.sent += (unsigned)n;
        }
        g_gfx->set_constants(GFX_STAGE_VERTEX, &c[0][0], n + 2, made_version);
    } else {
        float b[VC_LIT][4];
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
        constants(GFX_STAGE_VERTEX, &b[0][0], n);
    }
    {
        float pc[PC_COUNT][4] = { { 0 } };
        color_of(rs[D3DRS_TEXTUREFACTOR], pc[PC_TFACTOR]);
        color_of(rs[D3DRS_FOGCOLOR], pc[PC_FOGCOLOR]);
        pc[PC_AREF][0] = (float)(rs[D3DRS_ALPHAREF] & 255);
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
    d3d9_buffer *vb = d3d9.vb, *ib = d3d9.ib;
    int streamed = d->user_verts != NULL || (vb->usage & D3DUSAGE_DYNAMIC) || vb->pool == D3DPOOL_SYSTEMMEM;
    int first_vertex = d->indexed ? d->base + d->min_vertex : d->first;
    if (d->indexed && !d->user_index && !ib) return;
    if (g_census_frame && (d3d9.frame + 1) % g_census_frame == 0) census_draw(d, pl, k.mode, hwtex, streamed);
    gfx_draw_desc dd;
    memset(&dd, 0, sizeof dd);
    dd.prim = (uint8_t)(d->prim - 1);
    int first;                                 /* the first vertex of this draw, or what an index of 0 means */
    if (streamed) {
        const uint8_t *src = d->user_verts ? d->user_verts + (size_t)(d->indexed ? d->min_vertex : 0) * (size_t)stride
                                           : (const uint8_t *)hle_ptr(vb->data) + d3d9.vb_offset + (size_t)first_vertex * (size_t)stride;
        size_t bytes = (size_t)d->num_vertices * (size_t)stride, at;
        if (!d->user_verts && d3d9.vb_offset + (size_t)(first_vertex + d->num_vertices) * (size_t)stride > (size_t)vb->size) return;
        g_gfx->stream(GFX_BUF_VERTEX, src, bytes, (size_t)stride, &dd.vb, &at);
        dd.vb_offset = 0;
        first = (int)(at / (size_t)stride);
    } else {
        if (!vb->hw) vb->hw = g_gfx->buffer_create(GFX_BUF_VERTEX, (size_t)vb->size, hle_ptr(vb->data)), vb->dirty = 0;
        else if (vb->dirty) g_gfx->buffer_update(vb->hw, 0, (size_t)vb->size, hle_ptr(vb->data)), vb->dirty = 0;
        dd.vb = vb->hw;
        if (d->indexed) dd.vb_offset = d3d9.vb_offset + (size_t)d->base * (size_t)stride, first = 0;     /* its indices count from there */
        else dd.vb_offset = d3d9.vb_offset, first = d->first;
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
        if (!ib->hw) ib->hw = g_gfx->buffer_create(GFX_BUF_INDEX, (size_t)ib->size, hle_ptr(ib->data)), ib->dirty = 0;
        else if (ib->dirty) g_gfx->buffer_update(ib->hw, 0, (size_t)ib->size, hle_ptr(ib->data)), ib->dirty = 0;
        dd.ib = ib->hw, dd.ib_offset = (size_t)d->first * (size_t)bytes, dd.index_size = (uint8_t)bytes, dd.count = nidx;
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
    g_gfx->texture_upload(pic, 0, 0, 0, w, h, rgba, w * 4);
    int dw = d3d9.w, dh = d3d9.w * h / w;                     /* as large as fits the back buffer */
    if (dh > d3d9.h) dh = d3d9.h, dw = d3d9.h * w / h;
    gfx_texture back = target_of(d3d9.back);
    static const float black[4] = { 0, 0, 0, 1 };
    g_gfx->set_targets(back, 0);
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
