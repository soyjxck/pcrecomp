/*
 * d3d11.c - Direct3D 11 as the guest sees it (docs/D3D11.md).
 *
 * The device, its immediate context, and every object a Direct3D 11 game
 * holds: buffers, 1D, 2D and 3D textures, the four kinds of view, the six
 * kinds of shader, input layouts, blend, depth-stencil, rasterizer and
 * sampler states, queries and predicates. The guest's descriptions are read
 * here into the host forms of d3d11_priv.h; d3d11_draw.c makes and draws
 * with what the backend needs. What the guest maps (dynamic and staging
 * resources) lives in guest memory, as the guest writes it.
 *
 * Vtables come from the SDK's method order (d3d11_vtables.h); a method not
 * done here says its name once and returns E_NOTIMPL (d3d11_com.h). Deferred
 * contexts record and command lists play back (below). Not done yet: class
 * linkage, counters, shared resources, stream output, tessellation,
 * multisampling (one sample is made). A copy from the
 * GPU into a staging resource reads back at once, waiting for the GPU.
 *
 * Built only with HLE_WITH_D3D11 (it needs d3d11_draw.c and a gfx backend).
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "win32hle.h"

int hle_d3d11_headless;                         /* (the host's settings exist in every build) */
const char *hle_d3d11_renderer;
#ifndef HLE_WITH_D3D11
const win32hle_shim win32hle_d3d11[] = { { NULL, NULL } };
#else
#include "d3d11_com.h"

/* ---- COM plumbing (d3d11_com.h; dxgi.c uses it too) ---------------------------------- */
static void say_not_done(void) {
    static const char *said[512];
    static int n;
    const char *nm = g_cur_import ? g_cur_import : "?";
    for (int i = 0; i < n; i++) if (said[i] == nm) return;
    if (n < 512) said[n++] = nm;
    fprintf(stderr, "[d3d11] not done: %s\n", nm);
}
#define SOFT(n) static void soft_##n(void) { say_not_done(); RET(E_NOTIMPL_, n); }
SOFT(1) SOFT(2) SOFT(3) SOFT(4) SOFT(5) SOFT(6) SOFT(7) SOFT(8) SOFT(9) SOFT(10) SOFT(11) SOFT(12)
static const recomp_func_t g_soft[13] = { NULL, soft_1, soft_2, soft_3, soft_4, soft_5, soft_6, soft_7, soft_8, soft_9,
                                          soft_10, soft_11, soft_12 };

uint32_t com_vtable(const char *iface, const com_slot *order, int n, const com_method *done) {
    uint32_t vt = hle_va(hle_heap_alloc(4u * (uint32_t)n, 1));
    for (int i = 0; i < n; i++) {
        recomp_func_t fn = NULL;
        for (const com_method *m = done; m && m->name; m++)
            if (!strcmp(m->name, order[i].name)) { fn = m->fn; break; }
        if (!fn && order[i].slots >= 1 && order[i].slots <= 12) fn = g_soft[order[i].slots];
        size_t len = strlen(iface) + strlen(order[i].name) + 3;
        char *full = malloc(len);
        snprintf(full, len, "%s::%s", iface, order[i].name);
        if (fn && !hle_resolve(full)) {
            win32hle_shim *one = calloc(2, sizeof *one);         /* the registry keeps the pointer */
            one[0].name = full, one[0].fn = fn;
            win32hle_register(one);
        }
        MEM32(vt + 4u * (uint32_t)i) = hle_resolve_or_stub(full);
    }
    return vt;
}
uint32_t com_new(uint32_t vt, com_head *h, int kind) {
    uint32_t o = hle_com_new(vt, 16);
    if (!o) return 0;
    COM_HOST(o) = h;
    h->self = o, h->kind = kind;
    return o;
}
com_head *com_of(uint32_t obj, uint32_t kinds) {
    if (!obj) return NULL;
    com_head *h = COM_HOST(obj);
    if (!h || h->self != obj || !(kinds >> h->kind & 1)) return NULL;
    return h;
}
int com_is(uint32_t iid_va, const uint8_t *iid) { return iid_va && !memcmp(hle_ptr(iid_va), iid, 16); }
static com_head *g_dead;
uint32_t com_addref(uint32_t obj) { return obj ? ++COM_COUNT(obj) : 0; }
uint32_t com_release(uint32_t obj) {
    if (!obj) return 0;
    if (COM_COUNT(obj) > 0) COM_COUNT(obj)--;
    uint32_t n = COM_COUNT(obj);
    com_head *h = COM_HOST(obj);
    if (!n && h && !h->dead) h->dead = 1, h->next_dead = g_dead, g_dead = h;
    return n;
}
void com_hold(com_head *h) { if (h) h->held++; }
void com_let_go(com_head *h) { if (h && h->held > 0) h->held--; }
void com_free_dead(int (*bound)(const com_head *)) {
    for (int again = 1; again;) {                  /* (a view freed lets go of its resource: once more) */
        again = 0;
        com_head **at = &g_dead;
        while (*at) {
            com_head *h = *at;
            if (!h->held && !(bound && bound(h)) && COM_COUNT(h->self) == 0) {
                *at = h->next_dead;
                for (com_priv *p = h->priv, *q; p; p = q) q = p->next, free(p->data), free(p);
                uint32_t self = h->self;
                if (h->free) h->free(h);
                hle_com_free(self);
                again = 1;
            } else if (COM_COUNT(h->self) > 0) {   /* taken up again (AddRef after the last Release) */
                *at = h->next_dead, h->dead = 0;
            } else at = &h->next_dead;
        }
    }
}
void com_out(uint32_t out, uint32_t obj) {
    if (!out) return;
    MEM32(out) = obj;
    if (obj) com_addref(obj);
}
void com_AddRef(void) { RET(com_addref(A32(0)), 1); }
void com_Release(void) { RET(com_release(A32(0)), 1); }
static com_priv *priv_find(com_head *h, uint32_t guid) {
    for (com_priv *p = h ? h->priv : NULL; p; p = p->next) if (com_is(guid, p->guid)) return p;
    return NULL;
}
void com_SetPrivateData(void) {                /* (this, guid, size, data) */
    com_head *h = COM_HOST(A32(0));
    if (!h || !A32(1)) RET(E_INVALIDARG_, 4);
    com_priv *p = priv_find(h, A32(1));
    if (!A32(2) || !A32(3)) {                  /* nothing: the entry goes */
        for (com_priv **at = &h->priv; *at; at = &(*at)->next)
            if (*at == p) { *at = p->next, free(p->data), free(p); break; }
        RET(S_OK_, 4);
    }
    if (!p) {
        p = calloc(1, sizeof *p);
        memcpy(p->guid, hle_ptr(A32(1)), 16), p->next = h->priv, h->priv = p;
    }
    free(p->data);
    p->size = A32(2), p->unk = 0, p->data = malloc(p->size);
    memcpy(p->data, hle_ptr(A32(3)), p->size);
    RET(S_OK_, 4);
}
void com_SetPrivateDataInterface(void) {       /* (this, guid, unknown): kept as a pointer */
    com_head *h = COM_HOST(A32(0));
    if (!h || !A32(1)) RET(E_INVALIDARG_, 3);
    com_priv *p = priv_find(h, A32(1));
    if (!p) {
        p = calloc(1, sizeof *p);
        memcpy(p->guid, hle_ptr(A32(1)), 16), p->next = h->priv, h->priv = p;
    }
    free(p->data);
    p->size = 4, p->unk = 1, p->data = malloc(4);
    memcpy(p->data, &(uint32_t){ A32(2) }, 4);
    RET(S_OK_, 3);
}
void com_GetPrivateData(void) {                /* (this, guid, &size, data) */
    com_head *h = COM_HOST(A32(0));
    com_priv *p = priv_find(h, A32(1));
    if (!A32(2)) RET(E_INVALIDARG_, 4);
    if (!p) { MEM32(A32(2)) = 0; RET(DXGI_ERROR_NOT_FOUND_, 4); }
    if (!A32(3)) { MEM32(A32(2)) = p->size; RET(S_OK_, 4); }
    if (MEM32(A32(2)) < p->size) { MEM32(A32(2)) = p->size; RET(DXGI_ERROR_MORE_DATA_, 4); }
    memcpy(hle_ptr(A32(3)), p->data, p->size);
    MEM32(A32(2)) = p->size;
    RET(S_OK_, 4);
}

/* ---- the records ------------------------------------------------------------------- */
enum { K_DEVICE = 1, K_CONTEXT, K_BUFFER, K_TEX1D, K_TEX2D, K_TEX3D, K_SRV, K_RTV, K_DSV, K_UAV, K_VS, K_PS, K_GS, K_HS, K_DS,
       K_CS, K_IL, K_BLEND, K_DEPTH, K_RASTER, K_SAMPLER, K_QUERY, K_PREDICATE, K_DEFCTX = 29, K_CMDLIST };   /* (24..28: dxgi.c's) */
#define KM(k) (1u << (k))
#define K_RESOURCES (KM(K_BUFFER) | KM(K_TEX1D) | KM(K_TEX2D) | KM(K_TEX3D))
#define K_SHADERS (KM(K_VS) | KM(K_PS) | KM(K_GS) | KM(K_HS) | KM(K_DS) | KM(K_CS))
typedef struct { com_head h; d3d11_resource r; uint32_t desc[11]; uint32_t mapped; } res_t;
typedef struct { com_head h; d3d11_view v; uint32_t res_obj; uint32_t desc[6]; } view_t;
typedef struct { com_head h; d3d11_shader s; } shader_t;
typedef struct { com_head h; d3d11_input_layout il; } il_t;
typedef struct {
    com_head h;
    uint8_t desc[264];
    union { d3d11_blend b; d3d11_depth z; d3d11_raster r; d3d11_sampler s; } u;
} state_t;
typedef struct { com_head h; uint32_t type, misc; uint32_t q; int begun; uint64_t t0; } query_t;
#define HOST_OF(type, ptr, member) ((type *)(void *)((char *)(ptr) - offsetof(type, member)))

static uint32_t g_vt_dev, g_vt_ctx, g_vt_buf, g_vt_tex[3], g_vt_view[4], g_vt_sh[6], g_vt_il, g_vt_state[4], g_vt_query[2];
static com_head g_dev_head, g_ctx_head;
static uint32_t g_dev, g_ctx, g_level, g_flags;
static d3d11_state g_imm;                      /* the immediate context's bound state */
static d3d11_state *g_ctx_st = &g_imm;         /* the state a context method works on: a deferred context's while it records */
#define g_bound (*g_ctx_st)

/* ---- the backend ---- */
static const gfx_backend *g_backend;
static void on_leave(int waiting) { if (g_backend) g_backend->leave(waiting); }     /* (GL hands its context over) */
const gfx_backend *d3d11_backend(void) { return g_backend; }
int d3d11_open(void) {
    static int open = -1;
    if (open >= 0) return open ? 0 : -1;
    const char *want = hle_d3d11_renderer ? hle_d3d11_renderer : getenv("HLE_D3D11_RENDERER");
    const gfx_backend *g = NULL;
#ifdef GFX_WITH_VULKAN
    g = want && !strcmp(want, "gles") ? &gfx_gles : &gfx_vulkan;     /* Vulkan first: Direct3D 11 needs what ES 3.2 may not have */
#else
    g = &gfx_gles;
    if (want && strcmp(want, "gles")) fprintf(stderr, "[d3d11] renderer %s is not in this build: OpenGL ES\n", want);
#endif
    gfx_open_desc d = { "Direct3D 11", 1280, 720, hle_d3d11_headless, 1, 0 };
    gfx_yield = hle_yield;
    if (g->open(&d) != 0 || d3d11d_use(g) != 0) {
        if (g == &gfx_gles) { open = 0; return -1; }
        fprintf(stderr, "[d3d11] %s did not open: OpenGL ES instead\n", want ? want : "Vulkan");
        g = &gfx_gles;
        if (g->open(&d) != 0 || d3d11d_use(g) != 0) { open = 0; return -1; }
    }
    open = 1;
    g_backend = g;
    hle_leave_hook = on_leave;
    return 0;
}

/* ---- what the contexts hold ---- */
static int bound_now(const com_head *h) {     /* (in the state g_bound names) */
    for (int s = 0; s < D3D11_STAGES; s++) {
        if (g_bound.sh[s] && &HOST_OF(shader_t, g_bound.sh[s], s)->h == h) return 1;
        for (int i = 0; i < 14; i++) if (g_bound.cb[s][i].b && &HOST_OF(res_t, g_bound.cb[s][i].b, r)->h == h) return 1;
        for (int i = 0; i < 128; i++) if (g_bound.srv[s][i] && &HOST_OF(view_t, g_bound.srv[s][i], v)->h == h) return 1;
        for (int i = 0; i < 16; i++) if (g_bound.smp[s][i] && &HOST_OF(state_t, g_bound.smp[s][i], u.s)->h == h) return 1;
    }
    for (int i = 0; i < 32; i++) if (g_bound.vb[i].b && &HOST_OF(res_t, g_bound.vb[i].b, r)->h == h) return 1;
    if (g_bound.ib && &HOST_OF(res_t, g_bound.ib, r)->h == h) return 1;
    if (g_bound.il && &HOST_OF(il_t, g_bound.il, il)->h == h) return 1;
    for (int i = 0; i < 8; i++) {
        if (g_bound.rtv[i] && &HOST_OF(view_t, g_bound.rtv[i], v)->h == h) return 1;
        if (g_bound.uav[i] && &HOST_OF(view_t, g_bound.uav[i], v)->h == h) return 1;
        if (g_bound.cs_uav[i] && &HOST_OF(view_t, g_bound.cs_uav[i], v)->h == h) return 1;
    }
    if (g_bound.dsv && &HOST_OF(view_t, g_bound.dsv, v)->h == h) return 1;
    if (g_bound.rs && &HOST_OF(state_t, g_bound.rs, u.r)->h == h) return 1;
    if (g_bound.bs && &HOST_OF(state_t, g_bound.bs, u.b)->h == h) return 1;
    if (g_bound.ds && &HOST_OF(state_t, g_bound.ds, u.z)->h == h) return 1;
    return 0;
}
static int held_by_deferred(const com_head *h);   /* (deferred contexts and command lists, below) */
static int bound(const com_head *h) { return bound_now(h) || held_by_deferred(h); }
void d3d11_frame_done(void) { com_free_dead(bound); }
uint32_t d3d11_device(void) { return g_dev; }

