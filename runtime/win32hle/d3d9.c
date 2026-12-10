/*
 * d3d9.c — Direct3D 9 as the guest sees it.
 *
 * The COM objects a Direct3D 9 game holds (IDirect3D9, the device, textures,
 * surfaces, vertex and index buffers, vertex shaders and declarations) and
 * the device's state. Pixels and vertices live in guest memory, where the
 * game locks and writes them; nothing here calls the graphics library.
 * d3d9_draw.c draws from this state, through a gfx backend (runtime/gfx).
 *
 * What is here: the fixed-function pipeline with its eight texture stages,
 * vertex shaders of models 1.1 to 3.0 and pixel shaders of models 2.0 to
 * 3.0 (d3d9_sm.c) with their float, integer and bool constants, sixteen
 * pixel samplers and the four vertex samplers of model 3 (vertex texture
 * fetch), 2D, cube and volume textures, up to four render targets, the stencil buffer, state
 * blocks, queries (events, timestamps, occlusion), one swap chain; a
 * render-target texture's levels and a cube's faces are drawn into in
 * place. A method that is not here stops the run with its name
 * the first time it is called.
 *
 * Built only with HLE_WITH_D3D9 (it needs d3d9_draw.c and a gfx backend).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"

#ifndef HLE_WITH_D3D9
const win32hle_shim win32hle_d3d9[] = { { NULL, NULL } };
#else
#include "d3d9_priv.h"

d3d9_state d3d9;
int hle_d3d9_headless;
int hle_d3d9_log;                              /* say what is drawn into, through which viewport, and what is read back */
void (*hle_d3d9_frame_hook)(unsigned frame);
/* A host's look at the game's frames and its device, where it wraps them on
 * Windows' own Direct3D 9: the presentation parameters of CreateDevice and
 * Reset before they are taken (pp: their guest address, which the hook may
 * change; reset: 0 for CreateDevice), and each Present before the frame is
 * shown (the hook may show frames of its own meanwhile, with
 * hle_d3d9_present_now). */
void (*hle_d3d9_swap_hook)(uint32_t pp, int reset);
void (*hle_d3d9_present_hook)(void);
static int g_desk_w = 1280, g_desk_h = 720;
void hle_d3d9_desktop(int w, int h) { g_desk_w = w, g_desk_h = h; }
/* The display modes IDirect3D9 lists (a host's: the monitor's own), else a
 * few of the usual sizes and the desktop's. */
#define MAX_MODES 64
static struct { int w, h; } g_mode[MAX_MODES];
static int g_nmode;
void hle_d3d9_modes(const int *wh, int n) {
    g_nmode = 0;
    for (int i = 0; i < n && g_nmode < MAX_MODES; i++) g_mode[g_nmode].w = wh[2 * i], g_mode[g_nmode++].h = wh[2 * i + 1];
}

static uint32_t g_d3d, g_dev;
static uint32_t g_vt_d3d, g_vt_dev, g_vt_tex, g_vt_surf, g_vt_vb, g_vt_ib, g_vt_vs, g_vt_ps, g_vt_decl;
static uint32_t g_vt_cube, g_vt_voltex, g_vt_vol;      /* cube and volume textures, and a volume texture's levels */
static void sb_forget(const void *obj);                 /* an object that goes, out of every state block */
static int g_next_id = 1;

/* An object is its vtable, its count, then the host's record of it. */
#define HOSTP(obj)   (*(void **)hle_ptr((obj) + 8))
#define COUNT(obj)   MEM32((obj) + 4)
static uint32_t object_new(uint32_t vt, void *host) {
    uint32_t o = hle_com_new(vt, 16);
    if (o) HOSTP(o) = host;
    return o;
}
static float AF(int i) { uint32_t u = A32(i); float f; memcpy(&f, &u, 4); return f; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static void once(const char *what) {
    static const char *said[64];
    static int n;
    for (int i = 0; i < n; i++) if (said[i] == what) return;
    if (n < 64) said[n++] = what;
    fprintf(stderr, "[d3d9] not done: %s\n", what);
}

static int is_depth(int fmt) {
    return fmt == D3DFMT_D16 || fmt == D3DFMT_D16_LOCKABLE || fmt == D3DFMT_D24S8 || fmt == D3DFMT_D24X8 ||
           fmt == D3DFMT_D32 || fmt == D3DFMT_D32F_LOCKABLE || fmt == D3DFMT_INTZ || fmt == D3DFMT_DF24 || fmt == D3DFMT_DF16;
}

/* ---- surfaces and textures ------------------------------------------------------ */
static int on_gl(const d3d9_surface *s) {      /* its pixels are the backend's, not the guest's */
    return s->kind == D3D9_SURF_BACK || s->kind == D3D9_SURF_TARGET ||
           (s->kind == D3D9_SURF_LEVEL && (s->usage & D3DUSAGE_RENDERTARGET));
}
static d3d9_surface *surface_new(int kind, int w, int h, int fmt, int usage, int pool) {
    d3d9_surface *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->kind = kind, s->w = w, s->h = h, s->depth = 1, s->fmt = fmt, s->usage = usage, s->pool = pool;
    int block = d3d9_fmt_block(fmt);
    if (block) s->pitch = (w + 3) / 4 * block, s->rows = (h + 3) / 4;        /* a row of 4x4 blocks */
    else s->pitch = (w * d3d9_fmt_bytes(fmt) + 3) & ~3, s->rows = h;     /* rows start on a 4-byte boundary, as Direct3D's do */
    s->self = object_new(kind == D3D9_SURF_VOLUME ? g_vt_vol : g_vt_surf, s);
    if (!s->self) { free(s); return NULL; }
    return s;
}
uint32_t d3d9_surface_bits(d3d9_surface *s) {
    if (!s->bits && s->pitch) s->bits = hle_va(hle_heap_alloc((uint32_t)s->pitch * (uint32_t)s->rows * (uint32_t)(s->depth > 0 ? s->depth : 1), 1));
    return s->bits;
}
static void surface_free(d3d9_surface *s) {
    if (d3d9.rt == s) d3d9.rt = d3d9.back;
    for (int i = 0; i < 3; i++) if (d3d9.rt_more[i] == s) d3d9.rt_more[i] = NULL;
    if (d3d9.ds == s) d3d9.ds = NULL;
    d3d9_draw_forget_surface(s);
    if (s->bits) hle_heap_free(hle_ptr(s->bits));
    hle_heap_free(hle_ptr(s->self));
    free(s);
}
d3d9_surface *d3d9_surface_of(uint32_t obj) { return obj && MEM32(obj) == g_vt_surf ? HOSTP(obj) : NULL; }
d3d9_texture *d3d9_texture_of(uint32_t obj) {
    if (!obj) return NULL;
    uint32_t vt = MEM32(obj);
    return vt == g_vt_tex || vt == g_vt_cube || vt == g_vt_voltex ? HOSTP(obj) : NULL;
}

/* A texture of any kind: its levels (of each face, for a cube) made now,
 * their pixels when someone first wants them. */
uint32_t d3d9_texture_new_kind(int type, int w, int h, int depth, int levels, int usage, int fmt, int pool) {
    if (type == D3D9_TEX_CUBE) h = w;
    if (type != D3D9_TEX_VOLUME) depth = 1;
    int dtex = (usage & D3DUSAGE_DEPTHSTENCIL) && d3d9_depth_texture_fmt(fmt);       /* a depth texture: drawn into as depth, read */
    if (w <= 0 || h <= 0 || depth <= 0 || (!d3d9_fmt_known(fmt) && !dtex)) return 0;
    if (dtex && type != D3D9_TEX_2D) return 0;
    if (dtex) levels = 1;
    if (type == D3D9_TEX_VOLUME && (usage & D3DUSAGE_RENDERTARGET)) return 0;
    int full = 1, big = w > h ? w : h;
    if (depth > big) big = depth;
    for (int m = big; m > 1; m >>= 1) full++;
    int asked = levels;
    if (levels <= 0 || levels > full) levels = full;
    if (levels > D3D9_MAX_LEVELS) levels = D3D9_MAX_LEVELS;
    int hw_levels = levels;
    /* AUTOGENMIPMAP: the game sees one level, the backend has them all, made from it; a target
     * asked for every level (0) keeps one (a chain no draw fills), asked for more it has them */
    if (usage & D3DUSAGE_AUTOGENMIPMAP) levels = 1;
    else if ((usage & D3DUSAGE_RENDERTARGET) && asked <= 0) levels = hw_levels = 1;
    if ((usage & D3DUSAGE_RENDERTARGET) && !d3d9_draw_format_ok(fmt, 1)) return 0;     /* a target the backend cannot draw into */
    d3d9_texture *t = calloc(1, sizeof *t);
    if (!t) return 0;
    t->type = type, t->w = w, t->h = h, t->depth = depth, t->levels = levels, t->fmt = fmt, t->usage = usage, t->pool = pool;
    t->hw_levels = hw_levels, t->mips_stale = 1;
    t->faces = type == D3D9_TEX_CUBE ? 6 : 1;
    t->self = object_new(type == D3D9_TEX_CUBE ? g_vt_cube : type == D3D9_TEX_VOLUME ? g_vt_voltex : g_vt_tex, t);
    int ok = t->self != 0;
    for (int f = 0; ok && f < t->faces; f++)
        for (int i = 0; ok && i < levels; i++) {
            int lw = w >> i ? w >> i : 1, lh = h >> i ? h >> i : 1, ld = depth >> i ? depth >> i : 1;
            d3d9_surface *s = surface_new(type == D3D9_TEX_VOLUME ? D3D9_SURF_VOLUME : D3D9_SURF_LEVEL, lw, lh, fmt, usage, pool);
            if (!s) { ok = 0; break; }
            s->tex = t, s->level = i, s->face = f, s->depth = ld;
            D3D9_LEVEL(t, f, i) = s;
        }
    if (!ok) {
        for (int i = 0; i < 6 * D3D9_MAX_LEVELS; i++) if (t->level[i]) surface_free(t->level[i]);
        if (t->self) hle_heap_free(hle_ptr(t->self));
        free(t);
        return 0;
    }
    return t->self;
}
uint32_t d3d9_texture_new(int w, int h, int levels, int usage, int fmt, int pool) {
    return d3d9_texture_new_kind(D3D9_TEX_2D, w, h, 1, levels, usage, fmt, pool);
}
static void texture_free(d3d9_texture *t) {
    for (int i = 0; i < D3D9_SAMPLERS; i++) if (d3d9.tex[i] == t) d3d9.tex[i] = NULL;
    sb_forget(t);
    d3d9_draw_forget_texture(t);
    for (int i = 0; i < 6 * D3D9_MAX_LEVELS; i++) if (t->level[i]) surface_free(t->level[i]);
    hle_heap_free(hle_ptr(t->self));
    free(t);
}

/* Where a picture read back is not black, and what its first pixel is. */
static void log_read(const d3d9_surface *s, int x, int y, int w, int h, const uint8_t *px) {
    int x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int r = 0; r < h; r++)
        for (int c = 0; c < w; c++) {
            const uint8_t *p = px + ((size_t)r * (size_t)w + (size_t)c) * 4;
            if (p[0] | p[1] | p[2]) { if (c < x0) x0 = c; if (c > x1) x1 = c; if (r < y0) y0 = r; if (r > y1) y1 = r; }
        }
    fprintf(stderr, "[d3d9] read back %dx%d at %d,%d of a %dx%d target: ", w, h, x, y, s->w, s->h);
    if (x1 < 0) fprintf(stderr, "all black\n");
    else fprintf(stderr, "not black from %d,%d to %d,%d; the first pixel is %02X%02X%02X%02X\n", x0, y0, x1, y1, px[3], px[2], px[1], px[0]);
}
uint8_t *d3d9_surface_read(d3d9_surface *s, int x, int y, int w, int h) {
    uint8_t *px = calloc((size_t)w * (size_t)h, 4);
    if (!px) return NULL;
    if (on_gl(s)) {
        d3d9_draw_read(s, x, y, w, h, px);
        if (hle_d3d9_log) log_read(s, x, y, w, h, px);
        return px;
    }
    if (!s->bits) return px;
    d3d9_surface_decode(s, s->bits, x, y, w, h, px);
    return px;
}
void d3d9_surface_write(d3d9_surface *s, int x, int y, int w, int h, const uint8_t *bgra) {
    if (on_gl(s)) { d3d9_draw_upload(s, x, y, w, h, bgra); return; }
    if (d3d9_fmt_block(s->fmt)) { once("pixels written into a compressed surface (they are not compressed here)"); return; }
    if (!d3d9_surface_bits(s)) return;
    int bpp = d3d9_fmt_bytes(s->fmt);
    for (int r = 0; r < h; r++)
        d3d9_from_bgra(s->fmt, bgra + (size_t)r * (size_t)w * 4,
                       (uint8_t *)hle_ptr(s->bits) + (size_t)(y + r) * (size_t)s->pitch + (size_t)x * (size_t)bpp, w);
    d3d9_surface_touched(s, x, y, w, h);
}
/* The guest's pixels have changed in this rectangle: GL's copy is behind
 * there, and only there (a sprite page refilled where one picture lies is
 * sent up as that picture). */
void d3d9_surface_touched(d3d9_surface *s, int x, int y, int w, int h) {
    int x1 = x + w, y1 = y + h;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x1 > s->w) x1 = s->w;
    if (y1 > s->h) y1 = s->h;
    if (x1 <= x || y1 <= y) return;
    int *r = s->dirty_rect;
    if (!s->dirty) r[0] = x, r[1] = y, r[2] = x1, r[3] = y1;
    else {
        if (x < r[0]) r[0] = x;
        if (y < r[1]) r[1] = y;
        if (x1 > r[2]) r[2] = x1;
        if (y1 > r[3]) r[3] = y1;
    }
    s->dirty = 1;
    if (s->tex) s->tex->dirty = 1;
}
/* Pixels from one surface of the guest's into another of the same format, the
 * rows as they are: what reading them out as four bytes a pixel and writing
 * them back would give, since that way round gives every pixel back unchanged
 * in these formats (in the X ones the unused bits would be set, so they go
 * the long way). 0 if it cannot be done like this. A game that builds its
 * sprites out of sheets asks for this hundreds of times a second. */
int d3d9_surface_copy(d3d9_surface *to, int tx, int ty, d3d9_surface *from, int fx, int fy, int w, int h) {
    int f = from->fmt, bpp = d3d9_fmt_bytes(f), block = d3d9_fmt_block(f);
    if (block) {                                    /* a compressed format: whole blocks, as they are */
        if (f != to->fmt || on_gl(from) || on_gl(to) || !from->bits || ((tx | ty | fx | fy) & 3) ||
            ((w & 3) && fx + w != from->w) || ((h & 3) && fy + h != from->h) || !d3d9_surface_bits(to))
            return 0;
        int bw = (w + 3) / 4, bh = (h + 3) / 4;
        for (int r = 0; r < bh; r++)
            memmove((uint8_t *)hle_ptr(to->bits) + (size_t)(ty / 4 + r) * (size_t)to->pitch + (size_t)(tx / 4) * (size_t)block,
                    (const uint8_t *)hle_ptr(from->bits) + (size_t)(fy / 4 + r) * (size_t)from->pitch + (size_t)(fx / 4) * (size_t)block,
                    (size_t)bw * (size_t)block);
        d3d9_surface_touched(to, tx, ty, w, h);
        return 1;
    }
    if (f != to->fmt || !bpp || on_gl(from) || on_gl(to) || !from->bits || f == D3DFMT_X8R8G8B8 || f == D3DFMT_X8B8G8R8 ||
        f == D3DFMT_X1R5G5B5 || f == D3DFMT_X4R4G4B4 || !d3d9_surface_bits(to))
        return 0;
    int up = to == from && ty > fy;                 /* within one surface, downwards: the last row first */
    for (int i = 0; i < h; i++) {
        int r = up ? h - 1 - i : i;
        memmove((uint8_t *)hle_ptr(to->bits) + (size_t)(ty + r) * (size_t)to->pitch + (size_t)tx * (size_t)bpp,
                (const uint8_t *)hle_ptr(from->bits) + (size_t)(fy + r) * (size_t)from->pitch + (size_t)fx * (size_t)bpp, (size_t)w * (size_t)bpp);
    }
    d3d9_surface_touched(to, tx, ty, w, h);
    return 1;
}