static res_t *res_of(uint32_t obj) { return (res_t *)com_of(obj, K_RESOURCES); }
static view_t *view_of(uint32_t obj, int kind) { return (view_t *)com_of(obj, KM(kind)); }
static d3d11_resource *R(uint32_t obj) { res_t *r = res_of(obj); return r ? &r->r : NULL; }
static d3d11_view *V(uint32_t obj, int kind) { view_t *v = view_of(obj, kind); return v ? &v->v : NULL; }
static uint32_t self_res(const d3d11_resource *r) { return r ? HOST_OF(res_t, r, r)->h.self : 0; }
static uint32_t self_view(const d3d11_view *v) { return v ? HOST_OF(view_t, v, v)->h.self : 0; }

/* ---- resources ------------------------------------------------------------------- */
static uint32_t full_levels(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = w > h ? w : h, n = 1;
    if (d > m) m = d;
    while (m > 1) m >>= 1, n++;
    return n;
}
/* A subresource's place in the CPU's copy: rows of blocks, each row a multiple of four bytes. */
static uint32_t sub_layout(const d3d11_resource *r, uint32_t sub, uint32_t *row, uint32_t *slice) {
    const d3d11_fmt *f = d3d11_format(r->fmt);
    uint32_t bytes = f ? f->bytes : 4, block = f ? f->block : 1, levels = r->levels ? r->levels : 1, off = 0;
    for (uint32_t s = 0;; s++) {
        uint32_t l = s % levels;
        uint32_t w = r->w >> l ? r->w >> l : 1, h = r->h >> l ? r->h >> l : 1, d = r->depth >> l ? r->depth >> l : 1;
        if (r->dim != D3D11_DIM_TEXTURE3D) d = 1;
        if (r->dim == D3D11_DIM_TEXTURE1D) h = 1;
        uint32_t rp = ((w + block - 1) / block * bytes + 3) & ~3u, sp = rp * ((h + block - 1) / block);
        if (s == sub) { *row = rp, *slice = sp; return off; }
        off += sp * d;
        if (s > 1u << 16) return off;
    }
}
static uint32_t subresources(const d3d11_resource *r) {
    return r->dim == D3D11_DIM_BUFFER ? 1 : (r->levels ? r->levels : 1) * (r->dim == D3D11_DIM_TEXTURE3D ? 1 : (r->layers ? r->layers : 1));
}
static void res_free(com_head *h) {
    res_t *r = (res_t *)h;
    d3d11d_resource_destroy(&r->r);
    if (r->r.mem) hle_heap_free(r->r.mem);
    free(r);
}
/* A resource from its description (in host form) and its first data (guest D3D11_SUBRESOURCE_DATA[]). */
static uint32_t res_new(res_t *r, uint32_t init, uint32_t out) {
    d3d11_resource *x = &r->r;
    uint32_t n = subresources(x);
    if ((x->usage == D3D11_USAGE_DYNAMIC_ || x->usage == D3D11_USAGE_STAGING_)) {     /* the CPU's copy, in guest memory */
        uint32_t row, slice, size = x->dim == D3D11_DIM_BUFFER ? x->size : sub_layout(x, n, &row, &slice);
        x->mem = hle_heap_alloc(size ? size : 4, 1);
        if (!x->mem) { free(r); return E_OUTOFMEMORY_; }
    }
    d3d11_init *in = NULL;
    if (init) {
        in = calloc(n, sizeof *in);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t d = init + 12u * i;
            in[i].data = MEM32(d) ? hle_ptr(MEM32(d)) : NULL, in[i].row_pitch = MEM32(d + 4), in[i].slice_pitch = MEM32(d + 8);
            if (x->mem && in[i].data) {        /* the CPU's copy starts with it too */
                if (x->dim == D3D11_DIM_BUFFER) { memcpy(x->mem, in[i].data, x->size); continue; }
                uint32_t row, slice, off = sub_layout(x, i, &row, &slice), l = i % (x->levels ? x->levels : 1);
                const d3d11_fmt *f = d3d11_format(x->fmt);
                uint32_t block = f ? f->block : 1, h = x->h >> l ? x->h >> l : 1, d = x->depth >> l ? x->depth >> l : 1;
                if (x->dim != D3D11_DIM_TEXTURE3D) d = 1;
                if (x->dim == D3D11_DIM_TEXTURE1D) h = 1;
                uint32_t rows = (h + block - 1) / block, copy = row < in[i].row_pitch || !in[i].row_pitch ? row : in[i].row_pitch;
                for (uint32_t z = 0; z < d; z++)
                    for (uint32_t y = 0; y < rows; y++)
                        memcpy(x->mem + off + z * slice + y * row,
                               (const uint8_t *)in[i].data + z * in[i].slice_pitch + y * (in[i].row_pitch ? in[i].row_pitch : row), copy);
            }
        }
    }
    int rc = d3d11d_resource_create(x, in);
    free(in);
    if (rc != 0) { if (x->mem) hle_heap_free(x->mem); free(r); return E_INVALIDARG_; }
    r->h.free = res_free;
    uint32_t vt = x->dim == D3D11_DIM_BUFFER ? g_vt_buf : g_vt_tex[x->dim - D3D11_DIM_TEXTURE1D];
    int kind = x->dim == D3D11_DIM_BUFFER ? K_BUFFER : K_TEX1D + (x->dim - D3D11_DIM_TEXTURE1D);
    if (!com_new(vt, &r->h, kind)) { d3d11d_resource_destroy(x); free(r); return E_OUTOFMEMORY_; }
    MEM32(out) = r->h.self;
    return S_OK_;
}
static void dv_CreateBuffer(void) {            /* (this, desc, init, &buffer) */
    uint32_t d = A32(1);
    if (!d || !MEM32(d)) RET(E_INVALIDARG_, 4);
    if (!A32(3)) RET(S_FALSE_, 4);
    res_t *r = calloc(1, sizeof *r);
    r->r.dim = D3D11_DIM_BUFFER, r->r.size = MEM32(d), r->r.usage = MEM32(d + 4), r->r.bind = MEM32(d + 8);
    r->r.cpu = MEM32(d + 12), r->r.misc = MEM32(d + 16), r->r.stride = MEM32(d + 20), r->r.levels = 1, r->r.layers = 1;
    memcpy(r->desc, hle_ptr(d), 24);
    RET(res_new(r, A32(2), A32(3)), 4);
}
static void dv_CreateTexture1D(void) {         /* (this, desc, init, &texture) */
    uint32_t d = A32(1);
    if (!d || !A32(3)) RET(d ? S_FALSE_ : E_INVALIDARG_, 4);
    res_t *r = calloc(1, sizeof *r);
    d3d11_resource *x = &r->r;
    x->dim = D3D11_DIM_TEXTURE1D, x->w = MEM32(d), x->h = 1, x->depth = 1, x->levels = MEM32(d + 4), x->layers = MEM32(d + 8);
    x->fmt = MEM32(d + 12), x->usage = MEM32(d + 16), x->bind = MEM32(d + 20), x->cpu = MEM32(d + 24), x->misc = MEM32(d + 28);
    x->samples = 1;
    if (!x->levels) x->levels = full_levels(x->w, 1, 1);
    memcpy(r->desc, hle_ptr(d), 32), r->desc[1] = x->levels;
    RET(res_new(r, A32(2), A32(3)), 4);
}
static void dv_CreateTexture2D(void) {         /* (this, desc, init, &texture) */
    uint32_t d = A32(1);
    if (!d || !A32(3)) RET(d ? S_FALSE_ : E_INVALIDARG_, 4);
    res_t *r = calloc(1, sizeof *r);
    d3d11_resource *x = &r->r;
    x->dim = D3D11_DIM_TEXTURE2D, x->w = MEM32(d), x->h = MEM32(d + 4), x->depth = 1, x->levels = MEM32(d + 8);
    x->layers = MEM32(d + 12), x->fmt = MEM32(d + 16), x->samples = MEM32(d + 20), x->usage = MEM32(d + 28);
    x->bind = MEM32(d + 32), x->cpu = MEM32(d + 36), x->misc = MEM32(d + 40);
    if (!x->levels) x->levels = full_levels(x->w, x->h, 1);
    memcpy(r->desc, hle_ptr(d), 44), r->desc[2] = x->levels;
    RET(res_new(r, A32(2), A32(3)), 4);
}
static void dv_CreateTexture3D(void) {         /* (this, desc, init, &texture) */
    uint32_t d = A32(1);
    if (!d || !A32(3)) RET(d ? S_FALSE_ : E_INVALIDARG_, 4);
    res_t *r = calloc(1, sizeof *r);
    d3d11_resource *x = &r->r;
    x->dim = D3D11_DIM_TEXTURE3D, x->w = MEM32(d), x->h = MEM32(d + 4), x->depth = MEM32(d + 8), x->levels = MEM32(d + 12);
    x->fmt = MEM32(d + 16), x->usage = MEM32(d + 20), x->bind = MEM32(d + 24), x->cpu = MEM32(d + 28), x->misc = MEM32(d + 32);
    x->layers = 1, x->samples = 1;
    if (!x->levels) x->levels = full_levels(x->w, x->h, x->depth);
    memcpy(r->desc, hle_ptr(d), 36), r->desc[3] = x->levels;
    RET(res_new(r, A32(2), A32(3)), 4);
}
uint32_t d3d11_back_buffer(uint32_t w, uint32_t h, uint32_t fmt, d3d11_resource **res) {
    res_t *r = calloc(1, sizeof *r);
    d3d11_resource *x = &r->r;
    x->dim = D3D11_DIM_TEXTURE2D, x->w = w, x->h = h, x->depth = 1, x->levels = 1, x->layers = 1, x->fmt = fmt, x->samples = 1;
    x->bind = D3D11_BIND_RENDER_TARGET_ | D3D11_BIND_SHADER_RESOURCE_;
    uint32_t desc[11] = { w, h, 1, 1, fmt, 1, 0, 0, x->bind, 0, 0 };
    memcpy(r->desc, desc, sizeof desc);
    uint32_t out = 0, tmp = hle_va(hle_heap_alloc(4, 1));
    if (res_new(r, 0, tmp) == S_OK_) out = MEM32(tmp), *res = &((res_t *)COM_HOST(out))->r;
    hle_heap_free(hle_ptr(tmp));
    return out;
}
/* ID3D11Resource and its kinds */
static void r_GetDevice(void) { com_out(A32(1), g_dev); RET(0, 2); }
static void r_GetType(void) {                  /* (this, &dimension) */
    res_t *r = res_of(A32(0));
    if (A32(1)) MEM32(A32(1)) = r ? (uint32_t)r->r.dim : 0;
    RET(0, 2);
}
static void r_SetEvictionPriority(void) { RET(0, 2); }
static void r_GetEvictionPriority(void) { RET(0, 1); }
static void r_GetDesc(void) {                  /* (this, &desc) */
    res_t *r = res_of(A32(0));
    static const uint32_t size[] = { 0, 24, 32, 44, 36 };
    if (r && A32(1)) memcpy(hle_ptr(A32(1)), r->desc, size[r->r.dim]);
    RET(0, 2);
}