/* A level of a texture is counted with its texture; a surface of its own has
 * its own count, and the device's two are never given up. */
static uint32_t surface_addref(d3d9_surface *s) { return ++COUNT(s->tex ? s->tex->self : s->self); }
static uint32_t surface_release(d3d9_surface *s) {
    if (s->tex) {
        uint32_t n = COUNT(s->tex->self) ? --COUNT(s->tex->self) : 0;
        if (!n) texture_free(s->tex);
        return n;
    }
    uint32_t n = COUNT(s->self) ? --COUNT(s->self) : 0;
    if (!n) {
        if (s == d3d9.back || s == d3d9.back_ds) { COUNT(s->self) = 1; return 0; }
        surface_free(s);
    }
    return n;
}

static void s_QueryInterface(void) { d3d9_surface *s = HOSTP(A32(0)); if (A32(2)) MEM32(A32(2)) = A32(0); surface_addref(s); RET(D3D_OK, 3); }
static void s_AddRef(void)  { RET(surface_addref(HOSTP(A32(0))), 1); }
static void s_Release(void) { RET(surface_release(HOSTP(A32(0))), 1); }
static void any_GetDevice(void) { if (A32(1)) MEM32(A32(1)) = g_dev; COUNT(g_dev)++; RET(D3D_OK, 2); }
static void any_SetPriority(void) { RET(0, 2); }
static void any_GetPriority(void) { RET(0, 1); }
static void any_PreLoad(void) { RETV(1); }
static void s_GetType(void) { RET(D3DRTYPE_SURFACE, 1); }
/* What a surface is part of: its texture for a level, the device for a
 * surface of its own. Asked for as an interface, and refused if the container
 * is not one of those: a game asks a surface for "its texture" to find out
 * whether it has one. */