/* ---- views ---------------------------------------------------------------------- */
static void view_free(com_head *h) {
    view_t *v = (view_t *)h;
    d3d11d_view_destroy(&v->v);
    res_t *r = res_of(v->res_obj);
    if (r) com_let_go(&r->h);
    free(v);
}
/* A view's type of a resource with no description of its own. */
static int whole_type(const d3d11_resource *r) {
    if (r->dim == D3D11_DIM_TEXTURE3D) return GFX_VIEW_3D;
    if (r->misc & D3D11_MISC_TEXTURECUBE_) return r->layers > 6 ? GFX_VIEW_CUBE_ARRAY : GFX_VIEW_CUBE;
    return r->layers > 1 ? GFX_VIEW_2D_ARRAY : GFX_VIEW_2D;
}
/* The view from its description: kind, Direct3D's dimension and the union's words. */
static int view_decode(view_t *v, int kind, uint32_t dim, const uint32_t *u) {
    d3d11_view *x = &v->v;
    const d3d11_resource *r = x->res;
    x->kind = kind, x->levels = 1, x->layers = 1;
    if (kind == D3D11V_SRV) {
        switch (dim) {
        case 1: x->first_elem = u[0], x->elems = u[1]; break;                                 /* BUFFER */
        case 11: x->first_elem = u[0], x->elems = u[1], x->raw = u[2] & 1; break;               /* BUFFEREX */
        case 2: x->vtype = GFX_VIEW_2D, x->first_level = u[0], x->levels = u[1]; break;          /* TEXTURE1D */
        case 3: case 5: x->vtype = GFX_VIEW_2D_ARRAY, x->first_level = u[0], x->levels = u[1], x->first_layer = u[2], x->layers = u[3]; break;
        case 4: x->vtype = GFX_VIEW_2D, x->first_level = u[0], x->levels = u[1]; break;          /* TEXTURE2D */
        case 6: x->vtype = GFX_VIEW_2D; break;                                                   /* TEXTURE2DMS */
        case 7: x->vtype = GFX_VIEW_2D_ARRAY, x->first_layer = u[0], x->layers = u[1]; break;
        case 8: x->vtype = GFX_VIEW_3D, x->first_level = u[0], x->levels = u[1]; break;
        case 9: x->vtype = GFX_VIEW_CUBE, x->first_level = u[0], x->levels = u[1], x->layers = 6; break;
        case 10: x->vtype = GFX_VIEW_CUBE_ARRAY, x->first_level = u[0], x->levels = u[1], x->first_layer = u[2], x->layers = u[3] * 6; break;
        default: return -1;
        }
        if (x->levels == 0xFFFFFFFFu) x->levels = 0;         /* -1: every level from the first */
    } else if (kind == D3D11V_UAV) {
        switch (dim) {
        case 1: x->first_elem = u[0], x->elems = u[1], x->raw = u[2] & 1; break;
        case 2: case 4: x->vtype = GFX_VIEW_2D, x->first_level = u[0]; break;
        case 3: case 5: x->vtype = GFX_VIEW_2D_ARRAY, x->first_level = u[0], x->first_layer = u[1], x->layers = u[2]; break;
        case 8: x->vtype = GFX_VIEW_3D, x->first_level = u[0]; break;
        default: return -1;
        }
    } else {                                   /* RTV, DSV: one level, one layer (the first of an array) */
        int d = kind == D3D11V_DSV ? (int)dim + 1 : (int)dim;                   /* DSV's numbers lack BUFFER */
        switch (d) {
        case 2: case 4: x->vtype = GFX_VIEW_2D, x->first_level = u[0]; break;
        case 3: case 5: x->vtype = GFX_VIEW_2D, x->first_level = u[0], x->first_layer = u[1], x->layers = u[2]; break;
        case 6: x->vtype = GFX_VIEW_2D; break;
        case 7: x->vtype = GFX_VIEW_2D, x->first_layer = u[0], x->layers = u[1]; break;
        case 8: x->vtype = GFX_VIEW_2D, x->first_level = u[0], x->first_layer = u[1], x->layers = u[2]; break;
        default: return -1;
        }
    }
    (void)r;
    return 0;
}
/* Create*View: (this, resource, desc or NULL, &view). */
static void make_view(int kind, int dsc_words) {
    res_t *r = res_of(A32(1));
    if (!r) RET(E_INVALIDARG_, 4);
    if (!A32(3)) RET(S_FALSE_, 4);
    view_t *v = calloc(1, sizeof *v);
    d3d11_view *x = &v->v;
    x->res = &r->r, v->res_obj = r->h.self;
    uint32_t d = A32(2), u[4] = { 0 };
    if (d) {
        memcpy(v->desc, hle_ptr(d), (size_t)dsc_words * 4);
        x->fmt = v->desc[0];
        if (kind == D3D11V_DSV) x->flags = v->desc[2];
        memcpy(u, &v->desc[kind == D3D11V_DSV ? 3 : 2], (size_t)(dsc_words - (kind == D3D11V_DSV ? 3 : 2)) * 4);
        if (view_decode(v, kind, v->desc[1], u) != 0) { free(v); RET(E_INVALIDARG_, 4); }
    } else {                                   /* the whole resource, as it is */
        x->kind = kind, x->fmt = r->r.fmt;
        x->vtype = kind == D3D11V_SRV || kind == D3D11V_UAV ? whole_type(&r->r) : GFX_VIEW_2D;   /* (a target: its first layer) */
        x->levels = kind == D3D11V_SRV ? 0 : 1, x->layers = r->r.layers;
        if (r->r.dim == D3D11_DIM_BUFFER) x->elems = r->r.stride ? r->r.size / r->r.stride : r->r.size / 4, x->raw = !r->r.stride;
        static const uint32_t srv_dim[] = { 0, 1, 2, 4, 8 }, rtv_dim[] = { 0, 1, 2, 4, 8 }, dsv_dim[] = { 0, 0, 1, 3, 0 };
        v->desc[0] = r->r.fmt;
        v->desc[1] = kind == D3D11V_SRV ? srv_dim[r->r.dim] : kind == D3D11V_DSV ? dsv_dim[r->r.dim] : rtv_dim[r->r.dim];
        if (kind == D3D11V_SRV && (r->r.misc & D3D11_MISC_TEXTURECUBE_)) v->desc[1] = 9;
        if (kind == D3D11V_SRV && r->r.dim != D3D11_DIM_BUFFER) v->desc[3] = r->r.levels;
    }
    if (d3d11d_view_create(x) != 0) { free(v); RET(E_INVALIDARG_, 4); }
    static const int k[] = { 0, K_SRV, K_RTV, K_DSV, K_UAV };
    v->h.free = view_free;
    if (!com_new(g_vt_view[kind - 1], &v->h, k[kind])) { d3d11d_view_destroy(x); free(v); RET(E_OUTOFMEMORY_, 4); }
    com_hold(&r->h);
    MEM32(A32(3)) = v->h.self;
    RET(S_OK_, 4);
}
static void dv_CreateShaderResourceView(void) { make_view(D3D11V_SRV, 6); }
static void dv_CreateRenderTargetView(void) { make_view(D3D11V_RTV, 5); }
static void dv_CreateDepthStencilView(void) { make_view(D3D11V_DSV, 6); }
static void dv_CreateUnorderedAccessView(void) { make_view(D3D11V_UAV, 5); }
static void v_GetResource(void) {              /* (this, &resource) */
    view_t *v = (view_t *)com_of(A32(0), KM(K_SRV) | KM(K_RTV) | KM(K_DSV) | KM(K_UAV));
    com_out(A32(1), v ? v->res_obj : 0);
    RET(0, 2);
}
static void v_GetDesc(void) {                  /* (this, &desc) */
    com_head *h = com_of(A32(0), KM(K_SRV) | KM(K_RTV) | KM(K_DSV) | KM(K_UAV));
    if (h && A32(1)) memcpy(hle_ptr(A32(1)), ((view_t *)h)->desc, h->kind == K_SRV || h->kind == K_DSV ? 24 : 20);
    RET(0, 2);
}

/* ---- shaders and input layouts ---------------------------------------------------- */
static void shader_free(com_head *h) {
    shader_t *s = (shader_t *)h;
    d3d11d_shader_destroy(&s->s);
    free(s->s.blob);
    free(s);
}
static void make_shader(int stage, int args, uint32_t code, uint32_t size, uint32_t out) {
    if (!code || !size) RET(E_INVALIDARG_, args);
    if (!out) RET(S_FALSE_, args);
    shader_t *s = calloc(1, sizeof *s);
    s->s.blob = malloc(size), s->s.size = size;
    memcpy(s->s.blob, hle_ptr(code), size);
    if (d3d11d_shader_create(&s->s) != 0 || s->s.stage != stage) {
        fprintf(stderr, "[d3d11] a shader of the wrong stage or that does not parse\n");
        free(s->s.blob), free(s);
        RET(E_INVALIDARG_, args);
    }
    static const int kind[] = { K_VS, K_PS, K_GS, K_CS, K_HS, K_DS };
    s->h.free = shader_free;
    if (!com_new(g_vt_sh[stage], &s->h, kind[stage])) { free(s->s.blob), free(s); RET(E_OUTOFMEMORY_, args); }
    MEM32(out) = s->h.self;
    RET(S_OK_, args);
}
/* Create*Shader: (this, code, size, class linkage, &shader) */
static void dv_CreateVertexShader(void) { make_shader(D3D11S_VS, 5, A32(1), A32(2), A32(4)); }
static void dv_CreatePixelShader(void) { make_shader(D3D11S_PS, 5, A32(1), A32(2), A32(4)); }
static void dv_CreateGeometryShader(void) { make_shader(D3D11S_GS, 5, A32(1), A32(2), A32(4)); }
static void dv_CreateHullShader(void) { make_shader(D3D11S_HS, 5, A32(1), A32(2), A32(4)); }
static void dv_CreateDomainShader(void) { make_shader(D3D11S_DS, 5, A32(1), A32(2), A32(4)); }
static void dv_CreateComputeShader(void) { make_shader(D3D11S_CS, 5, A32(1), A32(2), A32(4)); }
/* (this, code, size, SO declaration, entries, strides, strides count, rasterized stream, class linkage, &shader) */
static void dv_CreateGeometryShaderWithStreamOutput(void) {
    if (A32(3) && A32(4)) {
        static int said;
        if (!said++) fprintf(stderr, "[d3d11] not done: stream output (a geometry shader's vertices are drawn, not kept)\n");
    }
    if (!A32(1)) {                             /* no shader: stream output of the vertex shader's */
        if (A32(9)) MEM32(A32(9)) = 0;
        RET(E_NOTIMPL_, 10);
    }
    make_shader(D3D11S_GS, 10, A32(1), A32(2), A32(9));
}
static void il_free(com_head *h) { free(h); }
static void dv_CreateInputLayout(void) {       /* (this, elements, count, code, size, &layout) */
    uint32_t e = A32(1), n = A32(2);
    if ((!e && n) || n > 32) RET(E_INVALIDARG_, 6);
    if (!A32(5)) RET(S_FALSE_, 6);
    il_t *l = calloc(1, sizeof *l);
    l->il.n = (int)n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t d = e + 28u * i;
        d3d11_elem *x = &l->il.e[i];
        const char *name = MEM32(d) ? (const char *)hle_ptr(MEM32(d)) : "";
        snprintf(x->name, sizeof x->name, "%s", name);
        x->index = MEM32(d + 4), x->fmt = MEM32(d + 8), x->slot = MEM32(d + 12), x->offset = MEM32(d + 16);
        x->per_instance = MEM32(d + 20) == 1, x->step = MEM32(d + 24);
    }
    if (d3d11d_layout_resolve(&l->il) != 0) fprintf(stderr, "[d3d11] an input layout names a format that is not vertex data\n");
    l->h.free = il_free;
    if (!com_new(g_vt_il, &l->h, K_IL)) { free(l); RET(E_OUTOFMEMORY_, 6); }
    MEM32(A32(5)) = l->h.self;
    RET(S_OK_, 6);
}

/* ---- states: one object for each content, as Direct3D 11 gives ---------------------- */
static state_t *g_states[4][4096];
static int g_nstates[4];
static void state_free(com_head *h) {
    state_t *s = (state_t *)h;
    int k = h->kind - K_BLEND;
    for (int i = 0; i < g_nstates[k]; i++)
        if (g_states[k][i] == s) { g_states[k][i] = g_states[k][--g_nstates[k]]; break; }
    free(s);
}
/* Create*State: (this, desc, &state) */
static void make_state(int k, uint32_t size) {
    if (!A32(1)) RET(E_INVALIDARG_, 3);
    if (!A32(2)) RET(S_FALSE_, 3);
    const uint8_t *d = hle_ptr(A32(1));
    for (int i = 0; i < g_nstates[k]; i++)
        if (!memcmp(g_states[k][i]->desc, d, size)) { com_out(A32(2), g_states[k][i]->h.self); RET(S_OK_, 3); }
    if (g_nstates[k] >= 4096) RET(E_OUTOFMEMORY_, 3);       /* (Direct3D 11's own limit) */
    state_t *s = calloc(1, sizeof *s);
    memcpy(s->desc, d, size);
    switch (k) {
    case 0: d3d11d_blend_decode(&s->u.b, (const D3D11_BLEND_DESC_ *)(const void *)s->desc); break;
    case 1: d3d11d_depth_decode(&s->u.z, (const D3D11_DEPTH_STENCIL_DESC_ *)(const void *)s->desc); break;
    case 2: d3d11d_raster_decode(&s->u.r, (const D3D11_RASTERIZER_DESC_ *)(const void *)s->desc); break;
    default: d3d11d_sampler_decode(&s->u.s, (const D3D11_SAMPLER_DESC_ *)(const void *)s->desc); break;
    }
    s->h.free = state_free;
    if (!com_new(g_vt_state[k], &s->h, K_BLEND + k)) { free(s); RET(E_OUTOFMEMORY_, 3); }
    g_states[k][g_nstates[k]++] = s;
    MEM32(A32(2)) = s->h.self;
    RET(S_OK_, 3);
}
static void dv_CreateBlendState(void) { make_state(0, sizeof(D3D11_BLEND_DESC_)); }
static void dv_CreateDepthStencilState(void) { make_state(1, sizeof(D3D11_DEPTH_STENCIL_DESC_)); }
static void dv_CreateRasterizerState(void) { make_state(2, sizeof(D3D11_RASTERIZER_DESC_)); }
static void dv_CreateSamplerState(void) { make_state(3, sizeof(D3D11_SAMPLER_DESC_)); }
static void st_GetDesc(void) {                 /* (this, &desc) */
    com_head *h = com_of(A32(0), KM(K_BLEND) | KM(K_DEPTH) | KM(K_RASTER) | KM(K_SAMPLER));
    static const uint32_t size[4] = { sizeof(D3D11_BLEND_DESC_), sizeof(D3D11_DEPTH_STENCIL_DESC_), sizeof(D3D11_RASTERIZER_DESC_),
                                      sizeof(D3D11_SAMPLER_DESC_) };
    if (h && A32(1)) memcpy(hle_ptr(A32(1)), ((state_t *)h)->desc, size[h->kind - K_BLEND]);
    RET(0, 2);
}