static void s_GetContainer(void) {             /* (this, iid, &out) */
    static const uint8_t unknown[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
    static const uint8_t device[16] = { 0x96, 0x3B, 0x22, 0xD0, 0x7A, 0xBF, 0xFD, 0x43, 0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB };
    static const uint8_t texture[3][16] = {
        { 0x27, 0x12, 0xC3, 0x85, 0xE5, 0x3D, 0x00, 0x4F, 0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5 },   /* IDirect3DTexture9 */
        { 0x7E, 0xA8, 0x0C, 0x58, 0x3C, 0x1D, 0x54, 0x4D, 0x99, 0x1D, 0xB7, 0xD3, 0xE3, 0xC2, 0x98, 0xCE },   /* IDirect3DBaseTexture9 */
        { 0x5D, 0xC0, 0xEE, 0x05, 0x7D, 0x8F, 0x62, 0x43, 0xB9, 0x99, 0xD1, 0xBA, 0xF3, 0x57, 0xC7, 0x04 },   /* IDirect3DResource9 */
    };
    static const uint8_t own[3][16] = {                /* the container's own interface, by its kind */
        { 0x27, 0x12, 0xC3, 0x85, 0xE5, 0x3D, 0x00, 0x4F, 0x9B, 0x3A, 0xF1, 0x1A, 0xC3, 0x8C, 0x18, 0xB5 },   /* IDirect3DTexture9 */
        { 0x81, 0x2F, 0xF3, 0xFF, 0x53, 0xD9, 0x3A, 0x47, 0x92, 0x23, 0x93, 0xD6, 0x52, 0xAB, 0xA9, 0x3F },   /* IDirect3DCubeTexture9 */
        { 0x6C, 0x52, 0x18, 0x25, 0x89, 0xE7, 0x11, 0x41, 0xA7, 0xB9, 0x47, 0xEF, 0x32, 0x8D, 0x13, 0xE6 },   /* IDirect3DVolumeTexture9 */
    };
    d3d9_surface *s = HOSTP(A32(0));
    if (!A32(1) || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    const uint8_t *iid = hle_ptr(A32(1));
    int any = !memcmp(iid, unknown, 16);
    MEM32(A32(2)) = 0;
    if (s->tex) {
        if (!any && memcmp(iid, own[s->tex->type], 16) && memcmp(iid, texture[1], 16) && memcmp(iid, texture[2], 16)) RET(E_NOINTERFACE_, 3);
        MEM32(A32(2)) = s->tex->self, COUNT(s->tex->self)++;
    } else {
        if (!any && memcmp(iid, device, 16)) RET(E_NOINTERFACE_, 3);
        MEM32(A32(2)) = g_dev, COUNT(g_dev)++;
    }
    RET(D3D_OK, 3);
}
static void desc_write(uint32_t p, int fmt, int type, int usage, int pool, int w, int h) {
    MEM32(p) = (uint32_t)fmt, MEM32(p + 4) = (uint32_t)type, MEM32(p + 8) = (uint32_t)usage, MEM32(p + 12) = (uint32_t)pool;
    MEM32(p + 16) = 0, MEM32(p + 20) = 0, MEM32(p + 24) = (uint32_t)w, MEM32(p + 28) = (uint32_t)h;
}
static void s_GetDesc(void) {
    d3d9_surface *s = HOSTP(A32(0));
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    desc_write(A32(1), s->fmt, D3DRTYPE_SURFACE, s->usage, s->pool, s->w, s->h);
    RET(D3D_OK, 2);
}
static uint32_t surface_lock(d3d9_surface *s, uint32_t out, uint32_t rect, uint32_t flags) {
    if (!out || s->kind == D3D9_SURF_BACK || s->kind == D3D9_SURF_DEPTH ||
        (s->kind == D3D9_SURF_LEVEL && (s->usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))))
        return D3DERR_INVALIDCALL;                  /* only a target made lockable can be locked */
    if (!d3d9_surface_bits(s)) return D3DERR_OUTOFVIDEOMEMORY;
    if (s->kind == D3D9_SURF_TARGET) {              /* what has been drawn into it comes back first */
        uint8_t *px = malloc((size_t)s->w * (size_t)s->h * 4);
        if (px && d3d9_draw_read(s, 0, 0, s->w, s->h, px) == 0)
            for (int r = 0; r < s->h; r++)
                d3d9_from_bgra(s->fmt, px + (size_t)r * (size_t)s->w * 4, (uint8_t *)hle_ptr(s->bits) + (size_t)r * (size_t)s->pitch, s->w);
        free(px);
    }
    uint32_t at = s->bits, block = (uint32_t)d3d9_fmt_block(s->fmt);
    if (rect && block) at += MEM32(rect + 4) / 4 * (uint32_t)s->pitch + MEM32(rect) / 4 * block;
    else if (rect) at += MEM32(rect + 4) * (uint32_t)s->pitch + MEM32(rect) * (uint32_t)d3d9_fmt_bytes(s->fmt);
    MEM32(out) = (uint32_t)s->pitch, MEM32(out + 4) = at;
    s->locked = 1, s->lock_write = !(flags & D3DLOCK_READONLY);
    if (rect) for (int i = 0; i < 4; i++) s->lock_rect[i] = (int)MEM32(rect + 4u * (uint32_t)i);
    else s->lock_rect[0] = s->lock_rect[1] = 0, s->lock_rect[2] = s->w, s->lock_rect[3] = s->h;
    return D3D_OK;
}
static uint32_t surface_unlock(d3d9_surface *s) {
    if (!s->locked) return D3DERR_INVALIDCALL;
    s->locked = 0;
    if (!s->lock_write) return D3D_OK;
    if (s->kind == D3D9_SURF_TARGET) {
        uint8_t *px = d3d9_surface_read(&(d3d9_surface){ .kind = D3D9_SURF_PLAIN, .w = s->w, .h = s->h, .fmt = s->fmt,
                                                         .bits = s->bits, .pitch = s->pitch }, 0, 0, s->w, s->h);
        if (px) d3d9_draw_upload(s, 0, 0, s->w, s->h, px);
        free(px);
        return D3D_OK;
    }
    const int *r = s->lock_rect;
    d3d9_surface_touched(s, r[0], r[1], r[2] - r[0], r[3] - r[1]);
    return D3D_OK;
}
static void s_LockRect(void)   { RET(surface_lock(HOSTP(A32(0)), A32(1), A32(2), A32(3)), 4); }   /* (this, &locked, rect, flags) */
static void s_UnlockRect(void) { RET(surface_unlock(HOSTP(A32(0))), 1); }

static void t_QueryInterface(void) { if (A32(2)) MEM32(A32(2)) = A32(0); COUNT(A32(0))++; RET(D3D_OK, 3); }
static void t_AddRef(void)  { RET(++COUNT(A32(0)), 1); }
static void t_Release(void) {
    uint32_t n = COUNT(A32(0)) ? --COUNT(A32(0)) : 0;
    if (!n) texture_free(HOSTP(A32(0)));
    RET(n, 1);
}
static void t_GetType(void) {
    static const uint32_t type[3] = { D3DRTYPE_TEXTURE, D3DRTYPE_CUBETEXTURE, D3DRTYPE_VOLUMETEXTURE };
    RET(type[((d3d9_texture *)HOSTP(A32(0)))->type], 1);
}
static void t_SetLOD(void) { RET(0, 2); }
static void t_GetLOD(void) { RET(0, 1); }
static void t_GetLevelCount(void) { RET(((d3d9_texture *)HOSTP(A32(0)))->levels, 1); }
static void t_SetAutoGenFilterType(void) { RET(D3D_OK, 2); }
static void t_GetAutoGenFilterType(void) { RET(D3DTEXF_LINEAR, 1); }
static void t_GenerateMipSubLevels(void) {
    d3d9_texture *t = d3d9_texture_of(A32(0));
    if (t) t->mips_stale = 1;
    RETV(1);
}
static void t_GetLevelDesc(void) {             /* (this, level, &desc) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    d3d9_surface *s = t->level[A32(1)];
    desc_write(A32(2), s->fmt, D3DRTYPE_SURFACE, s->usage, s->pool, s->w, s->h);
    RET(D3D_OK, 3);
}
static void t_GetSurfaceLevel(void) {          /* (this, level, &surface) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    MEM32(A32(2)) = t->level[A32(1)]->self;
    COUNT(t->self)++;
    RET(D3D_OK, 3);
}
static void t_LockRect(void) {                 /* (this, level, &locked, rect, flags) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels) RET(D3DERR_INVALIDCALL, 5);
    RET(surface_lock(t->level[A32(1)], A32(2), A32(3), A32(4)), 5);
}
static void t_UnlockRect(void) {               /* (this, level) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels) RET(D3DERR_INVALIDCALL, 2);
    RET(surface_unlock(t->level[A32(1)]), 2);
}
static void rect_of(uint32_t p, const d3d9_surface *s, int *r);
static void t_AddDirtyRect(void) {             /* (this, rect) */
    d3d9_texture *t = HOSTP(A32(0));
    d3d9_surface *s = t->level[0];
    int r[4];
    rect_of(A32(1), s, r);
    d3d9_surface_touched(s, r[0], r[1], r[2] - r[0], r[3] - r[1]);
    RET(D3D_OK, 2);
}

/* A cube texture: as a texture, with the face (D3DCUBEMAP_FACES: +x, -x,
 * +y, -y, +z, -z) before the level. */
static d3d9_surface *face_level(uint32_t face, uint32_t level) {
    d3d9_texture *t = HOSTP(A32(0));
    return face < 6 && level < (uint32_t)t->levels ? D3D9_LEVEL(t, face, level) : NULL;
}
static void c_GetCubeMapSurface(void) {        /* (this, face, level, &surface) */
    d3d9_surface *s = face_level(A32(1), A32(2));
    if (!s || !A32(3)) RET(D3DERR_INVALIDCALL, 4);
    MEM32(A32(3)) = s->self;
    COUNT(s->tex->self)++;
    RET(D3D_OK, 4);
}
static void c_LockRect(void) {                 /* (this, face, level, &locked, rect, flags) */
    d3d9_surface *s = face_level(A32(1), A32(2));
    if (!s) RET(D3DERR_INVALIDCALL, 6);
    RET(surface_lock(s, A32(3), A32(4), A32(5)), 6);
}
static void c_UnlockRect(void) {               /* (this, face, level) */
    d3d9_surface *s = face_level(A32(1), A32(2));
    if (!s) RET(D3DERR_INVALIDCALL, 3);
    RET(surface_unlock(s), 3);
}
static void c_AddDirtyRect(void) {             /* (this, face, rect) */
    d3d9_surface *s = face_level(A32(1), 0);
    if (!s) RET(D3DERR_INVALIDCALL, 3);
    int r[4];
    rect_of(A32(2), s, r);
    d3d9_surface_touched(s, r[0], r[1], r[2] - r[0], r[3] - r[1]);
    RET(D3D_OK, 3);
}

/* A volume texture, and its levels (IDirect3DVolume9): depth slices of rows,
 * locked as a box (D3DBOX: left, top, right, bottom, front, back). A write
 * marks the whole level, which is sent again whole. */
static void volume_desc_write(uint32_t p, const d3d9_surface *s) {             /* D3DVOLUME_DESC */
    MEM32(p) = (uint32_t)s->fmt, MEM32(p + 4) = D3DRTYPE_VOLUME, MEM32(p + 8) = (uint32_t)s->usage, MEM32(p + 12) = (uint32_t)s->pool;
    MEM32(p + 16) = (uint32_t)s->w, MEM32(p + 20) = (uint32_t)s->h, MEM32(p + 24) = (uint32_t)s->depth;
}
static uint32_t volume_lock(d3d9_surface *s, uint32_t out, uint32_t box, uint32_t flags) {      /* D3DLOCKED_BOX: row pitch, slice pitch, bits */
    if (!out) return D3DERR_INVALIDCALL;
    if (!d3d9_surface_bits(s)) return D3DERR_OUTOFVIDEOMEMORY;
    uint32_t slice = (uint32_t)s->pitch * (uint32_t)s->rows, at = s->bits, block = (uint32_t)d3d9_fmt_block(s->fmt);
    if (box && block) at += MEM32(box + 16) * slice + MEM32(box + 4) / 4 * (uint32_t)s->pitch + MEM32(box) / 4 * block;
    else if (box) at += MEM32(box + 16) * slice + MEM32(box + 4) * (uint32_t)s->pitch + MEM32(box) * (uint32_t)d3d9_fmt_bytes(s->fmt);
    MEM32(out) = (uint32_t)s->pitch, MEM32(out + 4) = slice, MEM32(out + 8) = at;
    s->locked = 1, s->lock_write = !(flags & D3DLOCK_READONLY);
    return D3D_OK;
}
static uint32_t volume_unlock(d3d9_surface *s) {
    if (!s->locked) return D3DERR_INVALIDCALL;
    s->locked = 0;
    if (s->lock_write) d3d9_surface_touched(s, 0, 0, s->w, s->h);
    return D3D_OK;
}
static void vt_GetLevelDesc(void) {            /* (this, level, &desc) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    volume_desc_write(A32(2), t->level[A32(1)]);
    RET(D3D_OK, 3);
}
static void vt_GetVolumeLevel(void) {          /* (this, level, &volume) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    MEM32(A32(2)) = t->level[A32(1)]->self;
    COUNT(t->self)++;
    RET(D3D_OK, 3);
}
static void vt_LockBox(void) {                 /* (this, level, &locked, box, flags) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels) RET(D3DERR_INVALIDCALL, 5);
    RET(volume_lock(t->level[A32(1)], A32(2), A32(3), A32(4)), 5);
}
static void vt_UnlockBox(void) {               /* (this, level) */
    d3d9_texture *t = HOSTP(A32(0));
    if (A32(1) >= (uint32_t)t->levels) RET(D3DERR_INVALIDCALL, 2);
    RET(volume_unlock(t->level[A32(1)]), 2);
}
static void vt_AddDirtyBox(void) {             /* (this, box) */
    d3d9_surface *s = ((d3d9_texture *)HOSTP(A32(0)))->level[0];
    d3d9_surface_touched(s, 0, 0, s->w, s->h);
    RET(D3D_OK, 2);
}
static void vo_GetDesc(void) {                 /* (this, &desc) */
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    volume_desc_write(A32(1), HOSTP(A32(0)));
    RET(D3D_OK, 2);
}
static void vo_LockBox(void) { RET(volume_lock(HOSTP(A32(0)), A32(1), A32(2), A32(3)), 4); }   /* (this, &locked, box, flags) */
static void vo_UnlockBox(void) { RET(volume_unlock(HOSTP(A32(0))), 1); }

/* ---- vertex and index buffers ------------------------------------------------------ */
static uint32_t buffer_new(int is_index, int size, int usage, int fmt_or_fvf, int pool) {
    d3d9_buffer *b = calloc(1, sizeof *b);
    if (!b || size <= 0) { free(b); return 0; }
    b->is_index = is_index, b->size = size, b->usage = usage, b->pool = pool;
    if (is_index) b->fmt = fmt_or_fvf; else b->fvf = fmt_or_fvf, b->fmt = D3DFMT_VERTEXDATA;
    b->data = hle_va(hle_heap_alloc((uint32_t)size, 1));
    b->self = b->data ? object_new(is_index ? g_vt_ib : g_vt_vb, b) : 0;
    if (!b->self) { if (b->data) hle_heap_free(hle_ptr(b->data)); free(b); return 0; }
    b->dirty = 1;
    return b->self;
}
static void b_Release(void) {
    uint32_t n = COUNT(A32(0)) ? --COUNT(A32(0)) : 0;
    if (!n) {
        d3d9_buffer *b = HOSTP(A32(0));
        for (int s = 0; s < 16; s++) if (d3d9.stream[s].vb == b) d3d9.stream[s].vb = NULL;
        if (d3d9.ib == b) d3d9.ib = NULL;
        sb_forget(b);
        d3d9_draw_forget_buffer(b);
        hle_heap_free(hle_ptr(b->data));
        hle_heap_free(hle_ptr(b->self));
        free(b);
    }
    RET(n, 1);
}
static void b_GetType(void) { RET(((d3d9_buffer *)HOSTP(A32(0)))->is_index ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER, 1); }
static void b_Lock(void) {                     /* (this, offset, size, &data, flags) */
    d3d9_buffer *b = HOSTP(A32(0));
    if (!A32(3) || A32(1) > (uint32_t)b->size) RET(D3DERR_INVALIDCALL, 5);
    MEM32(A32(3)) = b->data + A32(1);
    if (!(A32(4) & D3DLOCK_READONLY)) b->dirty = 1;     /* written between here and the next draw */
    RET(D3D_OK, 5);
}
static void b_Unlock(void) { RET(D3D_OK, 1); }
static void b_GetDesc(void) {
    d3d9_buffer *b = HOSTP(A32(0));
    uint32_t p = A32(1);
    if (!p) RET(D3DERR_INVALIDCALL, 2);
    MEM32(p) = (uint32_t)b->fmt, MEM32(p + 4) = b->is_index ? D3DRTYPE_INDEXBUFFER : D3DRTYPE_VERTEXBUFFER;
    MEM32(p + 8) = (uint32_t)b->usage, MEM32(p + 12) = (uint32_t)b->pool, MEM32(p + 16) = (uint32_t)b->size;
    if (!b->is_index) MEM32(p + 20) = (uint32_t)b->fvf;
    RET(D3D_OK, 2);
}

/* ---- vertex shaders and declarations ---------------------------------------------- */
static void vs_Release(void) {
    uint32_t n = COUNT(A32(0)) ? --COUNT(A32(0)) : 0;
    if (!n) {
        d3d9_vshader *v = HOSTP(A32(0));
        if (d3d9.vs == v) d3d9.vs = NULL;
        if (d3d9.ps == v) d3d9.ps = NULL;
        sb_forget(v);
        free(v->tokens), free(v->glsl), free(v->globals);
        hle_heap_free(hle_ptr(v->self));
        free(v);
    }
    RET(n, 1);
}
static void vs_GetFunction(void) {             /* (this, data, &size) */
    d3d9_vshader *v = HOSTP(A32(0));
    uint32_t bytes = (uint32_t)(v->ntokens * 4);
    if (A32(1)) { if (A32(2) && MEM32(A32(2)) < bytes) RET(D3DERR_INVALIDCALL, 3); memcpy(hle_ptr(A32(1)), v->tokens, bytes); }
    if (A32(2)) MEM32(A32(2)) = bytes;
    RET(D3D_OK, 3);
}
static void decl_Release(void) {
    uint32_t n = COUNT(A32(0)) ? --COUNT(A32(0)) : 0;
    if (!n) {
        d3d9_vdecl *d = HOSTP(A32(0));
        if (d3d9.decl == d) d3d9.decl = NULL;
        sb_forget(d);
        hle_heap_free(hle_ptr(d->self));
        free(d);
    }
    RET(n, 1);
}
static void decl_GetDeclaration(void) {        /* (this, elements, &count) */
    d3d9_vdecl *d = HOSTP(A32(0));
    if (A32(1)) {
        uint8_t *o = hle_ptr(A32(1));
        memcpy(o, d->el, 8u * (size_t)d->n);
        memcpy(o + 8 * d->n, "\xFF\x00\x00\x00\x11\x00\x00\x00", 8);     /* D3DDECL_END */
    }
    if (A32(2)) MEM32(A32(2)) = (uint32_t)d->n + 1;
    RET(D3D_OK, 3);
}

/* ---- the device's state -------------------------------------------------------------- */
/* ---- state blocks ---------------------------------------------------------------------- */
/* A state block is a copy of the device's state and a mask of which parts of
 * it the block holds. Recorded (BeginStateBlock .. EndStateBlock), it holds
 * what was set in between, and the device is left as it was before, as
 * Direct3D 9 does: the sets go to the device as usual and mark the mask, and
 * at the end the block takes those values and the device gets the old ones
 * back. Made (CreateStateBlock), it holds the parts of the type asked for,
 * as Wine lists them. Like the device, a block does not keep what it names
 * alive: an object that goes is forgotten by every block. */
typedef struct {
    uint32_t rs[D3DRS_COUNT / 32];
    uint64_t tss[8];
    uint32_t ss[D3D9_SAMPLERS];
    uint32_t vsc[256 / 32], psc[224 / 32];
    uint16_t vsci, vscb, psci, pscb;
    uint16_t transforms;                       /* 1 world, 2 view, 4 projection, 8 << i texture matrix i */
    uint32_t tex;                              /* samplers, a bit each */
    uint8_t lights;
    uint16_t misc;                             /* SB_* */
} sb_mask;
enum { SB_VIEWPORT = 1, SB_SCISSOR = 2, SB_MATERIAL = 4, SB_VERTICES = 8 /* FVF and declaration */, SB_VS = 16, SB_PS = 32,
       SB_STREAM = 64, SB_INDICES = 128, SB_CLIP = 256 };
typedef struct d3d9_sblock {
    uint32_t self;
    sb_mask m;
    d3d9_state st;
    struct d3d9_sblock *next;
} d3d9_sblock;
static d3d9_sblock *g_blocks, *g_rec;          /* every block; the one being recorded */
static d3d9_state *g_rec_saved;                /* the device as it was when recording began */
static uint32_t g_vt_sb;
#define BIT(a, i) ((a)[(i) / 32] >> ((i) % 32) & 1)           /* in arrays of uint32_t */
#define SETBIT(a, i) ((a)[(i) / 32] |= 1u << ((i) % 32))
/* while a block is recorded, what a set touched */
#define REC(stmt) do { if (g_rec) { sb_mask *m_ = &g_rec->m; stmt; } } while (0)
static void rec_range(uint32_t *bits, uint32_t first, uint32_t n, uint32_t limit) {
    for (uint32_t i = first; i < first + n && i < limit; i++) SETBIT(bits, i);
}
static void rec_range16(uint16_t *bits, uint32_t first, uint32_t n) {
    for (uint32_t i = first; i < first + n && i < 16; i++) *bits |= (uint16_t)(1u << i);
}

/* The parts of `from` the mask holds, into `to`. */
static void sb_copy(d3d9_state *to, const d3d9_state *from, const sb_mask *m) {
    for (int i = 0; i < D3DRS_COUNT; i++) if (BIT(m->rs, i)) to->rs[i] = from->rs[i];
    for (int s = 0; s < D3D9_SAMPLERS; s++) {
        for (int i = 0; i < D3DSAMP_COUNT; i++) if (m->ss[s] >> i & 1) to->ss[s][i] = from->ss[s][i];
        if (m->tex >> s & 1) to->tex[s] = from->tex[s];
    }
    for (int s = 0; s < 8; s++) {
        for (int i = 0; i < D3DTSS_COUNT; i++) if (m->tss[s] >> i & 1) to->tss[s][i] = from->tss[s][i];
        if (m->lights >> s & 1) to->light[s] = from->light[s];
        if (m->transforms >> (3 + s) & 1) memcpy(to->texm[s], from->texm[s], 64);
    }
    if (m->transforms & 1) memcpy(to->world, from->world, 64);
    if (m->transforms & 2) memcpy(to->view, from->view, 64);
    if (m->transforms & 4) memcpy(to->proj, from->proj, 64);
    if (m->misc & SB_VIEWPORT) to->vp = from->vp;
    if (m->misc & SB_SCISSOR) memcpy(to->scissor, from->scissor, sizeof to->scissor);
    if (m->misc & SB_MATERIAL) memcpy(to->material, from->material, sizeof to->material);
    if (m->misc & SB_VERTICES) to->fvf = from->fvf, to->decl = from->decl;
    if (m->misc & SB_VS) to->vs = from->vs;
    if (m->misc & SB_PS) to->ps = from->ps;
    if (m->misc & SB_STREAM) memcpy(to->stream, from->stream, sizeof to->stream);
    if (m->misc & SB_INDICES) to->ib = from->ib;
    if (m->misc & SB_CLIP) memcpy(to->clip, from->clip, sizeof to->clip);
    int vsc = 0, psc = 0;
    for (int i = 0; i < 256; i++) if (BIT(m->vsc, i)) memcpy(to->vsc[i], from->vsc[i], 16), vsc = 1;
    for (int i = 0; i < 224; i++) if (BIT(m->psc, i)) memcpy(to->psc[i], from->psc[i], 16), psc = 1;
    for (int i = 0; i < 16; i++) {
        if (m->vsci >> i & 1) memcpy(to->vsci[i], from->vsci[i], 16), vsc = 1;
        if (m->vscb >> i & 1) to->vscb[i] = from->vscb[i], vsc = 1;
        if (m->psci >> i & 1) memcpy(to->psci[i], from->psci[i], 16), psc = 1;
        if (m->pscb >> i & 1) to->pscb[i] = from->pscb[i], psc = 1;
    }
    if (vsc) to->vsc_serial++;                 /* the drawing half makes its blocks again */
    if (psc) to->psc_serial++;
}
/* An object that goes, out of every block's state (and the recording's saved one). */
static void sb_forget_in(d3d9_state *s, const void *obj) {
    for (int i = 0; i < 8; i++) if (s->tex[i] == obj) s->tex[i] = NULL;
    for (int i = 0; i < 16; i++) if (s->stream[i].vb == obj) s->stream[i].vb = NULL;
    if (s->ib == obj) s->ib = NULL;
    if (s->vs == obj) s->vs = NULL;
    if (s->ps == obj) s->ps = NULL;
    if (s->decl == obj) s->decl = NULL;
}
static void sb_forget(const void *obj) {
    for (d3d9_sblock *b = g_blocks; b; b = b->next) sb_forget_in(&b->st, obj);
    if (g_rec) sb_forget_in(&g_rec->st, obj);
    if (g_rec_saved) sb_forget_in(g_rec_saved, obj);
}

/* What each type of block holds (D3DSBT_ALL 1, PIXELSTATE 2, VERTEXSTATE 3). */
static void sb_mask_of(sb_mask *m, uint32_t type) {
    static const uint8_t pixel_rs[] = {
        27, 25, 24, 15, 176, 193, 171, 209, 186, 188, 187, 168, 190, 191, 192, 195, 20, 208, 26, 8, 38, 37, 36, 16, 174, 206,
        9, 175, 19, 207, 194, 52, 53, 56, 58, 55, 57, 59, 54, 60, 185, 128, 129, 130, 131, 132, 133, 134, 135, 198, 199, 200,
        201, 202, 203, 204, 205, 7, 23, 14, 189,
    };
    static const uint8_t vertex_rs[] = {
        180, 181, 182, 183, 139, 147, 136, 152, 141, 22, 145, 148, 184, 34, 38, 28, 37, 36, 35, 140, 167, 137, 142, 179, 178,
        161, 162, 173, 143, 163, 158, 159, 160, 157, 154, 166, 155, 156, 172, 48, 9, 29, 146, 170, 151,
    };
    static const uint8_t pixel_tss[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 22, 23, 24, 26, 27, 28, 32 };
    memset(m, 0, sizeof *m);
    if (type == 1) {
        memset(m->rs, 0xFF, sizeof m->rs);
        for (int s = 0; s < 8; s++) m->tss[s] = ~0ull;
        for (int s = 0; s < D3D9_SAMPLERS; s++) m->ss[s] = ~0u;
        memset(m->vsc, 0xFF, sizeof m->vsc), memset(m->psc, 0xFF, sizeof m->psc);
        m->vsci = m->vscb = m->psci = m->pscb = 0xFFFF;
        m->transforms = 0x7FF, m->tex = (1u << D3D9_SAMPLERS) - 1, m->lights = 0xFF, m->misc = 0xFFFF;
        return;
    }
    if (type == 2) {
        for (size_t i = 0; i < sizeof pixel_rs; i++) SETBIT(m->rs, pixel_rs[i]);
        for (int s = 0; s < 8; s++) for (size_t i = 0; i < sizeof pixel_tss; i++) m->tss[s] |= 1ull << pixel_tss[i];
        for (int s = 0; s < D3D9_VERTEX_SAMPLER0; s++) m->ss[s] = 0x1FFE;   /* D3DSAMP_ADDRESSU .. ELEMENTINDEX */
        memset(m->psc, 0xFF, sizeof m->psc), m->psci = m->pscb = 0xFFFF, m->misc = SB_PS;
    } else if (type == 3) {
        for (size_t i = 0; i < sizeof vertex_rs; i++) SETBIT(m->rs, vertex_rs[i]);
        for (int s = 0; s < 8; s++) m->tss[s] = 1ull << D3DTSS_TEXCOORDINDEX | 1ull << D3DTSS_TEXTURETRANSFORMFLAGS;
        memset(m->vsc, 0xFF, sizeof m->vsc), m->vsci = m->vscb = 0xFFFF, m->lights = 0xFF;
        m->misc = SB_VS | SB_VERTICES;
    }
}
static d3d9_sblock *sb_new(void) {
    d3d9_sblock *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->self = object_new(g_vt_sb, b);
    if (!b->self) { free(b); return NULL; }
    b->next = g_blocks, g_blocks = b;
    return b;
}
static void dv_CreateStateBlock(void) {        /* (this, type, &block) */
    if (!A32(2) || A32(1) < 1 || A32(1) > 3) RET(D3DERR_INVALIDCALL, 3);
    d3d9_sblock *b = sb_new();
    MEM32(A32(2)) = b ? b->self : 0;
    if (!b) RET(D3DERR_OUTOFVIDEOMEMORY, 3);
    sb_mask_of(&b->m, A32(1));
    sb_copy(&b->st, &d3d9, &b->m);
    RET(D3D_OK, 3);
}
static void dv_BeginStateBlock(void) {
    if (g_rec) RET(D3DERR_INVALIDCALL, 1);
    g_rec = calloc(1, sizeof *g_rec), g_rec_saved = malloc(sizeof *g_rec_saved);
    if (!g_rec || !g_rec_saved) { free(g_rec), free(g_rec_saved), g_rec = NULL, g_rec_saved = NULL; RET(D3DERR_OUTOFVIDEOMEMORY, 1); }
    *g_rec_saved = d3d9;
    RET(D3D_OK, 1);
}
static void dv_EndStateBlock(void) {           /* (this, &block) */
    if (!g_rec || !A32(1)) RET(D3DERR_INVALIDCALL, 2);
    d3d9_sblock *r = g_rec;
    g_rec = NULL;
    d3d9_sblock *b = sb_new();
    if (b) b->m = r->m, sb_copy(&b->st, &d3d9, &b->m);
    sb_copy(&d3d9, g_rec_saved, &r->m);        /* the device as it was */
    free(r), free(g_rec_saved), g_rec_saved = NULL;
    MEM32(A32(1)) = b ? b->self : 0;
    RET(b ? D3D_OK : D3DERR_OUTOFVIDEOMEMORY, 2);
}
static void sb_Capture(void) { d3d9_sblock *b = HOSTP(A32(0)); sb_copy(&b->st, &d3d9, &b->m); RET(D3D_OK, 1); }
static void sb_Apply(void) { d3d9_sblock *b = HOSTP(A32(0)); sb_copy(&d3d9, &b->st, &b->m); RET(D3D_OK, 1); }
static void sb_Release(void) {
    uint32_t n = COUNT(A32(0)) ? --COUNT(A32(0)) : 0;
    if (!n) {
        d3d9_sblock *b = HOSTP(A32(0));
        for (d3d9_sblock **p = &g_blocks; *p; p = &(*p)->next) if (*p == b) { *p = b->next; break; }
        hle_heap_free(hle_ptr(b->self));
        free(b);
    }
    RET(n, 1);
}

static void identity(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1.0f; }
static void state_defaults(int depth) {
    uint32_t *rs = d3d9.rs;
    memset(rs, 0, sizeof d3d9.rs);
    rs[D3DRS_ZENABLE] = depth ? 1 : 0, rs[D3DRS_FILLMODE] = 3, rs[D3DRS_SHADEMODE] = 2, rs[D3DRS_ZWRITEENABLE] = 1;
    rs[D3DRS_LASTPIXEL] = 1, rs[D3DRS_SRCBLEND] = 2, rs[D3DRS_DESTBLEND] = 1, rs[D3DRS_CULLMODE] = D3DCULL_CCW;
    rs[D3DRS_ZFUNC] = 4, rs[D3DRS_ALPHAFUNC] = 8, rs[D3DRS_FOGEND] = fbits(1.0f), rs[D3DRS_FOGDENSITY] = fbits(1.0f);
    rs[D3DRS_STENCILFAIL] = rs[D3DRS_STENCILZFAIL] = rs[D3DRS_STENCILPASS] = 1, rs[D3DRS_STENCILFUNC] = 8;
    rs[D3DRS_STENCILMASK] = rs[D3DRS_STENCILWRITEMASK] = 0xFFFFFFFFu, rs[D3DRS_TEXTUREFACTOR] = 0xFFFFFFFFu;
    rs[D3DRS_CLIPPING] = 1, rs[D3DRS_LIGHTING] = 1, rs[D3DRS_COLORVERTEX] = 1, rs[D3DRS_LOCALVIEWER] = 1;
    rs[D3DRS_DIFFUSEMATERIALSOURCE] = D3DMCS_COLOR1, rs[D3DRS_SPECULARMATERIALSOURCE] = D3DMCS_COLOR2;
    rs[D3DRS_POINTSIZE] = fbits(1.0f), rs[155] = fbits(1.0f), rs[158] = fbits(1.0f);       /* point size min, scale A */
    rs[D3DRS_MULTISAMPLEANTIALIAS] = 1, rs[162] = 0xFFFFFFFFu, rs[166] = fbits(64.0f);     /* sample mask, point size max */
    rs[D3DRS_COLORWRITEENABLE] = 0xF, rs[D3DRS_BLENDOP] = 1, rs[172] = 3, rs[173] = 1;      /* position and normal degree */
    rs[178] = rs[179] = fbits(1.0f), rs[182] = fbits(1.0f);                                 /* tessellation levels */
    rs[186] = rs[187] = rs[188] = 1, rs[189] = 8;                                           /* the other face's stencil */
    rs[190] = rs[191] = rs[192] = 0xF, rs[D3DRS_BLENDFACTOR] = 0xFFFFFFFFu;
    rs[D3DRS_SRCBLENDALPHA] = 2, rs[D3DRS_DESTBLENDALPHA] = 1, rs[D3DRS_BLENDOPALPHA] = 1;
    memset(d3d9.tss, 0, sizeof d3d9.tss);
    memset(d3d9.ss, 0, sizeof d3d9.ss);
    for (int i = 0; i < 8; i++) {
        uint32_t *t = d3d9.tss[i];
        t[D3DTSS_COLOROP] = i ? D3DTOP_DISABLE : D3DTOP_MODULATE, t[D3DTSS_ALPHAOP] = i ? D3DTOP_DISABLE : D3DTOP_SELECTARG1;
        t[D3DTSS_COLORARG1] = t[D3DTSS_ALPHAARG1] = D3DTA_TEXTURE, t[D3DTSS_COLORARG2] = t[D3DTSS_ALPHAARG2] = D3DTA_CURRENT;
        t[D3DTSS_TEXCOORDINDEX] = (uint32_t)i, t[D3DTSS_COLORARG0] = t[D3DTSS_ALPHAARG0] = t[D3DTSS_RESULTARG] = D3DTA_CURRENT;
    }
    for (int i = 0; i < D3D9_SAMPLERS; i++) {
        uint32_t *s = d3d9.ss[i];
        s[D3DSAMP_ADDRESSU] = s[D3DSAMP_ADDRESSV] = s[D3DSAMP_ADDRESSW] = D3DTADDRESS_WRAP;
        s[D3DSAMP_MAGFILTER] = s[D3DSAMP_MINFILTER] = D3DTEXF_POINT, s[D3DSAMP_MAXANISOTROPY] = 1;
    }
    identity(d3d9.world), identity(d3d9.view), identity(d3d9.proj);
    for (int i = 0; i < 8; i++) identity(d3d9.texm[i]);
    memset(d3d9.material, 0, sizeof d3d9.material);
    memset(d3d9.light, 0, sizeof d3d9.light);
    memset(d3d9.clip, 0, sizeof d3d9.clip);
    memset(d3d9.vsc, 0, sizeof d3d9.vsc);
    memset(d3d9.tex, 0, sizeof d3d9.tex);
    d3d9.fvf = 0, d3d9.vs = NULL, d3d9.ps = NULL, d3d9.decl = NULL, d3d9.ib = NULL;
    memset(d3d9.stream, 0, sizeof d3d9.stream);
    for (int s = 0; s < 16; s++) d3d9.stream[s].freq = 1;
}
static void target_set(d3d9_surface *s) {      /* the viewport follows what is drawn into */
    d3d9.rt = s;
    d3d9.vp.x = d3d9.vp.y = 0, d3d9.vp.w = (uint32_t)s->w, d3d9.vp.h = (uint32_t)s->h, d3d9.vp.minz = 0.0f, d3d9.vp.maxz = 1.0f;
    d3d9.scissor[0] = d3d9.scissor[1] = 0, d3d9.scissor[2] = s->w, d3d9.scissor[3] = s->h;
}

/* D3DPRESENT_PARAMETERS: width, height, format, count, multisample type and
 * quality, swap effect, window, windowed, auto depth, its format, flags,
 * refresh rate, interval. */
static uint32_t swap_setup(uint32_t pp) {
    if (hle_d3d9_swap_hook) hle_d3d9_swap_hook(pp, d3d9.open);
    int w = (int)MEM32(pp), h = (int)MEM32(pp + 4);
    if (w <= 0 || h <= 0) w = g_desk_w, h = g_desk_h;
    MEM32(pp) = (uint32_t)w, MEM32(pp + 4) = (uint32_t)h;
    if (!MEM32(pp + 8)) MEM32(pp + 8) = D3DFMT_X8R8G8B8;
    if (!MEM32(pp + 12)) MEM32(pp + 12) = 1;
    if (!d3d9.open) { if (d3d9_draw_open(w, h, hle_d3d9_headless) != 0) return D3DERR_NOTAVAILABLE; d3d9.open = 1; }
    else d3d9_draw_reset(w, h);
    d3d9.w = w, d3d9.h = h;
    if (!d3d9.back) d3d9.back = surface_new(D3D9_SURF_BACK, w, h, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT);
    if (!d3d9.back_ds) d3d9.back_ds = surface_new(D3D9_SURF_DEPTH, w, h, D3DFMT_D16, D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT);
    if (!d3d9.back || !d3d9.back_ds) return D3DERR_OUTOFVIDEOMEMORY;
    d3d9.back->w = d3d9.back_ds->w = w, d3d9.back->h = d3d9.back_ds->h = h;
    if (MEM32(pp + 36) && MEM32(pp + 40)) d3d9.back_ds->fmt = (int)MEM32(pp + 40);
    state_defaults((int)MEM32(pp + 36));
    target_set(d3d9.back);
    memset(d3d9.rt_more, 0, sizeof d3d9.rt_more);
    d3d9.ds = MEM32(pp + 36) ? d3d9.back_ds : NULL;
    fprintf(stderr, "[d3d9] back buffer %dx%d, %s, depth %s\n", w, h, MEM32(pp + 32) ? "windowed" : "full screen",
            MEM32(pp + 36) ? "yes" : "no");
    return D3D_OK;
}

/* ---- IDirect3DDevice9 ------------------------------------------------------------------ */
static const uint8_t IID_IUnknown_[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };
static const uint8_t IID_Device9[16] = { 0x96, 0x3B, 0x22, 0xD0, 0x7A, 0xBF, 0xFD, 0x43, 0x92, 0xBD, 0xA4, 0x3B, 0x0D, 0x82, 0xB9, 0xEB };
static void dv_QueryInterface(void) {          /* (this, iid, &out) */
    const uint8_t *iid = hle_ptr(A32(1));
    if (A32(2)) MEM32(A32(2)) = 0;
    if (!A32(2) || (memcmp(iid, IID_IUnknown_, 16) && memcmp(iid, IID_Device9, 16))) RET(E_NOINTERFACE_, 3);
    MEM32(A32(2)) = A32(0), COUNT(A32(0))++;
    RET(D3D_OK, 3);
}
static void dv_AddRef(void)  { RET(++COUNT(A32(0)), 1); }
static void dv_Release(void) { RET(COUNT(A32(0)) > 1 ? --COUNT(A32(0)) : 0, 1); }       /* the one device lives on */
static void dv_TestCooperativeLevel(void) { RET(D3D_OK, 1); }
static void dv_GetAvailableTextureMem(void) { RET(512u << 20, 1); }
static void dv_EvictManagedResources(void) { RET(D3D_OK, 1); }
static void dv_GetDirect3D(void) { if (A32(1)) MEM32(A32(1)) = g_d3d; COUNT(g_d3d)++; RET(D3D_OK, 2); }

/* D3DCAPS9 as a current card answers it, with no multisampling. */
static void caps_write(uint32_t p) {
    static const struct { int at; uint32_t v; } c[] = {
        { 0, 1 }, { 8, 0x00020000 }, { 12, 0x60020000 }, { 16, 0x000003A0 }, { 20, 0x80000001 }, { 24, 1 },
        { 28, 0x001BBEF0 }, { 32, 0x003FCEF2 }, { 36, 0x07732191 }, { 40, 0xFF }, { 44, 0x3FFF }, { 48, 0x3FFF },
        { 52, 0xFF }, { 56, 0x00084208 }, { 60, 0x0001ECC5 }, { 64, 0x07030700 }, { 68, 0x03030300 },
        { 72, 0x03030300 }, { 76, 0x3F }, { 80, 0x3F }, { 84, 0x1F }, { 96, 256 }, { 100, 8192 }, { 104, 8192 },
        { 108, 16 }, { 136, 0x1FF }, { 140, 0x00180008 }, { 144, 0x03FEFFFF }, { 148, 8 }, { 152, 8 },
        { 156, 0x0000017B }, { 160, 8 }, { 164, 6 }, { 168, 4 }, { 180, 0x00555555 }, { 184, 0x00FFFFFF },
        { 188, 16 }, { 192, 255 }, { 196, 0xFFFE0300 }, { 200, 256 }, { 204, 0xFFFF0000 }, { 212, 0x51 },
        { 232, 1 }, { 236, 0x30F }, { 240, 1 }, { 244, 0x03000300 }, { 248, 1 }, { 252, 24 }, { 256, 32 },
        { 260, 4 }, { 284, 0x03030700 }, { 288, 65535 }, { 292, 65535 }, { 296, 4096 }, { 300, 0 },
    };
    memset(hle_ptr(p), 0, 304);
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) MEM32(p + (uint32_t)c[i].at) = c[i].v;
    int max = d3d9.open ? d3d9_draw_max_texture() : 4096;
    MEM32(p + 88) = MEM32(p + 92) = (uint32_t)(max > 4096 ? 4096 : max);
    MEM32(p + 112) = fbits(1e10f);                                           /* the largest w */
    MEM32(p + 116) = MEM32(p + 120) = fbits(-32768.0f), MEM32(p + 124) = MEM32(p + 128) = fbits(32768.0f);
    MEM32(p + 176) = fbits(256.0f), MEM32(p + 208) = fbits(0.0f);
    const gfx_caps *gc = d3d9_draw_caps();
    MEM32(p + 240) = (uint32_t)(gc ? gc->max_targets : 4);                  /* NumSimultaneousRTs */
    if (gc && !gc->write_mask_each) MEM32(p + 32) &= ~0x4000u;              /* D3DPMISCCAPS_INDEPENDENTWRITEMASKS */
}
static void dv_GetDeviceCaps(void) { if (!A32(1)) RET(D3DERR_INVALIDCALL, 2); caps_write(A32(1)); RET(D3D_OK, 2); }
static void mode_write(uint32_t p, int w, int h) { MEM32(p) = (uint32_t)w, MEM32(p + 4) = (uint32_t)h, MEM32(p + 8) = 60, MEM32(p + 12) = D3DFMT_X8R8G8B8; }
static void dv_GetDisplayMode(void) { if (A32(2)) mode_write(A32(2), g_desk_w, g_desk_h); RET(D3D_OK, 3); }
static void dv_GetCreationParameters(void) {
    uint32_t p = A32(1);
    if (p) MEM32(p) = 0, MEM32(p + 4) = 1, MEM32(p + 8) = d3d9.window, MEM32(p + 12) = 0x40;   /* hardware vertex processing */
    RET(D3D_OK, 2);
}
static void dv_SetCursorProperties(void) { RET(D3D_OK, 4); }
static void dv_SetCursorPosition(void) { RETV(4); }
static void dv_ShowCursor(void) { RET(0, 2); }
static void dv_GetNumberOfSwapChains(void) { RET(1, 1); }
static void dv_Reset(void) { RET(swap_setup(A32(1)), 2); }
void hle_d3d9_present_now(void) { if (d3d9.open) d3d9_draw_present(); }
uint32_t hle_d3d9_device(void) { return d3d9.open ? g_dev : 0; }
static void dv_Present(void) {                 /* (this, from, to, window, dirty) */
    if (hle_d3d9_present_hook) hle_d3d9_present_hook();
    d3d9_draw_present();
    d3d9.frame++;
    if (hle_d3d9_frame_hook) hle_d3d9_frame_hook(d3d9.frame);
    RET(D3D_OK, 5);
}
static void dv_GetBackBuffer(void) {           /* (this, swap chain, number, type, &surface) */
    if (!A32(4) || A32(2)) RET(D3DERR_INVALIDCALL, 5);
    MEM32(A32(4)) = d3d9.back->self, surface_addref(d3d9.back);
    RET(D3D_OK, 5);
}
static void dv_GetRasterStatus(void) { if (A32(2)) MEM32(A32(2)) = 0, MEM32(A32(2) + 4) = 0; RET(D3D_OK, 3); }
static void dv_SetDialogBoxMode(void) { RET(D3D_OK, 2); }
static void dv_SetGammaRamp(void) { RETV(4); }
static void dv_GetGammaRamp(void) {            /* (this, swap chain, &ramp): three tables of 256 words */
    if (A32(2)) for (int c = 0; c < 3; c++) for (int i = 0; i < 256; i++) MEM16(A32(2) + (uint32_t)(c * 512 + i * 2)) = (uint16_t)(i * 257);
    RETV(3);
}
static void dv_CreateTexture(void) {           /* (this, w, h, levels, usage, format, pool, &texture, shared) */
    if (!A32(7)) RET(D3DERR_INVALIDCALL, 9);
    uint32_t t = d3d9_texture_new((int)A32(1), (int)A32(2), (int)A32(3), (int)A32(4), (int)A32(5), (int)A32(6));
    MEM32(A32(7)) = t;
    if (!t) { fprintf(stderr, "[d3d9] CreateTexture %ux%u format %u refused\n", A32(1), A32(2), A32(5)); RET(D3DERR_INVALIDCALL, 9); }
    RET(D3D_OK, 9);
}
static void dv_CreateCubeTexture(void) {       /* (this, edge, levels, usage, format, pool, &texture, shared) */
    if (!A32(6)) RET(D3DERR_INVALIDCALL, 8);
    uint32_t t = d3d9_texture_new_kind(D3D9_TEX_CUBE, (int)A32(1), (int)A32(1), 1, (int)A32(2), (int)A32(3), (int)A32(4), (int)A32(5));
    MEM32(A32(6)) = t;
    if (!t) { fprintf(stderr, "[d3d9] CreateCubeTexture %u format %u refused\n", A32(1), A32(4)); RET(D3DERR_INVALIDCALL, 8); }
    if (A32(3) & D3DUSAGE_RENDERTARGET) once("cube textures drawn into (each face is drawn into alone; the cube reads as black)");
    RET(D3D_OK, 8);
}
static void dv_CreateVolumeTexture(void) {     /* (this, w, h, depth, levels, usage, format, pool, &texture, shared) */
    if (!A32(8)) RET(D3DERR_INVALIDCALL, 10);
    uint32_t t = d3d9_texture_new_kind(D3D9_TEX_VOLUME, (int)A32(1), (int)A32(2), (int)A32(3), (int)A32(4), (int)A32(5), (int)A32(6), (int)A32(7));
    MEM32(A32(8)) = t;
    if (!t) { fprintf(stderr, "[d3d9] CreateVolumeTexture %ux%ux%u format %u refused\n", A32(1), A32(2), A32(3), A32(6)); RET(D3DERR_INVALIDCALL, 10); }
    RET(D3D_OK, 10);
}
static void dv_CreateVertexBuffer(void) {      /* (this, bytes, usage, fvf, pool, &buffer, shared) */
    if (!A32(5)) RET(D3DERR_INVALIDCALL, 7);
    RET((MEM32(A32(5)) = buffer_new(0, (int)A32(1), (int)A32(2), (int)A32(3), (int)A32(4))) ? D3D_OK : D3DERR_OUTOFVIDEOMEMORY, 7);
}
static void dv_CreateIndexBuffer(void) {       /* (this, bytes, usage, format, pool, &buffer, shared) */
    if (!A32(5)) RET(D3DERR_INVALIDCALL, 7);
    RET((MEM32(A32(5)) = buffer_new(1, (int)A32(1), (int)A32(2), (int)A32(3), (int)A32(4))) ? D3D_OK : D3DERR_OUTOFVIDEOMEMORY, 7);
}
static uint32_t lone_surface(int kind, int w, int h, int fmt, int usage, int pool, uint32_t out) {
    if (!out) return D3DERR_INVALIDCALL;
    MEM32(out) = 0;
    int null_rt = kind == D3D9_SURF_TARGET && fmt == D3DFMT_NULL;            /* depth alone is drawn with it */
    if (w <= 0 || h <= 0 || (kind == D3D9_SURF_DEPTH ? !is_depth(fmt) : !d3d9_fmt_known(fmt) && !null_rt)) return D3DERR_INVALIDCALL;
    if (kind == D3D9_SURF_TARGET && !null_rt && !d3d9_draw_format_ok(fmt, 1)) return D3DERR_NOTAVAILABLE;
    d3d9_surface *s = surface_new(kind, w, h, fmt, usage, pool);
    if (!s) return D3DERR_OUTOFVIDEOMEMORY;
    MEM32(out) = s->self;
    return D3D_OK;
}
/* (this, w, h, format, multisample, quality, lockable or discard, &surface, shared) */
static void dv_CreateRenderTarget(void) { RET(lone_surface(D3D9_SURF_TARGET, (int)A32(1), (int)A32(2), (int)A32(3), D3DUSAGE_RENDERTARGET, D3DPOOL_DEFAULT, A32(7)), 9); }
static void dv_CreateDepthStencilSurface(void) { RET(lone_surface(D3D9_SURF_DEPTH, (int)A32(1), (int)A32(2), (int)A32(3), D3DUSAGE_DEPTHSTENCIL, D3DPOOL_DEFAULT, A32(7)), 9); }
/* (this, w, h, format, pool, &surface, shared) */
static void dv_CreateOffscreenPlainSurface(void) { RET(lone_surface(D3D9_SURF_PLAIN, (int)A32(1), (int)A32(2), (int)A32(3), 0, (int)A32(4), A32(5)), 7); }