/* ---- queries ----------------------------------------------------------------------- */
enum { Q_EVENT = 0, Q_OCCLUSION, Q_TIMESTAMP, Q_TIMESTAMP_DISJOINT, Q_PIPELINE_STATISTICS, Q_OCCLUSION_PREDICATE };
static uint32_t query_size(uint32_t type) {
    static const uint32_t size[] = { 4, 8, 8, 16, 88, 4, 16, 4 };
    return type < 8 ? size[type] : type < 16 ? (type & 1 ? 4 : 16) : 0;
}
static void query_free(com_head *h) { query_t *q = (query_t *)h; d3d11d_query_free(q->q); free(q); }
static void make_query(int kind) {             /* (this, desc, &query) */
    if (!A32(1)) RET(E_INVALIDARG_, 3);
    uint32_t type = MEM32(A32(1));
    if (kind == K_PREDICATE && type != Q_OCCLUSION_PREDICATE && type != 7) RET(E_INVALIDARG_, 3);
    if (!query_size(type)) RET(E_INVALIDARG_, 3);
    if (!A32(2)) RET(S_FALSE_, 3);
    query_t *q = calloc(1, sizeof *q);
    q->type = type, q->misc = MEM32(A32(1) + 4);
    if (type == Q_OCCLUSION || type == Q_OCCLUSION_PREDICATE) q->q = d3d11d_query_new();
    q->h.free = query_free;
    if (!com_new(g_vt_query[kind == K_PREDICATE], &q->h, kind)) { free(q); RET(E_OUTOFMEMORY_, 3); }
    MEM32(A32(2)) = q->h.self;
    RET(S_OK_, 3);
}
static void dv_CreateQuery(void) { make_query(K_QUERY); }
static void dv_CreatePredicate(void) { make_query(K_PREDICATE); }
static void q_GetDataSize(void) {
    query_t *q = (query_t *)com_of(A32(0), KM(K_QUERY) | KM(K_PREDICATE));
    RET(q ? query_size(q->type) : 0, 1);
}
static void q_GetDesc(void) {                  /* (this, &desc) */
    query_t *q = (query_t *)com_of(A32(0), KM(K_QUERY) | KM(K_PREDICATE));
    if (q && A32(1)) MEM32(A32(1)) = q->type, MEM32(A32(1) + 4) = q->misc;
    RET(0, 2);
}

/* ---- the device's other questions ---------------------------------------------------- */
/* What a format can be used for: D3D11_FORMAT_SUPPORT bits. */
static uint32_t format_support(uint32_t dxgi) {
    const d3d11_fmt *f = d3d11_format(dxgi);
    const gfx_caps *c = d3d11d_caps();
    if (!f || !c) return 0;
    uint32_t s = 0x1 | 0x20000;                                   /* BUFFER, CPU_LOCKABLE */
    if (f->vf) s |= 0x2;                                          /* IA_VERTEX_BUFFER */
    if (f->index) s |= 0x4;
    if (f->tex && (c->sampled >> f->tex & 1)) {
        s |= 0x10 | 0x20 | 0x40 | 0x80 | 0x100 | 0x200 | 0x1000 | 0x800000;    /* 1D-3D, cube, load, sample, mip, gather */
        if (gfx_format_integer((gfx_format)f->tex)) s &= ~(0x200u | 0x800000u);
    }
    if (f->tex && (c->target >> f->tex & 1)) {
        s |= 0x4000 | 0x80000 | 0x2000;                           /* RENDER_TARGET, DISPLAY, MIP_AUTOGEN */
        if (!gfx_format_integer((gfx_format)f->tex)) s |= 0x8000;     /* BLENDABLE */
        if (c->storage) s |= 0x2000000;                            /* TYPED_UNORDERED_ACCESS_VIEW */
    }
    if (f->depth) s |= 0x10000 | 0x20 | 0x400 | 0x100;            /* DEPTH_STENCIL, 2D, compared, load */
    if (f->flags & D3D11F_TYPELESS) s |= 0x100000;                /* CAST_WITHIN_BIT_LAYOUT */
    return s;
}
static void dv_CheckFormatSupport(void) {      /* (this, format, &support) */
    uint32_t s = format_support(A32(1));
    if (A32(2)) MEM32(A32(2)) = s;
    RET(s ? S_OK_ : E_FAIL__, 3);
}
static void dv_CheckMultisampleQualityLevels(void) {           /* (this, format, samples, &levels): one sample only */
    if (A32(3)) MEM32(A32(3)) = A32(2) == 1 && format_support(A32(1)) ? 1 : 0;
    RET(S_OK_, 4);
}
static void dv_CheckCounterInfo(void) { if (A32(1)) memset(hle_ptr(A32(1)), 0, 12); RET(0, 2); }
static void dv_CheckFeatureSupport(void) {     /* (this, feature, data, size) */
    uint32_t f = A32(1), d = A32(2), n = A32(3);
    if (!d) RET(E_INVALIDARG_, 4);
    switch (f) {
    case 0:                                    /* THREADING: creates from any thread, no command lists of the driver's */
        if (n != 8) RET(E_INVALIDARG_, 4);
        MEM32(d) = 1, MEM32(d + 4) = 0;
        break;
    case 2:                                    /* FORMAT_SUPPORT */
        if (n != 8) RET(E_INVALIDARG_, 4);
        MEM32(d + 4) = format_support(MEM32(d));
        break;
    case 3:                                    /* FORMAT_SUPPORT2 */
        if (n != 8) RET(E_INVALIDARG_, 4);
        MEM32(d + 4) = 0;
        break;
    case 7: case 9:                            /* D3D9_OPTIONS (non-power-of-two), D3D9_SHADOW_SUPPORT */
        if (n < 4) RET(E_INVALIDARG_, 4);
        MEM32(d) = 1;
        break;
    case 1: case 4: case 5: case 6: case 8: case 10: case 11: case 12: case 13: case 14: case 15:
        memset(hle_ptr(d), 0, n);              /* doubles, compute on 10.x, 11.1's options, ...: no */
        break;
    default: RET(E_INVALIDARG_, 4);
    }
    RET(S_OK_, 4);
}
static void dv_GetFeatureLevel(void) { RET(g_level, 1); }
static void dv_GetCreationFlags(void) { RET(g_flags, 1); }
static void dv_GetDeviceRemovedReason(void) { RET(S_OK_, 1); }
static void dv_GetImmediateContext(void) { com_out(A32(1), g_ctx); RET(0, 2); }
static void dv_SetExceptionMode(void) { RET(S_OK_, 2); }
static void dv_GetExceptionMode(void) { RET(0, 1); }
static void dv_Release(void) { RET(COM_COUNT(A32(0)) > 1 ? --COM_COUNT(A32(0)) : 0, 1); }   /* the one device lives on */
static void dv_QueryInterface(void) {          /* (this, iid, &out): the device, or its DXGI face */
    uint32_t iid = A32(1), out = A32(2);
    if (!out) RET(E_POINTER_, 3);
    if (com_is(iid, iid_IUnknown) || com_is(iid, iid_ID3D11Device)) { com_out(out, g_dev); RET(S_OK_, 3); }
    if (com_is(iid, iid_IDXGIDevice) || com_is(iid, iid_IDXGIDevice1) || com_is(iid, iid_IDXGIObject)) {
        com_out(out, d3d11_dxgi_device());
        RET(S_OK_, 3);
    }
    MEM32(out) = 0;
    RET(E_NOINTERFACE__, 3);
}

/* ---- QueryInterface of everything else: its own interface and its bases ---------------- */
static void any_QueryInterface(void) {         /* (this, iid, &out) */
    uint32_t self = A32(0), iid = A32(1), out = A32(2);
    com_head *h = COM_HOST(self);
    if (!out) RET(E_POINTER_, 3);
    const uint8_t *own = NULL, *base = NULL;
    switch (h ? h->kind : 0) {
    case K_CONTEXT: case K_DEFCTX: own = iid_ID3D11DeviceContext; break;
    case K_CMDLIST: own = iid_ID3D11CommandList; break;
    case K_BUFFER: own = iid_ID3D11Buffer, base = iid_ID3D11Resource; break;
    case K_TEX1D: own = iid_ID3D11Texture1D, base = iid_ID3D11Resource; break;
    case K_TEX2D: own = iid_ID3D11Texture2D, base = iid_ID3D11Resource; break;
    case K_TEX3D: own = iid_ID3D11Texture3D, base = iid_ID3D11Resource; break;
    case K_SRV: own = iid_ID3D11ShaderResourceView, base = iid_ID3D11View; break;
    case K_RTV: own = iid_ID3D11RenderTargetView, base = iid_ID3D11View; break;
    case K_DSV: own = iid_ID3D11DepthStencilView, base = iid_ID3D11View; break;
    case K_UAV: own = iid_ID3D11UnorderedAccessView, base = iid_ID3D11View; break;
    case K_VS: own = iid_ID3D11VertexShader; break;
    case K_PS: own = iid_ID3D11PixelShader; break;
    case K_GS: own = iid_ID3D11GeometryShader; break;
    case K_HS: own = iid_ID3D11HullShader; break;
    case K_DS: own = iid_ID3D11DomainShader; break;
    case K_CS: own = iid_ID3D11ComputeShader; break;
    case K_IL: own = iid_ID3D11InputLayout; break;
    case K_BLEND: own = iid_ID3D11BlendState; break;
    case K_DEPTH: own = iid_ID3D11DepthStencilState; break;
    case K_RASTER: own = iid_ID3D11RasterizerState; break;
    case K_SAMPLER: own = iid_ID3D11SamplerState; break;
    case K_QUERY: own = iid_ID3D11Query, base = iid_ID3D11Asynchronous; break;
    case K_PREDICATE: own = iid_ID3D11Predicate, base = iid_ID3D11Query; break;
    }
    if (com_is(iid, iid_IUnknown) || com_is(iid, iid_ID3D11DeviceChild) || (own && com_is(iid, own)) || (base && com_is(iid, base)) ||
        (h && h->kind == K_PREDICATE && com_is(iid, iid_ID3D11Asynchronous))) {
        com_out(out, self);
        RET(S_OK_, 3);
    }
    MEM32(out) = 0;
    RET(E_NOINTERFACE__, 3);
}

/* ---- the immediate context: what is bound ---------------------------------------------- */
#define STAGE_SETTERS(P, S)                                                                                        \
    static void cx_##P##SetConstantBuffers(void) {      /* (this, first, count, buffers) */                          \
        for (uint32_t i = 0; i < A32(2) && A32(1) + i < 14; i++) {                                                  \
            g_bound.cb[S][A32(1) + i].b = A32(3) ? R(MEM32(A32(3) + 4 * i)) : NULL;                                     \
            g_bound.cb[S][A32(1) + i].first = g_bound.cb[S][A32(1) + i].count = 0;                                         \
        }                                                                                                          \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##SetShaderResources(void) {                                                                 \
        for (uint32_t i = 0; i < A32(2) && A32(1) + i < 128; i++)                                                  \
            g_bound.srv[S][A32(1) + i] = A32(3) ? V(MEM32(A32(3) + 4 * i), K_SRV) : NULL;                              \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##SetSamplers(void) {                                                                        \
        for (uint32_t i = 0; i < A32(2) && A32(1) + i < 16; i++) {                                                 \
            state_t *s = A32(3) ? (state_t *)com_of(MEM32(A32(3) + 4 * i), KM(K_SAMPLER)) : NULL;                     \
            g_bound.smp[S][A32(1) + i] = s ? &s->u.s : NULL;                                                          \
        }                                                                                                          \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##SetShader(void) {               /* (this, shader, class instances, count) */                 \
        shader_t *s = (shader_t *)com_of(A32(1), K_SHADERS);                                                       \
        g_bound.sh[S] = s && s->s.stage == S ? &s->s : NULL;                                                          \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##GetConstantBuffers(void) {                                                                 \
        for (uint32_t i = 0; i < A32(2); i++)                                                                      \
            if (A32(3)) com_out(A32(3) + 4 * i, A32(1) + i < 14 ? self_res(g_bound.cb[S][A32(1) + i].b) : 0);         \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##GetShaderResources(void) {                                                                 \
        for (uint32_t i = 0; i < A32(2); i++)                                                                      \
            if (A32(3)) com_out(A32(3) + 4 * i, A32(1) + i < 128 ? self_view(g_bound.srv[S][A32(1) + i]) : 0);        \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##GetSamplers(void) {                                                                        \
        for (uint32_t i = 0; i < A32(2); i++) {                                                                    \
            const d3d11_sampler *s = A32(1) + i < 16 ? g_bound.smp[S][A32(1) + i] : NULL;                             \
            if (A32(3)) com_out(A32(3) + 4 * i, s ? HOST_OF(state_t, s, u.s)->h.self : 0);                          \
        }                                                                                                          \
        RET(0, 4);                                                                                                 \
    }                                                                                                              \
    static void cx_##P##GetShader(void) {               /* (this, &shader, class instances, &count) */               \
        com_out(A32(1), g_bound.sh[S] ? HOST_OF(shader_t, g_bound.sh[S], s)->h.self : 0);                                \
        if (A32(3)) MEM32(A32(3)) = 0;                                                                             \
        RET(0, 4);                                                                                                 \
    }
STAGE_SETTERS(VS, D3D11S_VS)
STAGE_SETTERS(PS, D3D11S_PS)
STAGE_SETTERS(GS, D3D11S_GS)
STAGE_SETTERS(HS, D3D11S_HS)
STAGE_SETTERS(DS, D3D11S_DS)
STAGE_SETTERS(CS, D3D11S_CS)