static void rect_of(uint32_t p, const d3d9_surface *s, int *r) {
    if (p) r[0] = (int)MEM32(p), r[1] = (int)MEM32(p + 4), r[2] = (int)MEM32(p + 8), r[3] = (int)MEM32(p + 12);
    else r[0] = r[1] = 0, r[2] = s->w, r[3] = s->h;
}
/* A copy between two surfaces through memory: any kind to any kind, scaled by
 * the nearest pixel if the sizes differ. */
static void copy_rect(d3d9_surface *from, const int *fr, d3d9_surface *to, const int *tr) {
    int fw = fr[2] - fr[0], fh = fr[3] - fr[1], tw = tr[2] - tr[0], th = tr[3] - tr[1];
    if (fw <= 0 || fh <= 0 || tw <= 0 || th <= 0) return;
    if (fw == tw && fh == th && d3d9_surface_copy(to, tr[0], tr[1], from, fr[0], fr[1], fw, fh)) return;
    uint8_t *px = d3d9_surface_read(from, fr[0], fr[1], fw, fh);
    if (px && (fw != tw || fh != th)) {
        uint8_t *sc = malloc((size_t)tw * (size_t)th * 4);
        for (int y = 0; sc && y < th; y++)
            for (int x = 0; x < tw; x++)
                memcpy(sc + ((size_t)y * (size_t)tw + (size_t)x) * 4, px + ((size_t)(y * fh / th) * (size_t)fw + (size_t)(x * fw / tw)) * 4, 4);
        free(px), px = sc;
    }
    if (px) d3d9_surface_write(to, tr[0], tr[1], tw, th, px);
    free(px);
}
static void dv_StretchRect(void) {             /* (this, from, its rect, to, its rect, filter) */
    d3d9_surface *from = d3d9_surface_of(A32(1)), *to = d3d9_surface_of(A32(3));
    int fr[4], tr[4];
    if (!from || !to) RET(D3DERR_INVALIDCALL, 6);
    rect_of(A32(2), from, fr), rect_of(A32(4), to, tr);
    if (on_gl(from) && on_gl(to)) d3d9_draw_blit(from, fr, to, tr, A32(5) >= D3DTEXF_LINEAR);
    else copy_rect(from, fr, to, tr);
    RET(D3D_OK, 6);
}
static void dv_UpdateSurface(void) {           /* (this, from, its rect, to, its point) */
    d3d9_surface *from = d3d9_surface_of(A32(1)), *to = d3d9_surface_of(A32(3));
    int fr[4], tr[4];
    if (!from || !to) RET(D3DERR_INVALIDCALL, 5);
    rect_of(A32(2), from, fr);
    tr[0] = A32(4) ? (int)MEM32(A32(4)) : 0, tr[1] = A32(4) ? (int)MEM32(A32(4) + 4) : 0;
    tr[2] = tr[0] + fr[2] - fr[0], tr[3] = tr[1] + fr[3] - fr[1];
    copy_rect(from, fr, to, tr);
    RET(D3D_OK, 5);
}
static void dv_UpdateTexture(void) {           /* (this, from, to) */
    d3d9_texture *from = d3d9_texture_of(A32(1)), *to = d3d9_texture_of(A32(2));
    if (!from || !to || from->type != to->type) RET(D3DERR_INVALIDCALL, 3);
    for (int f = 0; f < from->faces; f++)
        for (int i = 0; i < from->levels && i < to->levels; i++) {
            d3d9_surface *a = D3D9_LEVEL(from, f, i), *b = D3D9_LEVEL(to, f, i);
            if (from->type == D3D9_TEX_VOLUME) {               /* a volume level as it is, slices and all */
                size_t n = (size_t)a->pitch * (size_t)a->rows * (size_t)a->depth;
                if (a->bits && a->fmt == b->fmt && a->pitch == b->pitch && a->h == b->h && a->depth == b->depth && d3d9_surface_bits(b)) {
                    memcpy(hle_ptr(b->bits), hle_ptr(a->bits), n);
                    d3d9_surface_touched(b, 0, 0, b->w, b->h);
                }
                continue;
            }
            int fr[4] = { 0, 0, a->w, a->h }, tr[4] = { 0, 0, b->w, b->h };
            copy_rect(a, fr, b, tr);
        }
    RET(D3D_OK, 3);
}
static void dv_GetRenderTargetData(void) {     /* (this, target, to) */
    d3d9_surface *from = d3d9_surface_of(A32(1)), *to = d3d9_surface_of(A32(2));
    if (!from || !to) RET(D3DERR_INVALIDCALL, 3);
    int fr[4] = { 0, 0, from->w, from->h }, tr[4] = { 0, 0, to->w, to->h };
    copy_rect(from, fr, to, tr);
    RET(D3D_OK, 3);
}
static void dv_GetFrontBufferData(void) {      /* (this, swap chain, to): what was last presented is still the back buffer's */
    d3d9_surface *to = d3d9_surface_of(A32(2));
    if (!to) RET(D3DERR_INVALIDCALL, 3);
    int fr[4] = { 0, 0, d3d9.back->w, d3d9.back->h }, tr[4] = { 0, 0, to->w, to->h };
    copy_rect(d3d9.back, fr, to, tr);
    RET(D3D_OK, 3);
}
static void dv_ColorFill(void) {               /* (this, surface, rect, colour) */
    d3d9_surface *s = d3d9_surface_of(A32(1));
    int r[4];
    if (!s) RET(D3DERR_INVALIDCALL, 4);
    rect_of(A32(2), s, r);
    int w = r[2] - r[0], h = r[3] - r[1];
    uint8_t *px = w > 0 && h > 0 ? malloc((size_t)w * (size_t)h * 4) : NULL;
    uint32_t c = A32(3);
    for (int i = 0; px && i < w * h; i++) memcpy(px + 4 * i, &c, 4);     /* a D3DCOLOR is B, G, R, A in memory */
    if (px) d3d9_surface_write(s, r[0], r[1], w, h, px);
    free(px);
    RET(D3D_OK, 4);
}
/* Target 0 sets the viewport and scissor to itself; 1 to 3 (multiple render
 * targets, written by a pixel shader's oC1 to oC3) may be none. */