static void cx_IASetInputLayout(void) {
    il_t *l = (il_t *)com_of(A32(1), KM(K_IL));
    g_bound.il = l ? &l->il : NULL;
    RET(0, 2);
}
static void cx_IASetVertexBuffers(void) {      /* (this, first, count, buffers, strides, offsets) */
    for (uint32_t i = 0; i < A32(2) && A32(1) + i < 32; i++) {
        uint32_t s = A32(1) + i;
        g_bound.vb[s].b = A32(3) ? R(MEM32(A32(3) + 4 * i)) : NULL;
        g_bound.vb[s].stride = A32(4) ? MEM32(A32(4) + 4 * i) : 0, g_bound.vb[s].offset = A32(5) ? MEM32(A32(5) + 4 * i) : 0;
    }
    RET(0, 6);
}
static void cx_IASetIndexBuffer(void) { g_bound.ib = R(A32(1)), g_bound.ib_fmt = A32(2), g_bound.ib_offset = A32(3); RET(0, 4); }
static void cx_IASetPrimitiveTopology(void) { g_bound.topology = (int)A32(1); RET(0, 2); }
static void cx_IAGetInputLayout(void) { com_out(A32(1), g_bound.il ? HOST_OF(il_t, g_bound.il, il)->h.self : 0); RET(0, 2); }
static void cx_IAGetVertexBuffers(void) {
    for (uint32_t i = 0; i < A32(2); i++) {
        uint32_t s = A32(1) + i;
        if (A32(3)) com_out(A32(3) + 4 * i, s < 32 ? self_res(g_bound.vb[s].b) : 0);
        if (A32(4)) MEM32(A32(4) + 4 * i) = s < 32 ? g_bound.vb[s].stride : 0;
        if (A32(5)) MEM32(A32(5) + 4 * i) = s < 32 ? g_bound.vb[s].offset : 0;
    }
    RET(0, 6);
}
static void cx_IAGetIndexBuffer(void) {
    com_out(A32(1), self_res(g_bound.ib));
    if (A32(2)) MEM32(A32(2)) = g_bound.ib_fmt;
    if (A32(3)) MEM32(A32(3)) = g_bound.ib_offset;
    RET(0, 4);
}
static void cx_IAGetPrimitiveTopology(void) { if (A32(1)) MEM32(A32(1)) = (uint32_t)g_bound.topology; RET(0, 2); }

static void set_targets(uint32_t n, uint32_t rtvs, uint32_t dsv) {
    memset(g_bound.rtv, 0, sizeof g_bound.rtv);
    g_bound.nrtv = 0;
    for (uint32_t i = 0; i < n && i < 8; i++)
        if ((g_bound.rtv[i] = rtvs ? V(MEM32(rtvs + 4 * i), K_RTV) : NULL)) g_bound.nrtv = (int)i + 1;
    g_bound.dsv = V(dsv, K_DSV);
}
static void cx_OMSetRenderTargets(void) { set_targets(A32(1), A32(2), A32(3)); RET(0, 4); }
/* (this, rtv count, rtvs, dsv, first UAV slot, UAV count, uavs, initial counts) */
static void cx_OMSetRenderTargetsAndUnorderedAccessViews(void) {
    if (A32(1) != 0xFFFFFFFFu) set_targets(A32(1), A32(2), A32(3));
    if (A32(5) != 0xFFFFFFFFu) {
        memset(g_bound.uav, 0, sizeof g_bound.uav);
        for (uint32_t i = 0; i < A32(5) && A32(4) + i < 8; i++) g_bound.uav[A32(4) + i] = A32(6) ? V(MEM32(A32(6) + 4 * i), K_UAV) : NULL;
    }
    RET(0, 8);
}
static void cx_OMSetBlendState(void) {         /* (this, state, factor[4], sample mask) */
    state_t *s = (state_t *)com_of(A32(1), KM(K_BLEND));
    g_bound.bs = s ? &s->u.b : NULL;
    if (A32(2)) memcpy(g_bound.blend_factor, hle_ptr(A32(2)), 16);
    else g_bound.blend_factor[0] = g_bound.blend_factor[1] = g_bound.blend_factor[2] = g_bound.blend_factor[3] = 1.0f;
    g_bound.sample_mask = A32(3);
    RET(0, 4);
}
static void cx_OMSetDepthStencilState(void) {
    state_t *s = (state_t *)com_of(A32(1), KM(K_DEPTH));
    g_bound.ds = s ? &s->u.z : NULL, g_bound.stencil_ref = A32(2);
    RET(0, 3);
}
static void cx_OMGetRenderTargets(void) {      /* (this, count, &rtvs, &dsv) */
    for (uint32_t i = 0; i < A32(1); i++) if (A32(2)) com_out(A32(2) + 4 * i, i < 8 ? self_view(g_bound.rtv[i]) : 0);
    com_out(A32(3), self_view(g_bound.dsv));
    RET(0, 4);
}
static void cx_OMGetRenderTargetsAndUnorderedAccessViews(void) {
    for (uint32_t i = 0; i < A32(1); i++) if (A32(2)) com_out(A32(2) + 4 * i, i < 8 ? self_view(g_bound.rtv[i]) : 0);
    com_out(A32(3), self_view(g_bound.dsv));
    for (uint32_t i = 0; i < A32(5); i++) if (A32(6)) com_out(A32(6) + 4 * i, A32(4) + i < 8 ? self_view(g_bound.uav[A32(4) + i]) : 0);
    RET(0, 7);
}
static void cx_OMGetBlendState(void) {
    com_out(A32(1), g_bound.bs ? HOST_OF(state_t, g_bound.bs, u.b)->h.self : 0);
    if (A32(2)) memcpy(hle_ptr(A32(2)), g_bound.blend_factor, 16);
    if (A32(3)) MEM32(A32(3)) = g_bound.sample_mask;
    RET(0, 4);
}
static void cx_OMGetDepthStencilState(void) {
    com_out(A32(1), g_bound.ds ? HOST_OF(state_t, g_bound.ds, u.z)->h.self : 0);
    if (A32(2)) MEM32(A32(2)) = g_bound.stencil_ref;
    RET(0, 3);
}
static void cx_CSSetUnorderedAccessViews(void) {           /* (this, first, count, uavs, initial counts) */
    for (uint32_t i = 0; i < A32(2) && A32(1) + i < 8; i++) g_bound.cs_uav[A32(1) + i] = A32(3) ? V(MEM32(A32(3) + 4 * i), K_UAV) : NULL;
    RET(0, 5);
}
static void cx_CSGetUnorderedAccessViews(void) {
    for (uint32_t i = 0; i < A32(2); i++) if (A32(3)) com_out(A32(3) + 4 * i, A32(1) + i < 8 ? self_view(g_bound.cs_uav[A32(1) + i]) : 0);
    RET(0, 4);
}
static void cx_RSSetState(void) {
    state_t *s = (state_t *)com_of(A32(1), KM(K_RASTER));
    g_bound.rs = s ? &s->u.r : NULL;
    RET(0, 2);
}
static void cx_RSSetViewports(void) {          /* (this, count, viewports) */
    g_bound.nvp = (int)(A32(1) < 16 ? A32(1) : 16);
    if (A32(2)) memcpy(g_bound.vp, hle_ptr(A32(2)), (size_t)g_bound.nvp * 24);
    RET(0, 3);
}
static void cx_RSSetScissorRects(void) {
    g_bound.nsc = (int)(A32(1) < 16 ? A32(1) : 16);
    if (A32(2)) memcpy(g_bound.sc, hle_ptr(A32(2)), (size_t)g_bound.nsc * 16);
    RET(0, 3);
}
static void cx_RSGetState(void) { com_out(A32(1), g_bound.rs ? HOST_OF(state_t, g_bound.rs, u.r)->h.self : 0); RET(0, 2); }
static void cx_RSGetViewports(void) {          /* (this, &count, viewports) */
    if (A32(1)) {
        if (A32(2)) memcpy(hle_ptr(A32(2)), g_bound.vp, (size_t)(MEM32(A32(1)) < (uint32_t)g_bound.nvp ? MEM32(A32(1)) : (uint32_t)g_bound.nvp) * 24);
        MEM32(A32(1)) = (uint32_t)g_bound.nvp;
    }
    RET(0, 3);
}
static void cx_RSGetScissorRects(void) {
    if (A32(1)) {
        if (A32(2)) memcpy(hle_ptr(A32(2)), g_bound.sc, (size_t)(MEM32(A32(1)) < (uint32_t)g_bound.nsc ? MEM32(A32(1)) : (uint32_t)g_bound.nsc) * 16);
        MEM32(A32(1)) = (uint32_t)g_bound.nsc;
    }
    RET(0, 3);
}
static void cx_ClearState(void) {
    memset(&g_bound, 0, sizeof g_bound);
    g_bound.blend_factor[0] = g_bound.blend_factor[1] = g_bound.blend_factor[2] = g_bound.blend_factor[3] = 1.0f;
    g_bound.sample_mask = 0xFFFFFFFFu;
    RET(0, 1);
}
static void cx_SetPredication(void) { RET(0, 3); }        /* (drawn whatever the predicate says) */
static void cx_GetPredication(void) { if (A32(1)) MEM32(A32(1)) = 0; if (A32(2)) MEM32(A32(2)) = 0; RET(0, 3); }
static void cx_SOSetTargets(void) {            /* (this, count, buffers, offsets) */
    for (uint32_t i = 0; i < A32(1); i++)
        if (A32(2) && MEM32(A32(2) + 4 * i)) { say_not_done(); break; }
    RET(0, 4);
}
static void cx_SOGetTargets(void) { for (uint32_t i = 0; i < A32(1); i++) if (A32(2)) MEM32(A32(2) + 4 * i) = 0; RET(0, 3); }
static void cx_Flush(void) { RET(0, 1); }
static void cx_GetType(void) { RET(0, 1); }                /* D3D11_DEVICE_CONTEXT_IMMEDIATE */
static void cx_GetContextFlags(void) { RET(0, 1); }
static void cx_GetDevice(void) { com_out(A32(1), g_dev); RET(0, 2); }

/* ---- draws ---------------------------------------------------------------------- */
static void draw(int indexed, uint32_t count, uint32_t instances, uint32_t first, int32_t base, uint32_t first_instance) {
    d3d11_call c = { indexed, count, instances, first, base, first_instance };
    d3d11d_draw(&g_bound, &c);
}
static void cx_Draw(void) { draw(0, A32(1), 0, A32(2), 0, 0); RET(0, 3); }
static void cx_DrawIndexed(void) { draw(1, A32(1), 0, A32(2), (int32_t)A32(3), 0); RET(0, 4); }
static void cx_DrawInstanced(void) { draw(0, A32(1), A32(2), A32(3), 0, A32(4)); RET(0, 5); }
static void cx_DrawIndexedInstanced(void) { draw(1, A32(1), A32(2), A32(3), (int32_t)A32(4), A32(5)); RET(0, 6); }
/* Indirect draws: their arguments from the CPU's copy of the buffer (what a shader wrote there is not read). */
static const uint8_t *indirect(uint32_t buf, uint32_t off, uint32_t size) {
    d3d11_resource *r = R(buf);
    if (!r || !r->mem || off + size > r->size) { say_not_done(); return NULL; }
    return r->mem + off;
}
static void cx_DrawInstancedIndirect(void) {
    const uint32_t *a = (const uint32_t *)(const void *)indirect(A32(1), A32(2), 16);
    if (a) draw(0, a[0], a[1], a[2], 0, a[3]);
    RET(0, 3);
}
static void cx_DrawIndexedInstancedIndirect(void) {
    const uint32_t *a = (const uint32_t *)(const void *)indirect(A32(1), A32(2), 20);
    if (a) draw(1, a[0], a[1], a[2], (int32_t)a[3], a[4]);
    RET(0, 3);
}
static void cx_Dispatch(void) { d3d11d_dispatch(&g_bound, A32(1), A32(2), A32(3)); RET(0, 4); }
static void cx_DispatchIndirect(void) {
    const uint32_t *a = (const uint32_t *)(const void *)indirect(A32(1), A32(2), 12);
    if (a) d3d11d_dispatch(&g_bound, a[0], a[1], a[2]);
    RET(0, 3);
}

/* ---- maps, updates, copies, clears ------------------------------------------------------ */
static void cx_Map(void) {                     /* (this, resource, sub, type, flags, &mapped) */
    res_t *r = res_of(A32(1));
    uint32_t m = A32(5);
    if (m) memset(hle_ptr(m), 0, 12);
    if (!r || !r->r.mem || !m) RET(E_INVALIDARG_, 6);
    uint32_t row = r->r.size, slice = r->r.size, off = 0;
    if (r->r.dim != D3D11_DIM_BUFFER) {
        if (A32(2) >= subresources(&r->r)) RET(E_INVALIDARG_, 6);
        off = sub_layout(&r->r, A32(2), &row, &slice);
    }
    MEM32(m) = hle_va(r->r.mem + off), MEM32(m + 4) = row, MEM32(m + 8) = slice;
    r->mapped |= 1u << (A32(2) & 31);
    RET(S_OK_, 6);
}
static void cx_Unmap(void) {                   /* (this, resource, sub) */
    res_t *r = res_of(A32(1));
    if (r && r->r.mem && (r->mapped >> (A32(2) & 31) & 1)) {
        r->mapped &= ~(1u << (A32(2) & 31));
        if (r->r.dim == D3D11_DIM_BUFFER) d3d11d_buffer_mapped(&r->r);
        else if (r->r.usage == D3D11_USAGE_DYNAMIC_) {
            uint32_t row, slice, off = sub_layout(&r->r, A32(2), &row, &slice);
            d3d11d_texture_write(&r->r, A32(2), NULL, r->r.mem + off, row, slice);
        }
    }
    RET(0, 3);
}
static void cx_UpdateSubresource(void) {       /* (this, resource, sub, box, data, row pitch, depth pitch) */
    res_t *r = res_of(A32(1));
    if (!r || !A32(4)) RET(0, 7);
    const uint32_t *box = A32(3) ? (const uint32_t *)hle_ptr(A32(3)) : NULL;
    if (r->r.dim == D3D11_DIM_BUFFER) {
        uint32_t a = box ? box[0] : 0, b = box ? box[3] : r->r.size;
        if (b > a) d3d11d_buffer_write(&r->r, a, b - a, hle_ptr(A32(4)));
    } else d3d11d_texture_write(&r->r, A32(2), box, hle_ptr(A32(4)), A32(5), A32(6));
    RET(0, 7);
}
/* One subresource's copy, whichever of them the CPU or the GPU has. */
static void copy_sub(res_t *to, uint32_t tsub, uint32_t x, uint32_t y, uint32_t z, res_t *from, uint32_t fsub, const uint32_t *box) {
    if (to->r.dim == D3D11_DIM_BUFFER || from->r.dim == D3D11_DIM_BUFFER) { d3d11d_copy(&to->r, 0, x, 0, 0, &from->r, 0, box); return; }
    if (to->r.tex && from->r.tex) { d3d11d_copy(&to->r, tsub, x, y, z, &from->r, fsub, box); return; }
    if (to->r.tex && from->r.mem) {            /* staging to the GPU: as an update */
        uint32_t row, slice, off = sub_layout(&from->r, fsub, &row, &slice);
        if (box || x || y || z) { say_not_done(); return; }
        d3d11d_texture_write(&to->r, tsub, NULL, from->r.mem + off, row, slice);
        return;
    }
    if (to->r.mem && from->r.mem) {            /* staging to staging: the CPU's copies */
        uint32_t tr, ts, fr, fs, toff = sub_layout(&to->r, tsub, &tr, &ts), foff = sub_layout(&from->r, fsub, &fr, &fs);
        if (!box && !x && !y && !z && tr == fr && ts == fs) memcpy(to->r.mem + toff, from->r.mem + foff, fs);
        else say_not_done();
        return;
    }
    if (to->r.mem && from->r.tex) {            /* the GPU's to staging: read back, waiting for it */
        uint32_t row, slice, off = sub_layout(&to->r, tsub, &row, &slice);
        const d3d11_fmt *f = d3d11_format(to->r.fmt);
        uint32_t block = f ? f->block : 1, bytes = f ? f->bytes : 4;
        off += z * slice + y / block * row + x / block * bytes;
        d3d11d_texture_read(&from->r, fsub, box, to->r.mem + off, row, slice);
        return;
    }
}
static void cx_CopyResource(void) {            /* (this, to, from) */
    res_t *to = res_of(A32(1)), *from = res_of(A32(2));
    if (!to || !from || to == from) RET(0, 3);
    uint32_t n = subresources(&from->r);
    if (n > subresources(&to->r)) n = subresources(&to->r);
    for (uint32_t s = 0; s < n; s++) copy_sub(to, s, 0, 0, 0, from, s, NULL);
    RET(0, 3);
}
static void cx_CopySubresourceRegion(void) {   /* (this, to, sub, x, y, z, from, sub, box) */
    res_t *to = res_of(A32(1)), *from = res_of(A32(6));
    if (to && from) copy_sub(to, A32(2), A32(3), A32(4), A32(5), from, A32(7), A32(8) ? (const uint32_t *)hle_ptr(A32(8)) : NULL);
    RET(0, 9);
}
static void cx_ResolveSubresource(void) {      /* (this, to, sub, from, sub, format): one sample: a copy */
    res_t *to = res_of(A32(1)), *from = res_of(A32(3));
    if (to && from) copy_sub(to, A32(2), 0, 0, 0, from, A32(4), NULL);
    RET(0, 6);
}
static void cx_ClearRenderTargetView(void) {   /* (this, rtv, colour[4]) */
    d3d11_view *v = V(A32(1), K_RTV);
    if (v && A32(2)) d3d11d_clear_rtv(v, (const float *)hle_ptr(A32(2)));
    RET(0, 3);
}
static void cx_ClearDepthStencilView(void) {   /* (this, dsv, flags, depth, stencil) */
    d3d11_view *v = V(A32(1), K_DSV);
    uint32_t zb = A32(3);
    float z;
    memcpy(&z, &zb, 4);
    if (v) d3d11d_clear_dsv(v, A32(2), z, (uint8_t)A32(4));
    RET(0, 5);
}
/* (this, view, values[4]): UINTs, or FLOATs whose bits a float format takes as they are */
static void cx_ClearUnorderedAccessViewUint(void) {
    d3d11_view *v = V(A32(1), K_UAV);
    if (v && A32(2)) d3d11d_clear_uav(v, (const uint32_t *)hle_ptr(A32(2)));
    RET(0, 3);
}
static void cx_ClearUnorderedAccessViewFloat(void) {
    d3d11_view *v = V(A32(1), K_UAV);
    if (v && A32(2)) {
        uint32_t bits[4];
        memcpy(bits, hle_ptr(A32(2)), 16);
        const d3d11_fmt *f = d3d11_format(v->fmt ? v->fmt : v->res->fmt);
        if (f && f->tex && gfx_format_integer((gfx_format)f->tex))     /* an integer format: the floats as integers */
            for (int i = 0; i < 4; i++) { float x; memcpy(&x, &bits[i], 4); bits[i] = (uint32_t)(int32_t)x; }
        d3d11d_clear_uav(v, bits);
    }
    RET(0, 3);
}
static void cx_GenerateMips(void) {          /* (this, view) */
    d3d11_view *v = V(A32(1), K_SRV);
    if (v) d3d11d_generate_mips(v->res);
    RET(0, 2);
}
static void cx_SetResourceMinLOD(void) { RET(0, 3); }
static void cx_GetResourceMinLOD(void) { RET(0, 2); }

/* ---- queries ---- */
static void cx_Begin(void) {
    query_t *q = (query_t *)com_of(A32(1), KM(K_QUERY) | KM(K_PREDICATE));
    if (q && q->q) d3d11d_query_begin(q->q);
    if (q) q->begun = 1;
    RET(0, 2);
}
static void cx_End(void) {
    query_t *q = (query_t *)com_of(A32(1), KM(K_QUERY) | KM(K_PREDICATE));
    if (q && q->q && q->begun) d3d11d_query_end(q->q);
    if (q) q->begun = 0, q->t0 = hle_mono_ns();
    RET(0, 2);
}
static void cx_GetData(void) {                 /* (this, query, data, size, flags) */
    query_t *q = (query_t *)com_of(A32(1), KM(K_QUERY) | KM(K_PREDICATE));
    uint32_t d = A32(2), n = A32(3);
    if (!q) RET(E_INVALIDARG_, 5);
    if (d && n < query_size(q->type)) RET(E_INVALIDARG_, 5);
    uint8_t out[88];
    memset(out, 0, sizeof out);
    switch (q->type) {
    case Q_EVENT: case Q_OCCLUSION_PREDICATE: case 7: {
        uint32_t yes = 1;
        if (q->type == Q_OCCLUSION_PREDICATE && q->q) {
            uint64_t s;
            if (!d3d11d_query_result(q->q, &s, !(A32(4) & 1))) RET(S_FALSE_, 5);
            yes = s != 0;
        } else if (q->type == 7) yes = 0;
        memcpy(out, &yes, 4);
        break;
    }
    case Q_OCCLUSION: {
        uint64_t s = 1u << 20;
        if (q->q && !d3d11d_query_result(q->q, &s, !(A32(4) & 1))) RET(S_FALSE_, 5);    /* D3D11_ASYNC_GETDATA_DONOTFLUSH */
        memcpy(out, &s, 8);
        break;
    }
    case Q_TIMESTAMP: { uint64_t t = q->t0; memcpy(out, &t, 8); break; }
    case Q_TIMESTAMP_DISJOINT: { uint64_t f = 1000000000ull; memcpy(out, &f, 8); break; }   /* ns, not disjoint */
    default: break;                            /* statistics: none */
    }
    if (d) memcpy(hle_ptr(d), out, query_size(q->type));
    RET(S_OK_, 5);
}

/* ---- making it all ---------------------------------------------------------------- */
#define RES_METHODS(getdesc) \
    { "QueryInterface", any_QueryInterface }, { "AddRef", com_AddRef }, { "Release", com_Release }, \
    { "GetDevice", r_GetDevice }, { "GetPrivateData", com_GetPrivateData }, { "SetPrivateData", com_SetPrivateData }, \
    { "SetPrivateDataInterface", com_SetPrivateDataInterface }, { "GetType", r_GetType }, \
    { "SetEvictionPriority", r_SetEvictionPriority }, { "GetEvictionPriority", r_GetEvictionPriority }, { "GetDesc", getdesc }
#define CHILD_METHODS \
    { "QueryInterface", any_QueryInterface }, { "AddRef", com_AddRef }, { "Release", com_Release }, \
    { "GetDevice", r_GetDevice }, { "GetPrivateData", com_GetPrivateData }, { "SetPrivateData", com_SetPrivateData }, \
    { "SetPrivateDataInterface", com_SetPrivateDataInterface }