static void dv_SetRenderTarget(void) {         /* (this, number, surface) */
    d3d9_surface *s = d3d9_surface_of(A32(2));
    if (A32(1) > 3 || (!A32(1) && !s)) RET(D3DERR_INVALIDCALL, 3);
    if (A32(1)) {
        if (hle_d3d9_log) fprintf(stderr, "[d3d9] target %u: %s\n", A32(1), s ? "a texture" : "none");
        d3d9.rt_more[A32(1) - 1] = s;
        RET(D3D_OK, 3);
    }
    if (hle_d3d9_log) fprintf(stderr, "[d3d9] target: %s, %dx%d\n", s == d3d9.back ? "the back buffer" : "a texture", s->w, s->h);
    target_set(s);
    RET(D3D_OK, 3);
}
static void dv_GetRenderTarget(void) {
    if (A32(1) > 3 || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    d3d9_surface *s = A32(1) ? d3d9.rt_more[A32(1) - 1] : d3d9.rt;
    MEM32(A32(2)) = s ? s->self : 0;
    if (!s) RET(0x88760866u, 3);                                         /* D3DERR_NOTFOUND */
    surface_addref(s);
    RET(D3D_OK, 3);
}
static void dv_SetDepthStencilSurface(void) { d3d9.ds = d3d9_surface_of(A32(1)); RET(D3D_OK, 2); }
static void dv_GetDepthStencilSurface(void) {
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    MEM32(A32(1)) = d3d9.ds ? d3d9.ds->self : 0;
    if (!d3d9.ds) RET(0x88760866u, 2);                                   /* D3DERR_NOTFOUND */
    surface_addref(d3d9.ds);
    RET(D3D_OK, 2);
}
static void dv_BeginScene(void) { RET(D3D_OK, 1); }
static void dv_EndScene(void) { RET(D3D_OK, 1); }
static void dv_Clear(void) {                   /* (this, count, rects, flags, colour, z, stencil) */
    int n = A32(1) && A32(2) ? (int)(A32(1) < 4096 ? A32(1) : 4096) : 0;
    int32_t *r = n ? malloc((size_t)n * 16) : NULL;
    if (r) memcpy(r, hle_ptr(A32(2)), (size_t)n * 16);      /* D3DRECTs: left, top, right, bottom */
    d3d9_draw_clear(A32(3), A32(4), AF(5), A32(6), r, r ? n : 0);
    free(r);
    RET(D3D_OK, 7);
}
static float *transform_of(uint32_t which) {
    if (which >= D3DTS_TEXTURE0 && which < D3DTS_TEXTURE0 + 8) return d3d9.texm[which - D3DTS_TEXTURE0];
    return which == D3DTS_WORLD ? d3d9.world : which == D3DTS_VIEW ? d3d9.view : which == D3DTS_PROJECTION ? d3d9.proj : NULL;
}
static void rec_transform(uint32_t which) {
    REC(m_->transforms |= (uint16_t)(which == D3DTS_WORLD ? 1 : which == D3DTS_VIEW ? 2 : which == D3DTS_PROJECTION ? 4 :
                                     which >= D3DTS_TEXTURE0 && which < D3DTS_TEXTURE0 + 8 ? 8 << (which - D3DTS_TEXTURE0) : 0));
}
static void dv_SetTransform(void) {            /* (this, which, &matrix) */
    rec_transform(A32(1));
    float *m = transform_of(A32(1));
    if (m && A32(2)) memcpy(m, hle_ptr(A32(2)), 64);
    else if (!m) once("a transform other than world, view and projection");
    RET(D3D_OK, 3);
}
static void dv_GetTransform(void) {
    float *m = transform_of(A32(1)), id[16];
    if (!m) identity(id), m = id;
    if (A32(2)) memcpy(hle_ptr(A32(2)), m, 64);
    RET(D3D_OK, 3);
}
static void dv_MultiplyTransform(void) {       /* (this, which, &matrix): the given one goes first */
    rec_transform(A32(1));
    float *m = transform_of(A32(1)), a[16], r[16];
    if (m && A32(2)) {
        memcpy(a, hle_ptr(A32(2)), 64);
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                r[i * 4 + j] = a[i * 4] * m[j] + a[i * 4 + 1] * m[4 + j] + a[i * 4 + 2] * m[8 + j] + a[i * 4 + 3] * m[12 + j];
        memcpy(m, r, 64);
    }
    RET(D3D_OK, 3);
}
static void dv_SetViewport(void) {
    REC(m_->misc |= SB_VIEWPORT);
    if (A32(1)) memcpy(&d3d9.vp, hle_ptr(A32(1)), 24);
    if (hle_d3d9_log)
        fprintf(stderr, "[d3d9] viewport: %ux%u at %u,%u, depth %g to %g (under sub_%08X)\n", d3d9.vp.w, d3d9.vp.h, d3d9.vp.x, d3d9.vp.y,
                (double)d3d9.vp.minz, (double)d3d9.vp.maxz, g_cur_func);
    RET(D3D_OK, 2);
}
static void dv_GetViewport(void) { if (A32(1)) memcpy(hle_ptr(A32(1)), &d3d9.vp, 24); RET(D3D_OK, 2); }
static void dv_SetMaterial(void) { REC(m_->misc |= SB_MATERIAL); if (A32(1)) memcpy(d3d9.material, hle_ptr(A32(1)), 68); RET(D3D_OK, 2); }
static void dv_GetMaterial(void) { if (A32(1)) memcpy(hle_ptr(A32(1)), d3d9.material, 68); RET(D3D_OK, 2); }
static void dv_SetLight(void) {                /* (this, number, &light) */
    if (A32(1) >= 8) { once("more than eight lights"); RET(D3D_OK, 3); }
    REC(m_->lights |= (uint8_t)(1u << A32(1)));
    if (A32(2)) memcpy(&d3d9.light[A32(1)], hle_ptr(A32(2)), 104);
    RET(D3D_OK, 3);
}
static void dv_GetLight(void) {
    if (A32(1) >= 8 || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    memcpy(hle_ptr(A32(2)), &d3d9.light[A32(1)], 104);
    RET(D3D_OK, 3);
}
static void dv_LightEnable(void) {
    if (A32(1) < 8) { REC(m_->lights |= (uint8_t)(1u << A32(1))); d3d9.light[A32(1)].enabled = A32(2) != 0; }
    RET(D3D_OK, 3);
}
static void dv_GetLightEnable(void) { if (A32(1) < 8 && A32(2)) MEM32(A32(2)) = (uint32_t)d3d9.light[A32(1)].enabled; RET(D3D_OK, 3); }
static void dv_SetClipPlane(void) {            /* (this, number, plane: a, b, c, d) */
    if (A32(1) >= 6 || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    REC(m_->misc |= SB_CLIP);
    memcpy(d3d9.clip[A32(1)], hle_ptr(A32(2)), 16);
    RET(D3D_OK, 3);
}
static void dv_GetClipPlane(void) {
    if (A32(1) >= 6 || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    memcpy(hle_ptr(A32(2)), d3d9.clip[A32(1)], 16);
    RET(D3D_OK, 3);
}
static void dv_SetRenderState(void) {
    if (A32(1) < D3DRS_COUNT) { REC(SETBIT(m_->rs, A32(1))); d3d9.rs[A32(1)] = A32(2); }
    RET(D3D_OK, 3);
}
static void dv_GetRenderState(void) {
    if (A32(1) >= D3DRS_COUNT || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    MEM32(A32(2)) = d3d9.rs[A32(1)];
    RET(D3D_OK, 3);
}
static void dv_GetTexture(void) {              /* (this, stage, &texture) */
    int s = d3d9_sampler_slot(A32(1));
    if (s < 0 || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    d3d9_texture *t = d3d9.tex[s];
    MEM32(A32(2)) = t ? t->self : 0;
    if (t) COUNT(t->self)++;
    RET(D3D_OK, 3);
}
static void dv_SetTexture(void) {              /* (this, stage: 0..15 or D3DVERTEXTEXTURESAMPLER0..3, texture) */
    int s = d3d9_sampler_slot(A32(1));
    if (s >= 0) { REC(m_->tex |= 1u << s); d3d9.tex[s] = d3d9_texture_of(A32(2)); }
    RET(D3D_OK, 3);
}
static void dv_GetTextureStageState(void) {    /* (this, stage, which, &value) */
    if (A32(1) >= 8 || A32(2) >= D3DTSS_COUNT || !A32(3)) RET(D3DERR_INVALIDCALL, 4);
    MEM32(A32(3)) = d3d9.tss[A32(1)][A32(2)];
    RET(D3D_OK, 4);
}
static void dv_SetTextureStageState(void) {
    if (A32(1) < 8 && A32(2) < D3DTSS_COUNT) { REC(m_->tss[A32(1)] |= 1ull << A32(2)); d3d9.tss[A32(1)][A32(2)] = A32(3); }
    RET(D3D_OK, 4);
}
static void dv_GetSamplerState(void) {
    int s = d3d9_sampler_slot(A32(1));
    if (s < 0 || A32(2) >= D3DSAMP_COUNT || !A32(3)) RET(D3DERR_INVALIDCALL, 4);
    MEM32(A32(3)) = d3d9.ss[s][A32(2)];
    RET(D3D_OK, 4);
}
static void dv_SetSamplerState(void) {
    int s = d3d9_sampler_slot(A32(1));
    if (s >= 0 && A32(2) < D3DSAMP_COUNT) { REC(m_->ss[s] |= 1u << A32(2)); d3d9.ss[s][A32(2)] = A32(3); }
    RET(D3D_OK, 4);
}
static void dv_ValidateDevice(void) { if (A32(1)) MEM32(A32(1)) = 1; RET(D3D_OK, 2); }
static void dv_SetScissorRect(void) { REC(m_->misc |= SB_SCISSOR); if (A32(1)) for (int i = 0; i < 4; i++) d3d9.scissor[i] = (int)MEM32(A32(1) + 4u * (uint32_t)i); RET(D3D_OK, 2); }
static void dv_GetScissorRect(void) { if (A32(1)) for (int i = 0; i < 4; i++) MEM32(A32(1) + 4u * (uint32_t)i) = (uint32_t)d3d9.scissor[i]; RET(D3D_OK, 2); }
static void dv_SetSoftwareVertexProcessing(void) { RET(D3D_OK, 2); }
static void dv_GetSoftwareVertexProcessing(void) { RET(0, 1); }
static void dv_SetNPatchMode(void) { RET(D3D_OK, 2); }

static int prim_vertices(int prim, int n) {
    switch (prim) {
    case D3DPT_POINTLIST: return n;
    case D3DPT_LINELIST: return n * 2;
    case D3DPT_LINESTRIP: return n + 1;
    case D3DPT_TRIANGLELIST: return n * 3;
    case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return n + 2;
    }
    return 0;
}
static void dv_DrawPrimitive(void) {           /* (this, kind, first vertex, primitives) */
    d3d9_draw d = { .prim = (int)A32(1), .nprims = (int)A32(3), .first = (int)A32(2) };
    d.num_vertices = prim_vertices(d.prim, d.nprims);
    if (d.nprims > 0) d3d9_draw_prims(&d);
    RET(D3D_OK, 4);
}
static void dv_DrawIndexedPrimitive(void) {    /* (this, kind, base, lowest vertex, vertices, first index, primitives) */
    d3d9_draw d = { .prim = (int)A32(1), .nprims = (int)A32(6), .indexed = 1, .base = (int)A32(2),
                    .min_vertex = (int)A32(3), .num_vertices = (int)A32(4), .first = (int)A32(5) };
    if (d.nprims > 0) d3d9_draw_prims(&d);
    RET(D3D_OK, 7);
}
static void dv_DrawPrimitiveUP(void) {         /* (this, kind, primitives, vertices, stride) */
    d3d9_draw d = { .prim = (int)A32(1), .nprims = (int)A32(2), .user_verts = hle_ptr(A32(3)), .user_stride = (int)A32(4) };
    d.num_vertices = prim_vertices(d.prim, d.nprims);
    if (d.nprims > 0 && A32(3)) d3d9_draw_prims(&d);
    d3d9.stream[0].vb = NULL, d3d9.stream[0].stride = 0;                 /* as Direct3D leaves the stream */
    RET(D3D_OK, 5);
}
static void dv_DrawIndexedPrimitiveUP(void) {  /* (this, kind, lowest vertex, vertices, primitives, indices, their format, vertices, stride) */
    d3d9_draw d = { .prim = (int)A32(1), .nprims = (int)A32(4), .indexed = 1, .min_vertex = (int)A32(2),
                    .num_vertices = (int)A32(3), .user_index = hle_ptr(A32(5)), .index_bytes = A32(6) == D3DFMT_INDEX32 ? 4 : 2,
                    .user_verts = hle_ptr(A32(7)), .user_stride = (int)A32(8) };
    if (d.nprims > 0 && A32(5) && A32(7)) d3d9_draw_prims(&d);
    d3d9.stream[0].vb = NULL, d3d9.stream[0].stride = 0, d3d9.ib = NULL;
    RET(D3D_OK, 9);
}
static void dv_CreateVertexDeclaration(void) { /* (this, elements, &declaration) */
    if (!A32(1) || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    d3d9_vdecl *d = calloc(1, sizeof *d);
    const uint8_t *e = hle_ptr(A32(1));
    for (; d && d->n < 32 && e[0] != 0xFF; e += 8, d->n++) memcpy(&d->el[d->n], e, 8);
    if (d) d->id = g_next_id++, d->self = object_new(g_vt_decl, d);
    if (!d || !d->self) { free(d); RET(D3DERR_OUTOFVIDEOMEMORY, 3); }
    MEM32(A32(2)) = d->self;
    RET(D3D_OK, 3);
}
static void dv_SetVertexDeclaration(void) {
    REC(m_->misc |= SB_VERTICES);
    d3d9.decl = A32(1) && MEM32(A32(1)) == g_vt_decl ? HOSTP(A32(1)) : NULL;
    if (d3d9.decl) d3d9.fvf = 0;
    RET(D3D_OK, 2);
}
static void dv_GetVertexDeclaration(void) {
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    MEM32(A32(1)) = d3d9.decl ? d3d9.decl->self : 0;
    if (d3d9.decl) COUNT(d3d9.decl->self)++;
    RET(D3D_OK, 2);
}
static void dv_SetFVF(void) { REC(m_->misc |= SB_VERTICES); d3d9.fvf = A32(1); if (d3d9.fvf) d3d9.decl = NULL; RET(D3D_OK, 2); }
static void dv_GetFVF(void) { if (A32(1)) MEM32(A32(1)) = d3d9.fvf; RET(D3D_OK, 2); }
/* A shader object for tokens of the stage asked for (0xFFFE vertex, 0xFFFF
 * pixel), translated now (d3d9_sm.c). One that cannot be translated is made
 * all the same, and what is drawn with it is left out. */
static uint32_t shader_new(const uint32_t *tok, int stage, uint32_t vt) {
    uint32_t n = d3d9_sm_length(tok);
    if (!n || tok[0] >> 16 != (stage == D3D9_SM_PIXEL ? 0xFFFFu : 0xFFFEu)) return 0;
    d3d9_vshader *v = calloc(1, sizeof *v);
    if (!v) return 0;
    v->tokens = malloc((size_t)n * 4), v->ntokens = n, v->id = g_next_id++, v->stage = stage;
    if (!v->tokens) { free(v); return 0; }
    memcpy(v->tokens, tok, (size_t)n * 4);
    if (d3d9_sm_glsl(v->tokens, &v->info, &v->globals, &v->glsl) != 0)
        fprintf(stderr, "[d3d9] %s shader %d (%s_%d_%d) could not be translated (%s): what it draws will be missing\n",
                stage == D3D9_SM_PIXEL ? "pixel" : "vertex", v->id, stage == D3D9_SM_PIXEL ? "ps" : "vs",
                (int)(tok[0] >> 8 & 0xFF), (int)(tok[0] & 0xFF), v->info.why ? v->info.why : "?");
    v->self = object_new(vt, v);
    if (!v->self) { free(v->tokens), free(v->glsl), free(v->globals), free(v); return 0; }
    return v->self;
}
static void dv_CreateVertexShader(void) {      /* (this, tokens, &shader) */
    if (!A32(1) || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    uint32_t s = shader_new(hle_ptr(A32(1)), D3D9_SM_VERTEX, g_vt_vs);
    if (!s) RET(D3DERR_INVALIDCALL, 3);
    MEM32(A32(2)) = s;
    RET(D3D_OK, 3);
}
static void dv_SetVertexShader(void) { REC(m_->misc |= SB_VS); d3d9.vs = A32(1) && MEM32(A32(1)) == g_vt_vs ? HOSTP(A32(1)) : NULL; RET(D3D_OK, 2); }
static void dv_GetVertexShader(void) {
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    MEM32(A32(1)) = d3d9.vs ? d3d9.vs->self : 0;
    if (d3d9.vs) COUNT(d3d9.vs->self)++;
    RET(D3D_OK, 2);
}
static void dv_SetVertexShaderConstantF(void) { /* (this, first register, floats, registers) */
    if (A32(1) + A32(3) > 256 || !A32(2)) RET(D3DERR_INVALIDCALL, 4);
    REC(rec_range(m_->vsc, A32(1), A32(3), 256));
    memcpy(d3d9.vsc[A32(1)], hle_ptr(A32(2)), 16u * (size_t)A32(3));
    d3d9.vsc_serial++;
    RET(D3D_OK, 4);
}
static void dv_GetVertexShaderConstantF(void) {
    if (A32(1) + A32(3) > 256 || !A32(2)) RET(D3DERR_INVALIDCALL, 4);
    memcpy(hle_ptr(A32(2)), d3d9.vsc[A32(1)], 16u * (size_t)A32(3));
    RET(D3D_OK, 4);
}
static void dv_SetStreamSource(void) {         /* (this, stream, buffer, offset, stride) */
    if (A32(1) >= 16) RET(D3DERR_INVALIDCALL, 5);
    REC(m_->misc |= SB_STREAM);
    d3d9.stream[A32(1)].vb = A32(2) && MEM32(A32(2)) == g_vt_vb ? HOSTP(A32(2)) : NULL;
    d3d9.stream[A32(1)].offset = A32(3), d3d9.stream[A32(1)].stride = A32(4);
    RET(D3D_OK, 5);
}
static void dv_GetStreamSource(void) {         /* (this, stream, &buffer, &offset, &stride) */
    if (A32(1) >= 16) RET(D3DERR_INVALIDCALL, 5);
    d3d9_buffer *b = d3d9.stream[A32(1)].vb;
    if (A32(2)) { MEM32(A32(2)) = b ? b->self : 0; if (b) COUNT(b->self)++; }
    if (A32(3)) MEM32(A32(3)) = d3d9.stream[A32(1)].offset;
    if (A32(4)) MEM32(A32(4)) = d3d9.stream[A32(1)].stride;
    RET(D3D_OK, 5);
}
/* Instancing: stream 0 (as a rule) says D3DSTREAMSOURCE_INDEXEDDATA and how
 * many instances, the streams of per-instance data D3DSTREAMSOURCE_INSTANCEDATA
 * and 1; 1 alone is the default. */
static void dv_SetStreamSourceFreq(void) {     /* (this, stream, frequency) */
    if (A32(1) >= 16) RET(D3DERR_INVALIDCALL, 3);
    REC(m_->misc |= SB_STREAM);
    uint32_t f = A32(2);
    if ((f & D3DSTREAMSOURCE_INSTANCEDATA) && (f & 0x3FFFFFFF) != 1) once("instance data that moves less often than every instance");
    d3d9.stream[A32(1)].freq = f;
    RET(D3D_OK, 3);
}
static void dv_GetStreamSourceFreq(void) {     /* (this, stream, &frequency) */
    if (A32(1) >= 16 || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    MEM32(A32(2)) = d3d9.stream[A32(1)].freq;
    RET(D3D_OK, 3);
}
static void dv_SetIndices(void) { REC(m_->misc |= SB_INDICES); d3d9.ib = A32(1) && MEM32(A32(1)) == g_vt_ib ? HOSTP(A32(1)) : NULL; RET(D3D_OK, 2); }
static void dv_GetIndices(void) {
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    MEM32(A32(1)) = d3d9.ib ? d3d9.ib->self : 0;
    if (d3d9.ib) COUNT(d3d9.ib->self)++;
    RET(D3D_OK, 2);
}
static void dv_CreatePixelShader(void) {       /* (this, tokens, &shader) */
    if (!A32(1) || !A32(2)) RET(D3DERR_INVALIDCALL, 3);
    uint32_t s = shader_new(hle_ptr(A32(1)), D3D9_SM_PIXEL, g_vt_ps);
    if (!s) { MEM32(A32(2)) = 0; RET(D3DERR_INVALIDCALL, 3); }
    MEM32(A32(2)) = s;
    RET(D3D_OK, 3);
}
static void dv_SetPixelShader(void) { REC(m_->misc |= SB_PS); d3d9.ps = A32(1) && MEM32(A32(1)) == g_vt_ps ? HOSTP(A32(1)) : NULL; RET(D3D_OK, 2); }
static void dv_GetPixelShader(void) {
    if (!A32(1)) RET(D3DERR_INVALIDCALL, 2);
    MEM32(A32(1)) = d3d9.ps ? d3d9.ps->self : 0;
    if (d3d9.ps) COUNT(d3d9.ps->self)++;
    RET(D3D_OK, 2);
}
/* Integer and bool constants of either stage, and the pixel shader's floats:
 * (this, first register, values, count). */
static void consts_f(float (*to)[4], uint32_t limit, int set, unsigned *serial) {
    if (A32(1) + A32(3) > limit || !A32(2)) RET(D3DERR_INVALIDCALL, 4);
    if (set) memcpy(to[A32(1)], hle_ptr(A32(2)), 16u * (size_t)A32(3)), (*serial)++;
    else memcpy(hle_ptr(A32(2)), to[A32(1)], 16u * (size_t)A32(3));
    RET(D3D_OK, 4);
}
static void consts_i(int32_t (*to)[4], int set, unsigned *serial) {
    if (A32(1) + A32(3) > 16 || !A32(2)) RET(D3DERR_INVALIDCALL, 4);
    if (set) memcpy(to[A32(1)], hle_ptr(A32(2)), 16u * (size_t)A32(3)), (*serial)++;
    else memcpy(hle_ptr(A32(2)), to[A32(1)], 16u * (size_t)A32(3));
    RET(D3D_OK, 4);
}
static void consts_b(uint8_t *to, int set, unsigned *serial) {         /* BOOLs are 32-bit in guest memory */
    if (A32(1) + A32(3) > 16 || !A32(2)) RET(D3DERR_INVALIDCALL, 4);
    for (uint32_t i = 0; i < A32(3); i++) {
        if (set) to[A32(1) + i] = MEM32(A32(2) + 4 * i) != 0;
        else MEM32(A32(2) + 4 * i) = to[A32(1) + i];
    }
    if (set) (*serial)++;
    RET(D3D_OK, 4);
}
static void dv_SetVertexShaderConstantI(void) { REC(rec_range16(&m_->vsci, A32(1), A32(3))); consts_i(d3d9.vsci, 1, &d3d9.vsc_serial); }
static void dv_GetVertexShaderConstantI(void) { consts_i(d3d9.vsci, 0, &d3d9.vsc_serial); }
static void dv_SetVertexShaderConstantB(void) { REC(rec_range16(&m_->vscb, A32(1), A32(3))); consts_b(d3d9.vscb, 1, &d3d9.vsc_serial); }
static void dv_GetVertexShaderConstantB(void) { consts_b(d3d9.vscb, 0, &d3d9.vsc_serial); }
static void dv_SetPixelShaderConstantF(void) { REC(rec_range(m_->psc, A32(1), A32(3), 224)); consts_f(d3d9.psc, 224, 1, &d3d9.psc_serial); }
static void dv_GetPixelShaderConstantF(void) { consts_f(d3d9.psc, 224, 0, &d3d9.psc_serial); }
static void dv_SetPixelShaderConstantI(void) { REC(rec_range16(&m_->psci, A32(1), A32(3))); consts_i(d3d9.psci, 1, &d3d9.psc_serial); }
static void dv_GetPixelShaderConstantI(void) { consts_i(d3d9.psci, 0, &d3d9.psc_serial); }
static void dv_SetPixelShaderConstantB(void) { REC(rec_range16(&m_->pscb, A32(1), A32(3))); consts_b(d3d9.pscb, 1, &d3d9.psc_serial); }
static void dv_GetPixelShaderConstantB(void) { consts_b(d3d9.pscb, 0, &d3d9.psc_serial); }
/* ---- queries ------------------------------------------------------------------------------ */
/* An event is done as soon as it is issued (the backend paces its own frames);
 * a timestamp is the host's clock in nanoseconds, never disjoint; an
 * occlusion query is the backend's (one without them says every pixel of
 * the viewport passed). */
enum { D3DQUERYTYPE_EVENT = 8, D3DQUERYTYPE_OCCLUSION = 9, D3DQUERYTYPE_TIMESTAMP = 10, D3DQUERYTYPE_TIMESTAMPDISJOINT = 11,
       D3DQUERYTYPE_TIMESTAMPFREQ = 12 };
enum { D3DISSUE_END = 1, D3DISSUE_BEGIN = 2, D3DGETDATA_FLUSH = 1 };
typedef struct { uint32_t self, type; int issued; uint32_t hw; uint64_t stamp; } d3d9_query;
static uint32_t g_vt_query;
static int query_size(uint32_t type) {
    switch (type) {
    case D3DQUERYTYPE_EVENT: case D3DQUERYTYPE_OCCLUSION: case D3DQUERYTYPE_TIMESTAMPDISJOINT: return 4;
    case D3DQUERYTYPE_TIMESTAMP: case D3DQUERYTYPE_TIMESTAMPFREQ: return 8;
    }
    return 0;
}
static void dv_CreateQuery(void) {             /* (this, type, &query): no &query asks only whether the type is there */
    uint32_t type = A32(1);
    if (!query_size(type)) { if (A32(2)) MEM32(A32(2)) = 0; RET(D3DERR_NOTAVAILABLE, 3); }
    if (!A32(2)) RET(D3D_OK, 3);
    d3d9_query *q = calloc(1, sizeof *q);
    if (q) q->type = type, q->self = object_new(g_vt_query, q);
    if (!q || !q->self) { free(q); MEM32(A32(2)) = 0; RET(D3DERR_OUTOFVIDEOMEMORY, 3); }
    if (type == D3DQUERYTYPE_OCCLUSION) q->hw = d3d9_draw_query_new();
    MEM32(A32(2)) = q->self;
    RET(D3D_OK, 3);
}
static void q_Release(void) {
    uint32_t n = COUNT(A32(0)) ? --COUNT(A32(0)) : 0;
    if (!n) {
        d3d9_query *q = HOSTP(A32(0));
        d3d9_draw_query_free(q->hw);
        hle_heap_free(hle_ptr(q->self));
        free(q);
    }
    RET(n, 1);
}
static void q_GetType(void) { RET(((d3d9_query *)HOSTP(A32(0)))->type, 1); }
static void q_GetDataSize(void) { RET((uint32_t)query_size(((d3d9_query *)HOSTP(A32(0)))->type), 1); }
static void q_Issue(void) {                    /* (this, flags) */
    d3d9_query *q = HOSTP(A32(0));
    uint32_t f = A32(1);
    if (q->type == D3DQUERYTYPE_OCCLUSION) {
        if (f & D3DISSUE_BEGIN) d3d9_draw_query_begin(q->hw), q->issued = 0;
        if (f & D3DISSUE_END) d3d9_draw_query_end(q->hw), q->issued = 1;
    } else if (f & D3DISSUE_END) {
        q->issued = 1;
        if (q->type == D3DQUERYTYPE_TIMESTAMP) q->stamp = hle_now_ns();
    }
    RET(D3D_OK, 2);
}
static void q_GetData(void) {                  /* (this, data, size, flags): S_OK 0 when in, S_FALSE 1 when not yet */
    d3d9_query *q = HOSTP(A32(0));
    uint32_t data = A32(1), size = A32(2);
    uint64_t v = 0;
    switch (q->type) {
    case D3DQUERYTYPE_EVENT: v = 1; break;
    case D3DQUERYTYPE_TIMESTAMP: v = q->stamp; break;
    case D3DQUERYTYPE_TIMESTAMPDISJOINT: v = 0; break;
    case D3DQUERYTYPE_TIMESTAMPFREQ: v = 1000000000u; break;
    case D3DQUERYTYPE_OCCLUSION: {
        uint32_t px = 0;
        if (q->issued && !d3d9_draw_query_result(q->hw, &px, (A32(3) & D3DGETDATA_FLUSH) != 0)) RET(1, 4);
        v = px;
        break;
    }
    }
    if (data && size) {
        uint32_t n = (uint32_t)query_size(q->type);
        if (size < n) n = size;
        memcpy(hle_ptr(data), &v, n);          /* little-endian: the low word first */
    }
    RET(D3D_OK, 4);
}

/* ---- IDirect3D9 ------------------------------------------------------------------------ */
static void modes_default(void) {
    static const int usual[][2] = { { 640, 480 }, { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1366, 768 },
                                    { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
    int n = 0, desk = 0;
    for (int i = 0; i < (int)(sizeof usual / sizeof usual[0]); i++) {
        if (usual[i][0] > g_desk_w || usual[i][1] > g_desk_h) continue;           /* not past the screen */
        g_mode[n].w = usual[i][0], g_mode[n++].h = usual[i][1];
        desk |= usual[i][0] == g_desk_w && usual[i][1] == g_desk_h;
    }
    if (!desk) g_mode[n].w = g_desk_w, g_mode[n++].h = g_desk_h;
    g_nmode = n;
}
static void d3_Release(void) { RET(COUNT(A32(0)) > 1 ? --COUNT(A32(0)) : 0, 1); }
static void d3_RegisterSoftwareDevice(void) { RET(D3D_OK, 2); }
static void d3_GetAdapterCount(void) { RET(1, 1); }
static void d3_GetAdapterIdentifier(void) {    /* (this, adapter, flags, &identifier) */
    uint32_t p = A32(3);
    if (A32(1) || !p) RET(D3DERR_INVALIDCALL, 4);
    memset(hle_ptr(p), 0, 1100);
    const gfx_caps *gc = d3d9_draw_caps();
    strcpy(hle_ptr(p), "win32hle");                                           /* the driver's file */
    strncpy(hle_ptr(p + 512), gc && gc->name ? gc->name : hle_d3d9_renderer ? hle_d3d9_renderer : "OpenGL ES 3", 511);
    strcpy(hle_ptr(p + 1024), "\\\\.\\DISPLAY1");
    RET(D3D_OK, 4);
}
static void d3_GetAdapterModeCount(void) {
    if (!g_nmode) modes_default();
    RET(A32(1) || A32(2) != D3DFMT_X8R8G8B8 ? 0 : (uint32_t)g_nmode, 3);
}
static void d3_EnumAdapterModes(void) {        /* (this, adapter, format, number, &mode) */
    if (!g_nmode) modes_default();
    if (A32(1) || A32(2) != D3DFMT_X8R8G8B8 || A32(3) >= (uint32_t)g_nmode || !A32(4)) RET(D3DERR_INVALIDCALL, 5);
    mode_write(A32(4), g_mode[A32(3)].w, g_mode[A32(3)].h);
    RET(D3D_OK, 5);
}
static void d3_GetAdapterDisplayMode(void) { if (A32(2)) mode_write(A32(2), g_desk_w, g_desk_h); RET(D3D_OK, 3); }
/* Only the hardware device is offered: a game that falls back to the
 * reference rasteriser would be choosing something this is not. */
static void d3_CheckDeviceType(void) { RET(A32(1) || A32(2) != 1 ? D3DERR_NOTAVAILABLE : D3D_OK, 6); }
static void d3_CheckDeviceFormat(void) {       /* (this, adapter, device, adapter format, usage, kind, format) */
    int fmt = (int)A32(6), ok = A32(2) == 1;
    uint32_t use = A32(4);
    /* sRGB: read from formats of eight bits a channel (and their compressed kin), written to the 32-bit ones */
    int srgb8 = fmt == D3DFMT_A8R8G8B8 || fmt == D3DFMT_X8R8G8B8 || fmt == D3DFMT_A8B8G8R8 || fmt == D3DFMT_X8B8G8R8 ||
                fmt == D3DFMT_DXT1 || fmt == D3DFMT_DXT2 || fmt == D3DFMT_DXT3 || fmt == D3DFMT_DXT4 || fmt == D3DFMT_DXT5;
    if ((use & 0x10000) && !srgb8) ok = 0;              /* D3DUSAGE_QUERY_SRGBREAD */
    if ((use & 0x40000) && fmt != D3DFMT_A8R8G8B8 && fmt != D3DFMT_X8R8G8B8) ok = 0;    /* D3DUSAGE_QUERY_SRGBWRITE */
    if (use & D3DUSAGE_DEPTHSTENCIL)                    /* a depth buffer; as a texture, those that can be read */
        ok = ok && is_depth(fmt) && (A32(5) != D3DRTYPE_TEXTURE || d3d9_depth_texture_fmt(fmt));
    else if (use & D3DUSAGE_RENDERTARGET)                                  /* not into cubes or volumes */
        ok = ok && A32(5) != D3DRTYPE_VOLUMETEXTURE && A32(5) != D3DRTYPE_CUBETEXTURE &&
             (d3d9_draw_format_ok(fmt, 1) || (fmt == D3DFMT_NULL && A32(5) == D3DRTYPE_SURFACE));
    else ok = ok && d3d9_fmt_known(fmt) && d3d9_draw_format_ok(fmt, 0);
    RET(ok ? D3D_OK : D3DERR_NOTAVAILABLE, 7);
}
static void d3_CheckDepthStencilMatch(void) { RET(A32(2) == 1 && is_depth((int)A32(5)) ? D3D_OK : D3DERR_NOTAVAILABLE, 6); }
static void d3_CheckDeviceMultiSampleType(void) {   /* (this, adapter, device, format, windowed, samples, &quality levels) */
    if (A32(2) != 1 || A32(5)) RET(D3DERR_NOTAVAILABLE, 7);
    if (A32(6)) MEM32(A32(6)) = 1;
    RET(D3D_OK, 7);
}
static void d3_CheckDeviceFormatConversion(void) { RET(D3D_OK, 5); }
static void d3_GetDeviceCaps(void) {           /* (this, adapter, device, &caps) */
    if (A32(2) != 1 || !A32(3)) RET(D3DERR_NOTAVAILABLE, 4);
    caps_write(A32(3));
    RET(D3D_OK, 4);
}
static void d3_GetAdapterMonitor(void) { RET(0x00010001u, 2); }
static void d3_CreateDevice(void) {            /* (this, adapter, device, window, behaviour, &parameters, &device) */
    if (!A32(5) || !A32(6)) RET(D3DERR_INVALIDCALL, 7);
    MEM32(A32(6)) = 0;
    if (A32(2) != 1) RET(D3DERR_NOTAVAILABLE, 7);
    d3d9.window = A32(3) ? A32(3) : MEM32(A32(5) + 28);
    uint32_t hr = swap_setup(A32(5));
    if (hr != D3D_OK) RET(hr, 7);
    COUNT(g_dev) = 1;
    MEM32(A32(6)) = g_dev;
    RET(D3D_OK, 7);
}

/* ---- the vtables ------------------------------------------------------------------------- */
typedef struct { const char *name; recomp_func_t fn; } method;
/* Every slot gets a shim: the methods above, and for the rest one that stops
 * the run with the method's name, since it cannot know how many arguments to
 * take off the stack. */
static uint32_t vtable(const char *iface, const method *m, int n) {
    uint32_t vt = hle_va(hle_heap_alloc(4u * (uint32_t)n, 1));
    for (int i = 0; i < n; i++) {
        size_t len = strlen(iface) + strlen(m[i].name) + 3;
        char *full = malloc(len);
        snprintf(full, len, "%s::%s", iface, m[i].name);
        if (m[i].fn && !hle_resolve(full)) {
            win32hle_shim *one = calloc(2, sizeof *one);                 /* the registry keeps the pointer */
            one[0].name = full, one[0].fn = m[i].fn;
            win32hle_register(one);
        }
        MEM32(vt + 4u * (uint32_t)i) = hle_resolve_or_stub(full);
    }
    return vt;
}
#define VT(iface, table) vtable(iface, table, (int)(sizeof table / sizeof table[0]))
#define RES_HEAD(release, type) \
    { "QueryInterface", t_QueryInterface }, { "AddRef", t_AddRef }, { "Release", release }, { "GetDevice", any_GetDevice }, \
    { "SetPrivateData", NULL }, { "GetPrivateData", NULL }, { "FreePrivateData", NULL }, { "SetPriority", any_SetPriority }, \
    { "GetPriority", any_GetPriority }, { "PreLoad", any_PreLoad }, { "GetType", type }

static void make_vtables(void) {
    static const method d3[] = {
        { "QueryInterface", t_QueryInterface }, { "AddRef", t_AddRef }, { "Release", d3_Release },
        { "RegisterSoftwareDevice", d3_RegisterSoftwareDevice }, { "GetAdapterCount", d3_GetAdapterCount },
        { "GetAdapterIdentifier", d3_GetAdapterIdentifier }, { "GetAdapterModeCount", d3_GetAdapterModeCount },
        { "EnumAdapterModes", d3_EnumAdapterModes }, { "GetAdapterDisplayMode", d3_GetAdapterDisplayMode },
        { "CheckDeviceType", d3_CheckDeviceType }, { "CheckDeviceFormat", d3_CheckDeviceFormat },
        { "CheckDeviceMultiSampleType", d3_CheckDeviceMultiSampleType }, { "CheckDepthStencilMatch", d3_CheckDepthStencilMatch },
        { "CheckDeviceFormatConversion", d3_CheckDeviceFormatConversion }, { "GetDeviceCaps", d3_GetDeviceCaps },
        { "GetAdapterMonitor", d3_GetAdapterMonitor }, { "CreateDevice", d3_CreateDevice },
    };
    static const method dv[] = {
        { "QueryInterface", dv_QueryInterface }, { "AddRef", dv_AddRef }, { "Release", dv_Release },
        { "TestCooperativeLevel", dv_TestCooperativeLevel }, { "GetAvailableTextureMem", dv_GetAvailableTextureMem },
        { "EvictManagedResources", dv_EvictManagedResources }, { "GetDirect3D", dv_GetDirect3D },
        { "GetDeviceCaps", dv_GetDeviceCaps }, { "GetDisplayMode", dv_GetDisplayMode },
        { "GetCreationParameters", dv_GetCreationParameters }, { "SetCursorProperties", dv_SetCursorProperties },
        { "SetCursorPosition", dv_SetCursorPosition }, { "ShowCursor", dv_ShowCursor },
        { "CreateAdditionalSwapChain", NULL }, { "GetSwapChain", NULL }, { "GetNumberOfSwapChains", dv_GetNumberOfSwapChains },
        { "Reset", dv_Reset }, { "Present", dv_Present }, { "GetBackBuffer", dv_GetBackBuffer },
        { "GetRasterStatus", dv_GetRasterStatus }, { "SetDialogBoxMode", dv_SetDialogBoxMode },
        { "SetGammaRamp", dv_SetGammaRamp }, { "GetGammaRamp", dv_GetGammaRamp }, { "CreateTexture", dv_CreateTexture },
        { "CreateVolumeTexture", dv_CreateVolumeTexture }, { "CreateCubeTexture", dv_CreateCubeTexture },
        { "CreateVertexBuffer", dv_CreateVertexBuffer },
        { "CreateIndexBuffer", dv_CreateIndexBuffer }, { "CreateRenderTarget", dv_CreateRenderTarget },
        { "CreateDepthStencilSurface", dv_CreateDepthStencilSurface }, { "UpdateSurface", dv_UpdateSurface },
        { "UpdateTexture", dv_UpdateTexture }, { "GetRenderTargetData", dv_GetRenderTargetData },
        { "GetFrontBufferData", dv_GetFrontBufferData }, { "StretchRect", dv_StretchRect }, { "ColorFill", dv_ColorFill },
        { "CreateOffscreenPlainSurface", dv_CreateOffscreenPlainSurface }, { "SetRenderTarget", dv_SetRenderTarget },
        { "GetRenderTarget", dv_GetRenderTarget }, { "SetDepthStencilSurface", dv_SetDepthStencilSurface },
        { "GetDepthStencilSurface", dv_GetDepthStencilSurface }, { "BeginScene", dv_BeginScene }, { "EndScene", dv_EndScene },
        { "Clear", dv_Clear }, { "SetTransform", dv_SetTransform }, { "GetTransform", dv_GetTransform },
        { "MultiplyTransform", dv_MultiplyTransform }, { "SetViewport", dv_SetViewport }, { "GetViewport", dv_GetViewport },
        { "SetMaterial", dv_SetMaterial }, { "GetMaterial", dv_GetMaterial }, { "SetLight", dv_SetLight },
        { "GetLight", dv_GetLight }, { "LightEnable", dv_LightEnable }, { "GetLightEnable", dv_GetLightEnable },
        { "SetClipPlane", dv_SetClipPlane }, { "GetClipPlane", dv_GetClipPlane }, { "SetRenderState", dv_SetRenderState },
        { "GetRenderState", dv_GetRenderState }, { "CreateStateBlock", dv_CreateStateBlock }, { "BeginStateBlock", dv_BeginStateBlock },
        { "EndStateBlock", dv_EndStateBlock }, { "SetClipStatus", NULL }, { "GetClipStatus", NULL }, { "GetTexture", dv_GetTexture },
        { "SetTexture", dv_SetTexture }, { "GetTextureStageState", dv_GetTextureStageState },
        { "SetTextureStageState", dv_SetTextureStageState }, { "GetSamplerState", dv_GetSamplerState },
        { "SetSamplerState", dv_SetSamplerState }, { "ValidateDevice", dv_ValidateDevice }, { "SetPaletteEntries", NULL },
        { "GetPaletteEntries", NULL }, { "SetCurrentTexturePalette", NULL }, { "GetCurrentTexturePalette", NULL },
        { "SetScissorRect", dv_SetScissorRect }, { "GetScissorRect", dv_GetScissorRect },
        { "SetSoftwareVertexProcessing", dv_SetSoftwareVertexProcessing },
        { "GetSoftwareVertexProcessing", dv_GetSoftwareVertexProcessing }, { "SetNPatchMode", dv_SetNPatchMode },
        { "GetNPatchMode", NULL }, { "DrawPrimitive", dv_DrawPrimitive }, { "DrawIndexedPrimitive", dv_DrawIndexedPrimitive },
        { "DrawPrimitiveUP", dv_DrawPrimitiveUP }, { "DrawIndexedPrimitiveUP", dv_DrawIndexedPrimitiveUP },
        { "ProcessVertices", NULL }, { "CreateVertexDeclaration", dv_CreateVertexDeclaration },
        { "SetVertexDeclaration", dv_SetVertexDeclaration }, { "GetVertexDeclaration", dv_GetVertexDeclaration },
        { "SetFVF", dv_SetFVF }, { "GetFVF", dv_GetFVF }, { "CreateVertexShader", dv_CreateVertexShader },
        { "SetVertexShader", dv_SetVertexShader }, { "GetVertexShader", dv_GetVertexShader },
        { "SetVertexShaderConstantF", dv_SetVertexShaderConstantF }, { "GetVertexShaderConstantF", dv_GetVertexShaderConstantF },
        { "SetVertexShaderConstantI", dv_SetVertexShaderConstantI }, { "GetVertexShaderConstantI", dv_GetVertexShaderConstantI }, { "SetVertexShaderConstantB", dv_SetVertexShaderConstantB },
        { "GetVertexShaderConstantB", dv_GetVertexShaderConstantB }, { "SetStreamSource", dv_SetStreamSource }, { "GetStreamSource", dv_GetStreamSource },
        { "SetStreamSourceFreq", dv_SetStreamSourceFreq }, { "GetStreamSourceFreq", dv_GetStreamSourceFreq }, { "SetIndices", dv_SetIndices },
        { "GetIndices", dv_GetIndices }, { "CreatePixelShader", dv_CreatePixelShader }, { "SetPixelShader", dv_SetPixelShader },
        { "GetPixelShader", dv_GetPixelShader }, { "SetPixelShaderConstantF", dv_SetPixelShaderConstantF }, { "GetPixelShaderConstantF", dv_GetPixelShaderConstantF },
        { "SetPixelShaderConstantI", dv_SetPixelShaderConstantI }, { "GetPixelShaderConstantI", dv_GetPixelShaderConstantI }, { "SetPixelShaderConstantB", dv_SetPixelShaderConstantB },
        { "GetPixelShaderConstantB", dv_GetPixelShaderConstantB }, { "DrawRectPatch", NULL }, { "DrawTriPatch", NULL }, { "DeletePatch", NULL },
        { "CreateQuery", dv_CreateQuery },
    };
    static const method tx[] = {
        RES_HEAD(t_Release, t_GetType), { "SetLOD", t_SetLOD }, { "GetLOD", t_GetLOD }, { "GetLevelCount", t_GetLevelCount },
        { "SetAutoGenFilterType", t_SetAutoGenFilterType }, { "GetAutoGenFilterType", t_GetAutoGenFilterType },
        { "GenerateMipSubLevels", t_GenerateMipSubLevels }, { "GetLevelDesc", t_GetLevelDesc },
        { "GetSurfaceLevel", t_GetSurfaceLevel }, { "LockRect", t_LockRect }, { "UnlockRect", t_UnlockRect },
        { "AddDirtyRect", t_AddDirtyRect },
    };
#define BASE_TEX \
    RES_HEAD(t_Release, t_GetType), { "SetLOD", t_SetLOD }, { "GetLOD", t_GetLOD }, { "GetLevelCount", t_GetLevelCount }, \
    { "SetAutoGenFilterType", t_SetAutoGenFilterType }, { "GetAutoGenFilterType", t_GetAutoGenFilterType }, \
    { "GenerateMipSubLevels", t_GenerateMipSubLevels }
    static const method cb[] = {
        BASE_TEX, { "GetLevelDesc", t_GetLevelDesc }, { "GetCubeMapSurface", c_GetCubeMapSurface }, { "LockRect", c_LockRect },
        { "UnlockRect", c_UnlockRect }, { "AddDirtyRect", c_AddDirtyRect },
    };
    static const method vx[] = {
        BASE_TEX, { "GetLevelDesc", vt_GetLevelDesc }, { "GetVolumeLevel", vt_GetVolumeLevel }, { "LockBox", vt_LockBox },
        { "UnlockBox", vt_UnlockBox }, { "AddDirtyBox", vt_AddDirtyBox },
    };
    static const method vo[] = {
        { "QueryInterface", s_QueryInterface }, { "AddRef", s_AddRef }, { "Release", s_Release }, { "GetDevice", any_GetDevice },
        { "SetPrivateData", NULL }, { "GetPrivateData", NULL }, { "FreePrivateData", NULL }, { "GetContainer", s_GetContainer },
        { "GetDesc", vo_GetDesc }, { "LockBox", vo_LockBox }, { "UnlockBox", vo_UnlockBox },
    };
    static const method sf[] = {
        { "QueryInterface", s_QueryInterface }, { "AddRef", s_AddRef }, { "Release", s_Release }, { "GetDevice", any_GetDevice },
        { "SetPrivateData", NULL }, { "GetPrivateData", NULL }, { "FreePrivateData", NULL }, { "SetPriority", any_SetPriority },
        { "GetPriority", any_GetPriority }, { "PreLoad", any_PreLoad }, { "GetType", s_GetType },
        { "GetContainer", s_GetContainer }, { "GetDesc", s_GetDesc }, { "LockRect", s_LockRect },
        { "UnlockRect", s_UnlockRect }, { "GetDC", NULL }, { "ReleaseDC", NULL },
    };
    static const method bf[] = { RES_HEAD(b_Release, b_GetType), { "Lock", b_Lock }, { "Unlock", b_Unlock }, { "GetDesc", b_GetDesc } };
    static const method vs[] = { { "QueryInterface", t_QueryInterface }, { "AddRef", t_AddRef }, { "Release", vs_Release },
                                 { "GetDevice", any_GetDevice }, { "GetFunction", vs_GetFunction } };
    static const method qy[] = { { "QueryInterface", t_QueryInterface }, { "AddRef", t_AddRef }, { "Release", q_Release },
                                 { "GetDevice", any_GetDevice }, { "GetType", q_GetType }, { "GetDataSize", q_GetDataSize },
                                 { "Issue", q_Issue }, { "GetData", q_GetData } };
    static const method sbk[] = { { "QueryInterface", t_QueryInterface }, { "AddRef", t_AddRef }, { "Release", sb_Release },
                                  { "GetDevice", any_GetDevice }, { "Capture", sb_Capture }, { "Apply", sb_Apply } };
    static const method dc[] = { { "QueryInterface", t_QueryInterface }, { "AddRef", t_AddRef }, { "Release", decl_Release },
                                 { "GetDevice", any_GetDevice }, { "GetDeclaration", decl_GetDeclaration } };
    g_vt_d3d = VT("IDirect3D9", d3), g_vt_dev = VT("IDirect3DDevice9", dv), g_vt_tex = VT("IDirect3DTexture9", tx);
    g_vt_surf = VT("IDirect3DSurface9", sf), g_vt_vb = VT("IDirect3DVertexBuffer9", bf), g_vt_ib = VT("IDirect3DIndexBuffer9", bf);
    g_vt_vs = VT("IDirect3DVertexShader9", vs), g_vt_decl = VT("IDirect3DVertexDeclaration9", dc);
    g_vt_ps = VT("IDirect3DPixelShader9", vs);
    g_vt_sb = VT("IDirect3DStateBlock9", sbk), g_vt_query = VT("IDirect3DQuery9", qy);
    g_vt_cube = VT("IDirect3DCubeTexture9", cb), g_vt_voltex = VT("IDirect3DVolumeTexture9", vx), g_vt_vol = VT("IDirect3DVolume9", vo);
    g_d3d = hle_com_new(g_vt_d3d, 16), g_dev = hle_com_new(g_vt_dev, 16);
}

static void k_Direct3DCreate9(void) {          /* (SDK version) */
    if (!g_d3d) make_vtables();
    else COUNT(g_d3d)++;
    RET(g_d3d, 1);
}
const win32hle_shim win32hle_d3d9[] = { { "Direct3DCreate9", k_Direct3DCreate9 }, { NULL, NULL } };
#endif /* HLE_WITH_D3D9 */