/* ---- the immediate context's methods (deferred contexts replay through them) ---- */
#define STAGE_METHODS(P) { #P "SetConstantBuffers", cx_##P##SetConstantBuffers }, { #P "SetShaderResources", cx_##P##SetShaderResources }, \
        { #P "SetSamplers", cx_##P##SetSamplers }, { #P "SetShader", cx_##P##SetShader }, \
        { #P "GetConstantBuffers", cx_##P##GetConstantBuffers }, { #P "GetShaderResources", cx_##P##GetShaderResources }, \
        { #P "GetSamplers", cx_##P##GetSamplers }, { #P "GetShader", cx_##P##GetShader }
static void cx_ExecuteCommandList(void);
static const com_method g_ctx_methods[] = {
        { "QueryInterface", any_QueryInterface }, { "AddRef", com_AddRef }, { "Release", dv_Release },
        { "GetDevice", cx_GetDevice }, { "GetPrivateData", com_GetPrivateData }, { "SetPrivateData", com_SetPrivateData },
        { "SetPrivateDataInterface", com_SetPrivateDataInterface },
        STAGE_METHODS(VS), STAGE_METHODS(PS), STAGE_METHODS(GS), STAGE_METHODS(HS), STAGE_METHODS(DS), STAGE_METHODS(CS),
        { "DrawIndexed", cx_DrawIndexed }, { "Draw", cx_Draw }, { "Map", cx_Map }, { "Unmap", cx_Unmap },
        { "IASetInputLayout", cx_IASetInputLayout }, { "IASetVertexBuffers", cx_IASetVertexBuffers },
        { "IASetIndexBuffer", cx_IASetIndexBuffer }, { "DrawIndexedInstanced", cx_DrawIndexedInstanced },
        { "DrawInstanced", cx_DrawInstanced }, { "IASetPrimitiveTopology", cx_IASetPrimitiveTopology },
        { "Begin", cx_Begin }, { "End", cx_End }, { "GetData", cx_GetData }, { "SetPredication", cx_SetPredication },
        { "OMSetRenderTargets", cx_OMSetRenderTargets },
        { "OMSetRenderTargetsAndUnorderedAccessViews", cx_OMSetRenderTargetsAndUnorderedAccessViews },
        { "OMSetBlendState", cx_OMSetBlendState }, { "OMSetDepthStencilState", cx_OMSetDepthStencilState },
        { "SOSetTargets", cx_SOSetTargets }, { "DrawIndexedInstancedIndirect", cx_DrawIndexedInstancedIndirect },
        { "DrawInstancedIndirect", cx_DrawInstancedIndirect }, { "Dispatch", cx_Dispatch }, { "DispatchIndirect", cx_DispatchIndirect },
        { "RSSetState", cx_RSSetState }, { "RSSetViewports", cx_RSSetViewports }, { "RSSetScissorRects", cx_RSSetScissorRects },
        { "CopySubresourceRegion", cx_CopySubresourceRegion }, { "CopyResource", cx_CopyResource },
        { "UpdateSubresource", cx_UpdateSubresource }, { "ClearRenderTargetView", cx_ClearRenderTargetView },
        { "ClearDepthStencilView", cx_ClearDepthStencilView }, { "GenerateMips", cx_GenerateMips },
        { "ClearUnorderedAccessViewUint", cx_ClearUnorderedAccessViewUint },
        { "ClearUnorderedAccessViewFloat", cx_ClearUnorderedAccessViewFloat },
        { "SetResourceMinLOD", cx_SetResourceMinLOD }, { "GetResourceMinLOD", cx_GetResourceMinLOD },
        { "ResolveSubresource", cx_ResolveSubresource }, { "CSSetUnorderedAccessViews", cx_CSSetUnorderedAccessViews },
        { "CSGetUnorderedAccessViews", cx_CSGetUnorderedAccessViews },
        { "IAGetInputLayout", cx_IAGetInputLayout }, { "IAGetVertexBuffers", cx_IAGetVertexBuffers },
        { "IAGetIndexBuffer", cx_IAGetIndexBuffer }, { "IAGetPrimitiveTopology", cx_IAGetPrimitiveTopology },
        { "GetPredication", cx_GetPredication }, { "OMGetRenderTargets", cx_OMGetRenderTargets },
        { "OMGetRenderTargetsAndUnorderedAccessViews", cx_OMGetRenderTargetsAndUnorderedAccessViews },
        { "OMGetBlendState", cx_OMGetBlendState }, { "OMGetDepthStencilState", cx_OMGetDepthStencilState },
        { "SOGetTargets", cx_SOGetTargets }, { "RSGetState", cx_RSGetState }, { "RSGetViewports", cx_RSGetViewports },
        { "RSGetScissorRects", cx_RSGetScissorRects }, { "ClearState", cx_ClearState }, { "Flush", cx_Flush },
        { "ExecuteCommandList", cx_ExecuteCommandList },
        { "GetType", cx_GetType }, { "GetContextFlags", cx_GetContextFlags }, { NULL, NULL } };

/* ---- deferred contexts and command lists ---------------------------------------------
 * A deferred context's calls are recorded: a call's argument words, and the
 * arrays and structures they point to copied into guest memory the command
 * list owns. A call that sets state also runs against the deferred context's
 * own state (so its Get methods answer); draws, copies, clears and updates
 * are only recorded. ExecuteCommandList plays the calls back through the
 * immediate context's methods, on a stack of its own, from the state
 * ClearState leaves (and puts the immediate state back after, if asked). A
 * dynamic resource mapped on a deferred context gets memory of its own; at
 * Unmap its bytes are recorded and written into the resource at playback.
 * What a recorded call names is not freed while the list exists. */
enum { DC_STATE = 1, DC_ACTION, DC_GET, DC_WRITE };
typedef struct { uint16_t slot; uint8_t argc, kind; uint32_t a[12]; } dc_call;
typedef struct { uint8_t *p; uint32_t size; } dc_mem;
typedef struct { dc_call *calls; int ncalls, ccap; dc_mem *mem; int nmem, mcap; } dc_list;
typedef struct { com_head h; d3d11_state st; dc_list l; struct { uint32_t res, sub, va, size; } map[16]; int nmap; } defctx_t;
typedef struct { com_head h; dc_list l; } cmdlist_t;
static defctx_t *g_defctx[64];
static int g_ndefctx;
static cmdlist_t *g_cmdlist[1024];
static int g_ncmdlist;
static uint32_t g_vt_defctx, g_vt_cmdlist;
static recomp_func_t g_ctx_fn[VT_SLOTS(vt_ID3D11DeviceContext)];
typedef struct { int8_t arg, count; uint16_t size; } dc_copy;   /* count < 0: size bytes; else count arg's words of size */
typedef struct { const char *name; uint8_t kind; dc_copy copy[3]; } dc_rule;
static const dc_rule g_dc_rules[] = {
    { "IASetInputLayout", DC_STATE }, { "IASetVertexBuffers", DC_STATE, { { 3, 2, 4 }, { 4, 2, 4 }, { 5, 2, 4 } } },
    { "IASetIndexBuffer", DC_STATE }, { "IASetPrimitiveTopology", DC_STATE }, { "OMSetRenderTargets", DC_STATE, { { 2, 1, 4 } } },
    { "OMSetRenderTargetsAndUnorderedAccessViews", DC_STATE, { { 2, 1, 4 }, { 6, 5, 4 }, { 7, 5, 4 } } },
    { "OMSetBlendState", DC_STATE, { { 2, -1, 16 } } }, { "OMSetDepthStencilState", DC_STATE },
    { "SOSetTargets", DC_STATE, { { 2, 1, 4 }, { 3, 1, 4 } } }, { "RSSetState", DC_STATE },
    { "RSSetViewports", DC_STATE, { { 2, 1, 24 } } }, { "RSSetScissorRects", DC_STATE, { { 2, 1, 16 } } },
    { "CSSetUnorderedAccessViews", DC_STATE, { { 3, 2, 4 }, { 4, 2, 4 } } }, { "SetPredication", DC_STATE }, { "ClearState", DC_STATE },
    { "CopySubresourceRegion", DC_ACTION, { { 8, -1, 24 } } }, { "ClearRenderTargetView", DC_ACTION, { { 2, -1, 16 } } },
    { "ClearUnorderedAccessViewUint", DC_ACTION, { { 2, -1, 16 } } }, { "ClearUnorderedAccessViewFloat", DC_ACTION, { { 2, -1, 16 } } },
    { "UpdateSubresource", DC_ACTION, { { 3, -1, 24 } } },
};
static const dc_rule *dc_rule_of(const char *m, dc_rule *tmp) {
    for (size_t i = 0; i < sizeof g_dc_rules / sizeof g_dc_rules[0]; i++) if (!strcmp(g_dc_rules[i].name, m)) return &g_dc_rules[i];
    memset(tmp, 0, sizeof *tmp);
    size_t n = strlen(m);
    if (strstr(m, "SetConstantBuffers") || strstr(m, "SetShaderResources") || strstr(m, "SetSamplers"))
        tmp->kind = DC_STATE, tmp->copy[0] = (dc_copy){ 3, 2, 4 };
    else if (n > 9 && !strcmp(m + n - 9, "SetShader")) tmp->kind = DC_STATE, tmp->copy[0] = (dc_copy){ 2, 3, 4 };
    else if (strstr(m, "Get")) tmp->kind = DC_GET;
    else tmp->kind = DC_ACTION;
    return tmp;
}
static int vt_slot(const com_slot *t, int n, const char *m) {
    for (int i = 0; i < n; i++) if (!strcmp(t[i].name, m)) return i;
    return -1;
}
static uint32_t dc_keep(dc_list *l, const void *from, uint32_t size) {   /* guest memory of the list's own */
    if (!size || !from) return 0;
    if (size > (64u << 20)) size = 64u << 20;
    uint8_t *p = hle_heap_alloc(size, 0);
    if (!p) return 0;
    memcpy(p, from, size);
    if (l->nmem == l->mcap) l->mcap = l->mcap ? 2 * l->mcap : 64, l->mem = realloc(l->mem, (size_t)l->mcap * sizeof *l->mem);
    l->mem[l->nmem].p = p, l->mem[l->nmem++].size = size;
    return hle_va(p);
}
static dc_call *dc_add(dc_list *l) {
    if (l->ncalls == l->ccap) l->ccap = l->ccap ? 2 * l->ccap : 256, l->calls = realloc(l->calls, (size_t)l->ccap * sizeof *l->calls);
    dc_call *c = &l->calls[l->ncalls++];
    memset(c, 0, sizeof *c);
    return c;
}
static void dc_list_free(dc_list *l) {
    for (int i = 0; i < l->nmem; i++) hle_heap_free(l->mem[i].p);
    free(l->mem), free(l->calls);
    memset(l, 0, sizeof *l);
}
/* An UpdateSubresource's bytes: as many as its box (or subresource) reaches in the source's pitches. */
static uint32_t update_size(uint32_t res, uint32_t sub, uint32_t box, uint32_t row, uint32_t slice) {
    res_t *r = res_of(res);
    if (!r) return 0;
    if (r->r.dim == D3D11_DIM_BUFFER) return box ? MEM32(box + 12) - MEM32(box) : r->r.size;
    uint32_t levels = r->r.levels ? r->r.levels : 1, l = sub % levels;
    const d3d11_fmt *f = d3d11_format(r->r.fmt);
    uint32_t block = f ? f->block : 1;
    uint32_t h = box ? MEM32(box + 16) - MEM32(box + 4) : (r->r.h >> l ? r->r.h >> l : 1);
    uint32_t d = box ? MEM32(box + 20) - MEM32(box + 8) : r->r.dim == D3D11_DIM_TEXTURE3D ? (r->r.depth >> l ? r->r.depth >> l : 1) : 1;
    uint32_t rows = (h + block - 1) / block;
    return d > 1 ? d * slice : rows * row;
}
/* Every deferred context method but those of its own: recorded, and run against its state when it sets or gets state. */
static void dc_any(void) {
    const char *nm = g_cur_import ? strstr(g_cur_import, "::") : NULL;
    nm = nm ? nm + 2 : "";
    int slot = vt_slot(vt_ID3D11DeviceContext, VT_SLOTS(vt_ID3D11DeviceContext), nm);
    int argc = slot >= 0 ? vt_ID3D11DeviceContext[slot].slots : 1;
    defctx_t *dc = (defctx_t *)com_of(A32(0), KM(K_DEFCTX));
    if (!dc || slot < 0 || !g_ctx_fn[slot]) RET(E_INVALIDARG_, argc);
    dc_rule tmp;
    const dc_rule *r = dc_rule_of(nm, &tmp);
    if (r->kind != DC_GET) {
        dc_call *c = dc_add(&dc->l);
        c->slot = (uint16_t)slot, c->argc = (uint8_t)argc, c->kind = r->kind;
        for (int i = 1; i < argc && i < 12; i++) c->a[i] = A32(i);
        for (int k = 0; k < 3; k++) {
            const dc_copy *cp = &r->copy[k];
            if (!cp->arg || !c->a[cp->arg]) continue;
            uint32_t n = cp->count < 0 ? cp->size : (c->a[cp->count] == 0xFFFFFFFFu ? 0 : c->a[cp->count] * cp->size);
            if (n) c->a[cp->arg] = dc_keep(&dc->l, hle_ptr(c->a[cp->arg]), n);
        }
        if (!strcmp(nm, "UpdateSubresource") && c->a[4])        /* its bytes */
            c->a[4] = dc_keep(&dc->l, hle_ptr(c->a[4]), update_size(c->a[1], c->a[2], A32(3), c->a[5], c->a[6]));
    }
    if (r->kind == DC_STATE || r->kind == DC_GET) {          /* the method itself, on the deferred context's state */
        d3d11_state *was = g_ctx_st;
        g_ctx_st = &dc->st;
        g_ctx_fn[slot]();
        g_ctx_st = was;
        return;
    }
    RET(0, argc);
}
static void dc_GetType(void) { RET(1, 1); }                /* D3D11_DEVICE_CONTEXT_DEFERRED */
static void dc_GetData(void) { RET(0x887A0001u, 5); }       /* DXGI_ERROR_INVALID_CALL: queries are read on the immediate context */
static void dc_Map(void) {                     /* (this, resource, sub, type, flags, &mapped): memory of the list's own */
    defctx_t *dc = (defctx_t *)com_of(A32(0), KM(K_DEFCTX));
    res_t *r = res_of(A32(1));
    uint32_t m = A32(5);
    if (m) memset(hle_ptr(m), 0, 12);
    if (!dc || !r || !r->r.mem || !m || dc->nmap >= 16) RET(E_INVALIDARG_, 6);
    uint32_t row = r->r.size, slice = r->r.size, size = r->r.size;
    if (r->r.dim != D3D11_DIM_BUFFER) {
        sub_layout(&r->r, A32(2), &row, &slice);
        size = slice * (r->r.dim == D3D11_DIM_TEXTURE3D ? (r->r.depth >> (A32(2) % r->r.levels) ? r->r.depth >> (A32(2) % r->r.levels) : 1) : 1);
    }
    uint32_t va = dc_keep(&dc->l, r->r.mem, size);         /* (starting as the resource's CPU copy) */
    if (!va) RET(E_OUTOFMEMORY_, 6);
    dc->map[dc->nmap].res = A32(1), dc->map[dc->nmap].sub = A32(2), dc->map[dc->nmap].va = va, dc->map[dc->nmap++].size = size;
    MEM32(m) = va, MEM32(m + 4) = row, MEM32(m + 8) = slice;
    RET(S_OK_, 6);
}
static void dc_Unmap(void) {                   /* (this, resource, sub): the bytes, recorded */
    defctx_t *dc = (defctx_t *)com_of(A32(0), KM(K_DEFCTX));
    for (int i = 0; dc && i < dc->nmap; i++)
        if (dc->map[i].res == A32(1) && dc->map[i].sub == A32(2)) {
            dc_call *c = dc_add(&dc->l);
            c->kind = DC_WRITE, c->argc = 5, c->a[1] = A32(1), c->a[2] = A32(2), c->a[3] = dc->map[i].va, c->a[4] = dc->map[i].size;
            dc->map[i] = dc->map[--dc->nmap];
            break;
        }
    RET(0, 3);
}
static void state_defaults(d3d11_state *st) {
    memset(st, 0, sizeof *st);
    st->blend_factor[0] = st->blend_factor[1] = st->blend_factor[2] = st->blend_factor[3] = 1.0f;
    st->sample_mask = 0xFFFFFFFFu;
}
static void cmdlist_free(com_head *h) {
    cmdlist_t *cl = (cmdlist_t *)h;
    for (int i = 0; i < g_ncmdlist; i++) if (g_cmdlist[i] == cl) { g_cmdlist[i] = g_cmdlist[--g_ncmdlist]; break; }
    dc_list_free(&cl->l);
    free(cl);
}
static void dc_FinishCommandList(void) {       /* (this, restore the deferred state, &command list) */
    defctx_t *dc = (defctx_t *)com_of(A32(0), KM(K_DEFCTX));
    if (!dc || !A32(2) || g_ncmdlist >= 1024) RET(E_INVALIDARG_, 3);
    cmdlist_t *cl = calloc(1, sizeof *cl);
    cl->l = dc->l, memset(&dc->l, 0, sizeof dc->l), dc->nmap = 0;
    if (!A32(1)) state_defaults(&dc->st);
    cl->h.free = cmdlist_free;
    if (!com_new(g_vt_cmdlist, &cl->h, K_CMDLIST)) { dc_list_free(&cl->l); free(cl); RET(E_OUTOFMEMORY_, 3); }
    g_cmdlist[g_ncmdlist++] = cl;
    MEM32(A32(2)) = cl->h.self;
    RET(S_OK_, 3);
}
static void defctx_free(com_head *h) {
    defctx_t *dc = (defctx_t *)h;
    for (int i = 0; i < g_ndefctx; i++) if (g_defctx[i] == dc) { g_defctx[i] = g_defctx[--g_ndefctx]; break; }
    dc_list_free(&dc->l);
    free(dc);
}
static void dv_CreateDeferredContext(void) {   /* (this, flags, &context) */
    if (!A32(2)) RET(E_INVALIDARG_, 3);
    if (g_ndefctx >= 64) RET(E_OUTOFMEMORY_, 3);
    defctx_t *dc = calloc(1, sizeof *dc);
    state_defaults(&dc->st);
    dc->h.free = defctx_free;
    if (!com_new(g_vt_defctx, &dc->h, K_DEFCTX)) { free(dc); RET(E_OUTOFMEMORY_, 3); }
    g_defctx[g_ndefctx++] = dc;
    MEM32(A32(2)) = dc->h.self;
    RET(S_OK_, 3);
}
/* Playback: each call through the immediate context's method, on a stack of its own. */
static void play(const dc_list *l) {
    static uint32_t stack;
    if (!stack) stack = hle_va(hle_heap_alloc(1u << 16, 1));
    uint32_t esp = g_esp;
    for (int i = 0; i < l->ncalls; i++) {
        const dc_call *c = &l->calls[i];
        if (c->kind == DC_WRITE) {             /* a deferred Map's bytes into the resource, as an Unmap would send them */
            res_t *r = res_of(c->a[1]);
            if (!r || !r->r.mem) continue;
            uint32_t row = 0, slice = 0, off = r->r.dim == D3D11_DIM_BUFFER ? 0 : sub_layout(&r->r, c->a[2], &row, &slice);
            memcpy(r->r.mem + off, hle_ptr(c->a[3]), c->a[4]);
            if (r->r.dim == D3D11_DIM_BUFFER) d3d11d_buffer_mapped(&r->r);
            else d3d11d_texture_write(&r->r, c->a[2], NULL, r->r.mem + off, row, slice);
            continue;
        }
        if (!g_ctx_fn[c->slot]) continue;
        g_esp = stack + (1u << 16) - 64;       /* (an ExecuteCommandList in the list reads its arguments before it plays) */
        for (int k = c->argc - 1; k >= 1; k--) PUSH32(g_esp, c->a[k]);
        PUSH32(g_esp, g_ctx);
        PUSH32(g_esp, 0xDEAD0000u);
        g_ctx_fn[c->slot]();
    }
    g_esp = esp;
}
static void cx_ExecuteCommandList(void) {      /* (this, command list, restore the immediate state) */
    cmdlist_t *cl = (cmdlist_t *)com_of(A32(1), KM(K_CMDLIST));
    int restore = A32(2) != 0;
    if (!cl) RET(0, 3);
    d3d11_state *saved = restore ? malloc(sizeof *saved) : NULL;
    if (saved) *saved = g_imm;
    d3d11_state *was = g_ctx_st;
    g_ctx_st = &g_imm;
    state_defaults(&g_imm);                    /* a command list starts from the state ClearState leaves */
    play(&cl->l);
    if (saved) g_imm = *saved, free(saved);
    else state_defaults(&g_imm);
    g_ctx_st = was;
    RET(0, 3);
}
/* Deferred contexts' states and the command lists' words name what they hold. */
static int held_by_deferred(const com_head *h) {
    for (int i = 0; i < g_ndefctx; i++) {
        d3d11_state *was = g_ctx_st;
        g_ctx_st = &g_defctx[i]->st;
        int b = bound_now(h);
        g_ctx_st = was;
        if (b) return 1;
    }
    const dc_list *ls[1024 + 64];
    int n = 0;
    for (int i = 0; i < g_ncmdlist; i++) ls[n++] = &g_cmdlist[i]->l;
    for (int i = 0; i < g_ndefctx; i++) ls[n++] = &g_defctx[i]->l;
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < ls[k]->ncalls; i++)
            for (int j = 1; j < 12; j++) if (ls[k]->calls[i].a[j] == h->self) return 1;
        for (int i = 0; i < ls[k]->nmem; i++)
            for (uint32_t j = 0; j + 4 <= ls[k]->mem[i].size && j < 4096; j += 4)
                if (*(const uint32_t *)(const void *)(ls[k]->mem[i].p + j) == h->self) return 1;
    }
    return 0;
}
static void cl_GetContextFlags(void) { RET(0, 1); }
static void deferred_vtables(void) {
    for (const com_method *m = g_ctx_methods; m->name; m++) {
        int s = vt_slot(vt_ID3D11DeviceContext, VT_SLOTS(vt_ID3D11DeviceContext), m->name);
        if (s >= 0) g_ctx_fn[s] = m->fn;
    }
    static com_method dc[VT_SLOTS(vt_ID3D11DeviceContext) + 1];
    int n = 0;
    for (int s = 0; s < VT_SLOTS(vt_ID3D11DeviceContext); s++) {
        const char *m = vt_ID3D11DeviceContext[s].name;
        recomp_func_t fn = dc_any;
        if (!strcmp(m, "QueryInterface")) fn = any_QueryInterface;
        else if (!strcmp(m, "AddRef")) fn = com_AddRef;
        else if (!strcmp(m, "Release")) fn = com_Release;
        else if (!strcmp(m, "GetDevice")) fn = cx_GetDevice;
        else if (!strcmp(m, "GetPrivateData")) fn = com_GetPrivateData;
        else if (!strcmp(m, "SetPrivateData")) fn = com_SetPrivateData;
        else if (!strcmp(m, "SetPrivateDataInterface")) fn = com_SetPrivateDataInterface;
        else if (!strcmp(m, "GetType")) fn = dc_GetType;
        else if (!strcmp(m, "GetContextFlags")) fn = cx_GetContextFlags;
        else if (!strcmp(m, "Flush")) fn = cx_Flush;
        else if (!strcmp(m, "GetData")) fn = dc_GetData;
        else if (!strcmp(m, "Map")) fn = dc_Map;
        else if (!strcmp(m, "Unmap")) fn = dc_Unmap;
        else if (!strcmp(m, "FinishCommandList")) fn = dc_FinishCommandList;
        dc[n].name = m, dc[n++].fn = fn;
    }
    dc[n].name = NULL;
    g_vt_defctx = com_vtable("ID3D11DeviceContext(deferred)", vt_ID3D11DeviceContext, VT_SLOTS(vt_ID3D11DeviceContext), dc);
    static const com_method cl[] = { CHILD_METHODS, { "GetContextFlags", cl_GetContextFlags }, { NULL, NULL } };
    g_vt_cmdlist = COM_VT(ID3D11CommandList, cl);
}

static void make_vtables(void) {
    static const com_method dev[] = {
        { "QueryInterface", dv_QueryInterface }, { "AddRef", com_AddRef }, { "Release", dv_Release },
        { "CreateBuffer", dv_CreateBuffer }, { "CreateTexture1D", dv_CreateTexture1D }, { "CreateTexture2D", dv_CreateTexture2D },
        { "CreateTexture3D", dv_CreateTexture3D }, { "CreateShaderResourceView", dv_CreateShaderResourceView },
        { "CreateUnorderedAccessView", dv_CreateUnorderedAccessView }, { "CreateRenderTargetView", dv_CreateRenderTargetView },
        { "CreateDepthStencilView", dv_CreateDepthStencilView }, { "CreateInputLayout", dv_CreateInputLayout },
        { "CreateVertexShader", dv_CreateVertexShader }, { "CreateGeometryShader", dv_CreateGeometryShader },
        { "CreateGeometryShaderWithStreamOutput", dv_CreateGeometryShaderWithStreamOutput },
        { "CreatePixelShader", dv_CreatePixelShader }, { "CreateHullShader", dv_CreateHullShader },
        { "CreateDomainShader", dv_CreateDomainShader }, { "CreateComputeShader", dv_CreateComputeShader },
        { "CreateBlendState", dv_CreateBlendState }, { "CreateDepthStencilState", dv_CreateDepthStencilState },
        { "CreateRasterizerState", dv_CreateRasterizerState }, { "CreateSamplerState", dv_CreateSamplerState },
        { "CreateQuery", dv_CreateQuery }, { "CreatePredicate", dv_CreatePredicate },
        { "CheckFormatSupport", dv_CheckFormatSupport }, { "CheckMultisampleQualityLevels", dv_CheckMultisampleQualityLevels },
        { "CheckCounterInfo", dv_CheckCounterInfo }, { "CheckFeatureSupport", dv_CheckFeatureSupport },
        { "GetPrivateData", com_GetPrivateData }, { "SetPrivateData", com_SetPrivateData },
        { "SetPrivateDataInterface", com_SetPrivateDataInterface }, { "GetFeatureLevel", dv_GetFeatureLevel },
        { "GetCreationFlags", dv_GetCreationFlags }, { "GetDeviceRemovedReason", dv_GetDeviceRemovedReason },
        { "GetImmediateContext", dv_GetImmediateContext }, { "SetExceptionMode", dv_SetExceptionMode },
        { "GetExceptionMode", dv_GetExceptionMode }, { "CreateDeferredContext", dv_CreateDeferredContext }, { NULL, NULL } };
    static const com_method *const ctx = g_ctx_methods;
    static const com_method buf[] = { RES_METHODS(r_GetDesc), { NULL, NULL } };
    static const com_method view[] = { CHILD_METHODS, { "GetResource", v_GetResource }, { "GetDesc", v_GetDesc }, { NULL, NULL } };
    static const com_method child[] = { CHILD_METHODS, { NULL, NULL } };
    static const com_method state[] = { CHILD_METHODS, { "GetDesc", st_GetDesc }, { NULL, NULL } };
    static const com_method query[] = { CHILD_METHODS, { "GetDataSize", q_GetDataSize }, { "GetDesc", q_GetDesc }, { NULL, NULL } };
    g_vt_dev = COM_VT(ID3D11Device, dev), g_vt_ctx = COM_VT(ID3D11DeviceContext, ctx), g_vt_buf = COM_VT(ID3D11Buffer, buf);
    g_vt_tex[0] = COM_VT(ID3D11Texture1D, buf), g_vt_tex[1] = COM_VT(ID3D11Texture2D, buf), g_vt_tex[2] = COM_VT(ID3D11Texture3D, buf);
    g_vt_view[0] = COM_VT(ID3D11ShaderResourceView, view), g_vt_view[1] = COM_VT(ID3D11RenderTargetView, view);
    g_vt_view[2] = COM_VT(ID3D11DepthStencilView, view), g_vt_view[3] = COM_VT(ID3D11UnorderedAccessView, view);
    g_vt_sh[D3D11S_VS] = COM_VT(ID3D11VertexShader, child), g_vt_sh[D3D11S_PS] = COM_VT(ID3D11PixelShader, child);
    g_vt_sh[D3D11S_GS] = COM_VT(ID3D11GeometryShader, child), g_vt_sh[D3D11S_CS] = COM_VT(ID3D11ComputeShader, child);
    g_vt_sh[D3D11S_HS] = COM_VT(ID3D11HullShader, child), g_vt_sh[D3D11S_DS] = COM_VT(ID3D11DomainShader, child);
    g_vt_il = COM_VT(ID3D11InputLayout, child);
    g_vt_state[0] = COM_VT(ID3D11BlendState, state), g_vt_state[1] = COM_VT(ID3D11DepthStencilState, state);
    g_vt_state[2] = COM_VT(ID3D11RasterizerState, state), g_vt_state[3] = COM_VT(ID3D11SamplerState, state);
    g_vt_query[0] = COM_VT(ID3D11Query, query), g_vt_query[1] = COM_VT(ID3D11Predicate, query);
    deferred_vtables();
}

/* The feature level this backend reaches: 11_0 with compute and storage, else 10_1 or 9_3. */
static uint32_t level_here(void) {
    const gfx_caps *c = d3d11d_caps();
    if (!c) return 0;
    return c->compute && c->storage && c->geometry ? 0xb000 : c->geometry ? 0xa100 : 0x9300;
}
/* The device and its context, made once (the one device lives on). 0 or an HRESULT. */
static uint32_t device_new(uint32_t flags, uint32_t levels, uint32_t nlevels, uint32_t *level) {
    static const uint32_t def[] = { 0xb000, 0xa100, 0xa000, 0x9300, 0x9200, 0x9100 };
    if (d3d11_open() != 0) return E_FAIL__;
    uint32_t here = level_here(), got = 0;
    for (uint32_t i = 0; i < (levels ? nlevels : 6); i++) {
        uint32_t l = levels ? MEM32(levels + 4 * i) : def[i];
        if (l <= here) { got = l; break; }
    }
    if (!got) return E_INVALIDARG_;
    *level = got;
    if (!g_dev) {
        make_vtables();
        g_level = got, g_flags = flags;
        g_dev = com_new(g_vt_dev, &g_dev_head, K_DEVICE), g_ctx = com_new(g_vt_ctx, &g_ctx_head, K_CONTEXT);
        COM_COUNT(g_ctx) = 0;                  /* (the context's references come with GetImmediateContext) */
        g_bound.blend_factor[0] = g_bound.blend_factor[1] = g_bound.blend_factor[2] = g_bound.blend_factor[3] = 1.0f;
        g_bound.sample_mask = 0xFFFFFFFFu;
        fprintf(stderr, "[d3d11] device at feature level %x.%x on %s\n", got >> 12, got >> 8 & 15, d3d11d_caps()->name);
    } else COM_COUNT(g_dev)++;
    return S_OK_;
}
/* D3D11CreateDevice(adapter, driver type, software, flags, levels, level count, SDK version, &device, &level, &context) */
static void k_D3D11CreateDevice(void) {
    uint32_t level = 0, hr = device_new(A32(3), A32(4), A32(5), &level);
    if (A32(8)) MEM32(A32(8)) = hr == S_OK_ ? level : 0;
    if (A32(7)) MEM32(A32(7)) = 0;
    if (A32(9)) MEM32(A32(9)) = 0;
    if (hr != S_OK_) RET(hr, 10);
    if (A32(7)) MEM32(A32(7)) = g_dev;
    else COM_COUNT(g_dev)--;                   /* (only the level was asked) */
    if (A32(9)) com_out(A32(9), g_ctx);
    RET(S_OK_, 10);
}
/* D3D11CreateDeviceAndSwapChain(adapter, driver type, software, flags, levels, count, SDK version,
 *   swap chain desc, &swap chain, &device, &level, &context) */
static void k_D3D11CreateDeviceAndSwapChain(void) {
    uint32_t level = 0, hr = device_new(A32(3), A32(4), A32(5), &level);
    if (A32(8)) MEM32(A32(8)) = 0;
    if (A32(9)) MEM32(A32(9)) = 0;
    if (A32(11)) MEM32(A32(11)) = 0;
    if (A32(10)) MEM32(A32(10)) = hr == S_OK_ ? level : 0;
    if (hr != S_OK_) RET(hr, 12);
    if (A32(8)) {
        if (!A32(7)) RET(E_INVALIDARG_, 12);
        uint32_t sc = 0, r = dxgi_swap_chain_new(A32(7), &sc);
        if (r != S_OK_) RET(r, 12);
        MEM32(A32(8)) = sc;
    }
    if (A32(9)) MEM32(A32(9)) = g_dev;
    else COM_COUNT(g_dev)--;
    if (A32(11)) com_out(A32(11), g_ctx);
    RET(S_OK_, 12);
}
const win32hle_shim win32hle_d3d11[] = {
    { "D3D11CreateDevice", k_D3D11CreateDevice }, { "D3D11CreateDeviceAndSwapChain", k_D3D11CreateDeviceAndSwapChain },
    { NULL, NULL } };
#endif /* HLE_WITH_D3D11 */
