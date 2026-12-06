/* gentest: drive d3d9_draw.c's program generation with a backend that only
 * keeps the shader text, for both dialects, and write each program out for
 * glslangValidator. The backend also keeps the last pipeline and draw it was
 * given, which the stream test at the end checks. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d9_priv.h"

/* ---- what d3d9_draw.c needs from the rest of win32hle ---- */
d3d9_state d3d9;
uint32_t g_cur_func;
ptrdiff_t g_mem_base;
void (*gfx_yield)(void);
hle_perf_t hle_perf;
int hle_perf_on, hle_perf_phases, hle_d3d9_headless = 1, hle_d3d9_log;
void (*hle_d3d9_frame_hook)(unsigned frame);
void (*hle_leave_hook)(int waiting);
uint64_t hle_now_ns(void) { return 0; }
void hle_yield(void) {}
void d3d9_window_open(void) {}
void d3d9_window_due(void) {}
void d3d9_window_pump(void) {}
void d3d9_surface_touched(d3d9_surface *s, int x, int y, int w, int h) { (void)s, (void)x, (void)y, (void)w, (void)h; }

/* ---- the backend that keeps the text ---- */
static int g_lang, g_nshader, shadow_bad;
static uint32_t g_sampled = ~0u, g_targets = ~0u;      /* the formats the stub says it samples and draws into */
static gfx_texture_desc g_tex_desc[256];
static int g_ntex;
static struct { gfx_texture t; int level, layer, w, h, row_bytes; uint8_t first[32]; } g_last_up;
static const char *g_dir;
static int f_open(const gfx_open_desc *d) { (void)d; return 0; }
static void f_caps(gfx_caps *c) {
    memset(c, 0, sizeof *c);
    c->name = "text", c->lang = g_lang ? GFX_LANG_GLSL_VK450 : GFX_LANG_GLSL_ES300;
    c->flip_y = 1, c->z_minus1 = !g_lang, c->max_texture = 4096, c->rgba4 = 1, c->max_targets = 4, c->write_mask_each = g_lang;
    c->sampled = g_sampled, c->target = g_targets;
}
static void *f_window(void) { return NULL; }
static void f_size(int *w, int *h) { *w = *h = 0; }
static gfx_texture f_tex(const gfx_texture_desc *d) { g_tex_desc[++g_ntex & 255] = *d; return (gfx_texture)g_ntex; }
static void f_upload(gfx_texture t, int l, int z, int x, int y, int w, int h, const void *p, int r) {
    (void)x, (void)y;
    g_last_up.t = t, g_last_up.level = l, g_last_up.layer = z, g_last_up.w = w, g_last_up.h = h, g_last_up.row_bytes = r;
    if (p) memcpy(g_last_up.first, p, sizeof g_last_up.first);
}
static int f_read(gfx_texture t, int x, int y, int w, int h, uint8_t *o) { (void)t, (void)x, (void)y, (void)w, (void)h, (void)o; return -1; }
static void f_destroy(gfx_texture t) { (void)t; }
static gfx_buffer f_buf(gfx_buffer_kind k, size_t s, const void *d) { (void)k, (void)s, (void)d; return 7; }
static void f_bufup(gfx_buffer b, size_t o, size_t s, const void *d) { (void)b, (void)o, (void)s, (void)d; }
static void f_bufdel(gfx_buffer b) { (void)b; }
static size_t g_ring_at;                      /* where the stub's ring is, to give each stream its own place */
static uint32_t g_last_idx[64];
static void f_stream(gfx_buffer_kind k, const void *d, size_t s, size_t a, gfx_buffer *b, size_t *o) {
    g_ring_at = (g_ring_at + (a ? a : 1) - 1) / (a ? a : 1) * (a ? a : 1);
    *b = 100 + (gfx_buffer)k, *o = g_ring_at;
    g_ring_at += s;
    if (k == GFX_BUF_INDEX && s <= sizeof g_last_idx) memcpy(g_last_idx, d, s);
}
static char g_last_frag[1 << 16];
static gfx_shader f_shader(gfx_stage st, const char *src) {
    if (st == GFX_STAGE_FRAGMENT) snprintf(g_last_frag, sizeof g_last_frag, "%s", src);
    char path[512];
    snprintf(path, sizeof path, "%s/p%03d%s.%s", g_dir, ++g_nshader, g_lang ? ".vk" : "", st == GFX_STAGE_VERTEX ? "vert" : "frag");
    FILE *f = fopen(path, "w");
    if (f) fputs(src, f), fclose(f);
    return (gfx_shader)g_nshader;
}
static void f_shdel(gfx_shader s) { (void)s; }
static gfx_pipeline_desc g_last_pd;
static gfx_pipeline f_pipe(const gfx_pipeline_desc *d) { g_last_pd = *d; return 1; }
static void f_pipedel(gfx_pipeline p) { (void)p; }
static void f_targets(const gfx_texture *c, int n, gfx_texture d) { (void)c, (void)n, (void)d; }
static void f_stencil_ref(unsigned r) { (void)r; }
static void f_vp(int x, int y, int w, int h, float a, float b) { (void)x, (void)y, (void)w, (void)h, (void)a, (void)b; }
static void f_sc(int on, int x, int y, int w, int h) { (void)on, (void)x, (void)y, (void)w, (void)h; }
static void f_bc(const float c[4]) { (void)c; }
static void f_setpipe(gfx_pipeline p) { (void)p; }
static void f_consts(gfx_stage st, const float *v, int n, uint32_t ver) { (void)st, (void)v, (void)n, (void)ver; }
static gfx_sampler g_last_smp[8];
static gfx_texture g_last_tex[GFX_TEX_SLOTS];
static void f_settex(int s, gfx_texture t, const gfx_sampler *sm) {
    if (s >= 0 && s < GFX_TEX_SLOTS) g_last_tex[s] = t;
    if (s >= 0 && s < 8 && sm) g_last_smp[s] = *sm;
}
static gfx_draw_desc g_last_dd;
static void f_draw(const gfx_draw_desc *d) { g_last_dd = *d; }
static void f_clear(unsigned f, const float c[4], float z, unsigned s, int x, int y, int w, int h) { (void)f, (void)c, (void)z, (void)s, (void)x, (void)y, (void)w, (void)h; }
static void f_blit(gfx_texture a, const int *b, gfx_texture c, const int *d, int l) { (void)a, (void)b, (void)c, (void)d, (void)l; }
static void f_present(gfx_texture t, int w, int h, int v) { (void)t, (void)w, (void)h, (void)v; }
static void f_leave(int w) { (void)w; }
static gfx_query f_qnew(void) { return 1; }
static void f_qbegin(gfx_query q) { (void)q; }
static void f_qend(gfx_query q) { (void)q; }
static int f_qresult(gfx_query q, uint64_t *n, int f) { (void)q, (void)f; *n = 0; return 1; }
static void f_qdel(gfx_query q) { (void)q; }
static const char *f_err(void) { return ""; }
static gfx_view_desc g_vd[32];
static int g_nvd, g_ntv;
static gfx_view g_tv0, g_tvz;
static gfx_view f_view(const gfx_view_desc *d) { g_vd[g_nvd & 31] = *d; return (gfx_view)++g_nvd; }
static void f_viewdel(gfx_view v) { (void)v; }
static void f_tviews(const gfx_view *c, int n, gfx_view d) { g_ntv = n, g_tv0 = n ? c[0] : 0, g_tvz = d; }
static int g_nmips;
static void f_mips(gfx_texture t) { (void)t; g_nmips++; }
static void f_tcopy(gfx_texture a, int b, int c, int d, int e, gfx_texture f, int g, int h, int i, int j, int k, int l) {
    (void)a, (void)b, (void)c, (void)d, (void)e, (void)f, (void)g, (void)h, (void)i, (void)j, (void)k, (void)l;
}
const gfx_backend gfx_gles = {
    f_open, f_caps, f_window, f_size, f_tex, f_upload, f_read, f_destroy, f_buf, f_bufup, f_bufdel, f_stream,
    f_shader, f_shdel, f_pipe, f_pipedel, f_targets, f_stencil_ref, f_vp, f_sc, f_bc, f_setpipe, f_consts, f_settex, f_draw, f_clear, f_blit,
    f_present, f_qnew, f_qbegin, f_qend, f_qresult, f_qdel, f_leave, f_err,
    .view_create = f_view, .view_destroy = f_viewdel, .set_target_views = f_tviews, .texture_copy = f_tcopy,
    .generate_mips = f_mips,
};

static d3d9_vshader *shader(const char *path, int id) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "no %s\n", path); exit(1); }
    static uint32_t buf[16][4096];
    static int nb;
    size_t n = fread(buf[nb], 1, sizeof buf[nb], f);
    fclose(f);
    (void)n;
    d3d9_vshader *v = calloc(1, sizeof *v);
    v->tokens = buf[nb++], v->id = id;
    if (d3d9_sm_glsl(v->tokens, &v->info, &v->globals, &v->glsl) != 0) { fprintf(stderr, "%s: %s\n", path, v->info.why); exit(1); }
    return v;
}

/* Several vertex streams and instancing: a declaration over three streams
 * (positions in a buffer the backend keeps, texture coordinates in one the
 * guest rewrites, a colour per instance), drawn indexed four times. What the
 * backend is given is checked against what Direct3D 9 means. */
static int bad;
static void expect(const char *what, long got, long want) {
    if (got != want) printf("stream test: %s is %ld, not %ld\n", what, got, want), bad = 1;
}
static int streams_test(void) {
    static uint8_t arena[1 << 16];
    g_mem_base = (ptrdiff_t)arena;
    g_lang = 0;
    memset(&d3d9, 0, sizeof d3d9);
    static d3d9_surface rt;
    rt.w = 64, rt.h = 64, rt.fmt = D3DFMT_X8R8G8B8, rt.kind = D3D9_SURF_BACK;
    d3d9.rt = d3d9.back = &rt;
    d3d9.vp.w = 64, d3d9.vp.h = 64, d3d9.vp.maxz = 1.0f, d3d9.w = 64, d3d9.h = 64;
    d3d9.rs[D3DRS_COLORWRITEENABLE] = 15;
    d3d9.tss[0][D3DTSS_COLOROP] = D3DTOP_SELECTARG1, d3d9.tss[0][D3DTSS_COLORARG1] = D3DTA_DIFFUSE;
    d3d9.tss[0][D3DTSS_ALPHAOP] = D3DTOP_SELECTARG1, d3d9.tss[0][D3DTSS_ALPHAARG1] = D3DTA_DIFFUSE;
    d3d9.tss[1][D3DTSS_COLOROP] = D3DTOP_DISABLE;
    for (int i = 0; i < 16; i++) d3d9.proj[i] = d3d9.view[i] = d3d9.world[i] = i % 5 == 0 ? 1.0f : 0.0f;
    for (int s = 0; s < 16; s++) d3d9.stream[s].freq = 1;
    static d3d9_vdecl decl;
    decl.id = 99, decl.n = 3;
    decl.el[0].stream = 0, decl.el[0].offset = 0, decl.el[0].type = D3DDECLTYPE_FLOAT3, decl.el[0].usage = 0;
    decl.el[1].stream = 1, decl.el[1].offset = 0, decl.el[1].type = D3DDECLTYPE_FLOAT2, decl.el[1].usage = 5;
    decl.el[2].stream = 2, decl.el[2].offset = 4, decl.el[2].type = D3DDECLTYPE_D3DCOLOR, decl.el[2].usage = 10;
    d3d9.decl = &decl;
    static d3d9_buffer pos, uv, inst, idx;
    pos.size = 12 * 100, pos.pool = D3DPOOL_MANAGED, pos.data = 0x1000;
    uv.size = 8 * 100, uv.pool = D3DPOOL_DEFAULT, uv.usage = D3DUSAGE_DYNAMIC, uv.data = 0x3000;
    inst.size = 8 * 4, inst.pool = D3DPOOL_MANAGED, inst.data = 0x4000;
    idx.is_index = 1, idx.size = 2 * 64, idx.pool = D3DPOOL_MANAGED, idx.fmt = D3DFMT_INDEX16, idx.data = 0x5000;
    uint16_t *ix = (uint16_t *)(void *)(arena + 0x5000);
    for (int i = 0; i < 6; i++) ix[2 + i] = (uint16_t)(10 + i);          /* indices 10..15, from index 2 */
    d3d9.stream[0].vb = &pos, d3d9.stream[0].offset = 24, d3d9.stream[0].stride = 12;
    d3d9.stream[1].vb = &uv, d3d9.stream[1].offset = 0, d3d9.stream[1].stride = 8;
    d3d9.stream[2].vb = &inst, d3d9.stream[2].offset = 0, d3d9.stream[2].stride = 8;
    d3d9.stream[0].freq = D3DSTREAMSOURCE_INDEXEDDATA | 4, d3d9.stream[2].freq = (uint32_t)D3DSTREAMSOURCE_INSTANCEDATA | 1;
    d3d9.ib = &idx;
    if (d3d9_draw_open(64, 64, 1) != 0) return 1;
    /* base 5, vertices 10..15 used (min 10, 6 of them), indices from 2, two triangles */
    d3d9_draw dr = { .prim = D3DPT_TRIANGLELIST, .nprims = 2, .indexed = 1, .first = 2, .base = 5, .min_vertex = 10, .num_vertices = 6 };
    g_ring_at = 0;
    d3d9_draw_prims(&dr);
    expect("instances", g_last_dd.instances, 4);
    expect("stride of stream 0", g_last_pd.stride[0], 12);
    expect("stride of stream 1", g_last_pd.stride[1], 8);
    expect("stride of stream 2", g_last_pd.stride[2], 8);
    expect("per-instance streams", g_last_pd.per_instance, 1 << 2);
    expect("attributes", g_last_pd.nattribs, 3);
    for (int a = 0; a < g_last_pd.nattribs; a++)
        expect("an attribute's stream", g_last_pd.attrib[a].stream, g_last_pd.attrib[a].location == 0 ? 0 : g_last_pd.attrib[a].location == 2 ? 2 : 1);
    /* stream 1 is rewritten by the guest: both per-vertex streams go through the
     * ring from vertex 15 (base + min), the instance stream stays where it is */
    expect("stream 0's buffer", g_last_dd.vb[0], 100 + GFX_BUF_VERTEX);
    expect("stream 1's buffer", g_last_dd.vb[1], 100 + GFX_BUF_VERTEX);
    expect("stream 2's buffer", g_last_dd.vb[2], 7);
    expect("stream 2's offset", (long)g_last_dd.vb_offset[2], 0);
    expect("streams 0 and 1 apart", g_last_dd.vb_offset[0] != g_last_dd.vb_offset[1], 1);
    expect("indexed with 32-bit indices", g_last_dd.index_size, 4);
    expect("index count", g_last_dd.count, 6);
    for (int i = 0; i < 6; i++) expect("an index, counted from the first vertex sent", g_last_idx[i], i);
    /* all three in buffers the backend keeps: offsets move to the base, indices stay */
    uv.usage = 0, uv.pool = D3DPOOL_MANAGED;
    d3d9_draw_prims(&dr);
    expect("stream 0's offset (static)", (long)g_last_dd.vb_offset[0], 24 + 5 * 12);
    expect("stream 1's offset (static)", (long)g_last_dd.vb_offset[1], 5 * 8);
    expect("16-bit indices kept", g_last_dd.index_size, 2);
    expect("index offset", (long)g_last_dd.ib_offset, 4);
    /* a stride of 0: one element for every vertex, read as per-instance */
    d3d9.stream[0].freq = 1, d3d9.stream[2].freq = 1, d3d9.stream[1].stride = 0;
    d3d9_draw_prims(&dr);
    expect("instances without instancing", g_last_dd.instances, 1);
    expect("a stride of 0 as per-instance", g_last_pd.per_instance, 1 << 1);
    /* one stream, the common case: unchanged */
    decl.n = 1, decl.id = 98;
    d3d9_draw_prims(&dr);
    expect("one stream: per-instance", g_last_pd.per_instance, 0);
    expect("one stream: offset", (long)g_last_dd.vb_offset[0], 24 + 5 * 12);
    printf("stream test: %s\n", bad ? "FAILED" : "ok");
    return bad;
}

/* Formats: DXT1 kept as it is where the backend samples BC1 and decoded
 * where it does not; R16F with the swizzle that gives Direct3D 9's 1 for
 * the channels it lacks and its rows packed; a half-float target. */
static int formats_test(void) {
    static uint8_t arena[1 << 16];
    g_mem_base = (ptrdiff_t)arena;
    bad = 0;
    for (int pass = 0; pass < 2; pass++) {
        g_sampled = pass ? ~(1u << GFX_FMT_BC1) : ~0u;
        memset(&d3d9, 0, sizeof d3d9);
        static d3d9_surface rt;
        rt.w = 64, rt.h = 64, rt.fmt = D3DFMT_X8R8G8B8, rt.kind = D3D9_SURF_BACK;
        d3d9.rt = d3d9.back = &rt;
        d3d9.vp.w = 64, d3d9.vp.h = 64, d3d9.vp.maxz = 1.0f;
        d3d9.rs[D3DRS_COLORWRITEENABLE] = 15;
        d3d9.tss[0][D3DTSS_COLOROP] = D3DTOP_SELECTARG1, d3d9.tss[0][D3DTSS_COLORARG1] = D3DTA_TEXTURE;
        d3d9.tss[0][D3DTSS_ALPHAOP] = D3DTOP_SELECTARG1, d3d9.tss[0][D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
        d3d9.tss[1][D3DTSS_COLOROP] = D3DTOP_DISABLE;
        for (int i = 0; i < 16; i++) d3d9.proj[i] = d3d9.view[i] = d3d9.world[i] = i % 5 == 0 ? 1.0f : 0.0f;
        for (int s = 0; s < 16; s++) d3d9.stream[s].freq = 1;
        if (d3d9_draw_open(64, 64, 1) != 0) return 1;
        /* an 8x8 DXT1 texture: four blocks, red ones (colour 0, index 0) and blue ones (index 1) */
        static d3d9_surface lv;
        static d3d9_texture tx;
        memset(&tx, 0, sizeof tx), memset(&lv, 0, sizeof lv);
        tx.type = D3D9_TEX_2D, tx.w = tx.h = 8, tx.depth = 1, tx.levels = 1, tx.faces = 1, tx.fmt = D3DFMT_DXT1, tx.level[0] = &lv;
        lv.kind = D3D9_SURF_LEVEL, lv.w = lv.h = 8, lv.depth = 1, lv.fmt = D3DFMT_DXT1, lv.tex = &tx, lv.pitch = 16, lv.rows = 2, lv.bits = 0x1000;
        uint8_t *blocks = arena + 0x1000;
        for (int b = 0; b < 4; b++) {
            uint8_t *k = blocks + 8 * b;
            k[0] = 0x00, k[1] = 0xF8, k[2] = 0x1F, k[3] = 0x00;     /* colour 0 red (F800), colour 1 blue (001F) */
            memset(k + 4, b & 1 ? 0x55 : 0x00, 4);                  /* every index 0, or every index 1 */
        }
        d3d9.tex[0] = &tx;
        d3d9.fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | (1 << D3DFVF_TEXCOUNT_SHIFT);
        static uint8_t verts[64 * 64];
        d3d9_draw dr = { D3DPT_TRIANGLELIST, 1, 0, verts, 28, NULL, 2, 0, 0, 0, 3 };
        int before = g_ntex;
        d3d9_draw_prims(&dr);
        if (g_ntex == before) { printf("format test: no texture was made\n"); bad = 1; continue; }
        gfx_texture_desc *td = &g_tex_desc[g_ntex & 255];
        if (!pass) {
            expect("DXT1 kept as BC1", td->fmt, GFX_FMT_BC1);
            expect("a row of two blocks", g_last_up.row_bytes, 16);
            expect("its bytes as they are", memcmp(g_last_up.first, blocks, 32), 0);
        } else {
            expect("DXT1 decoded where BC1 is not sampled", td->fmt, GFX_FMT_RGBA8);
            expect("a row of eight pixels", g_last_up.row_bytes, 32);
            expect("the first pixel red", g_last_up.first[0] == 255 && g_last_up.first[1] == 0 && g_last_up.first[2] == 0 && g_last_up.first[3] == 255, 1);
            expect("the fifth pixel blue (the second block)", g_last_up.first[16] == 0 && g_last_up.first[18] == 255, 1);
        }
    }
    /* R16F, three pixels wide: Direct3D's rows are 8 bytes (to a 4-byte boundary), the backend's 6 */
    {
        static d3d9_surface lv;
        static d3d9_texture tx;
        memset(&tx, 0, sizeof tx), memset(&lv, 0, sizeof lv);
        tx.type = D3D9_TEX_2D, tx.w = 3, tx.h = 2, tx.depth = 1, tx.levels = 1, tx.faces = 1, tx.fmt = D3DFMT_R16F, tx.level[0] = &lv;
        lv.kind = D3D9_SURF_LEVEL, lv.w = 3, lv.h = 2, lv.depth = 1, lv.fmt = D3DFMT_R16F, lv.tex = &tx, lv.pitch = 8, lv.rows = 2, lv.bits = 0x2000;
        uint16_t *px = (uint16_t *)(void *)(arena + 0x2000);
        px[0] = 0x3C00, px[1] = 0x4000, px[2] = 0x4200, px[3] = 0xDEAD, px[4] = 0x3800;      /* 1, 2, 3, (padding), 0.5 */
        d3d9.tex[0] = &tx;
        d3d9_draw dr = { D3DPT_TRIANGLELIST, 1, 0, (const uint8_t *)arena, 28, NULL, 2, 0, 0, 0, 3 };
        d3d9_draw_prims(&dr);
        gfx_texture_desc *td = &g_tex_desc[g_ntex & 255];
        expect("R16F kept as R16F", td->fmt, GFX_FMT_R16F);
        expect("its green reads 1", td->swizzle[1], GFX_SWZ_ONE);
        expect("its rows packed", g_last_up.row_bytes, 6);
        uint16_t second_row_first;
        memcpy(&second_row_first, g_last_up.first + 6, 2);
        expect("the second row right after the first", second_row_first, 0x3800);
    }
    /* a half-float target: the pipeline draws into its format */
    {
        static d3d9_surface hdr;
        memset(&hdr, 0, sizeof hdr);
        hdr.w = 64, hdr.h = 64, hdr.fmt = D3DFMT_A16B16G16R16F, hdr.kind = D3D9_SURF_TARGET;
        d3d9.rt = &hdr;
        d3d9.tex[0] = NULL;
        d3d9_draw dr = { D3DPT_TRIANGLELIST, 1, 0, (const uint8_t *)arena, 28, NULL, 2, 0, 0, 0, 3 };
        d3d9_draw_prims(&dr);
        expect("the target's format in the pipeline", g_last_pd.color_fmt[0], GFX_FMT_RGBA16F);
        d3d9.rt = d3d9.back;
    }
    printf("format test: %s\n", bad ? "FAILED" : "ok");
    return bad;
}

int main(int argc, char **argv) {
    g_dir = argc > 1 ? argv[1] : ".";
    const char *cso = argc > 2 ? argv[2] : ".";
    char p[512];
    snprintf(p, sizeof p, "%s/vs3_lights.vs_3_0.cso", cso); d3d9_vshader *vs3 = shader(p, 11);
    snprintf(p, sizeof p, "%s/ps3_flow.ps_3_0.cso", cso); d3d9_vshader *ps3 = shader(p, 12);
    snprintf(p, sizeof p, "%s/vs2_skin.vs_2_0.cso", cso); d3d9_vshader *vs2 = shader(p, 13);
    snprintf(p, sizeof p, "%s/ps2_blend.ps_2_0.cso", cso); d3d9_vshader *ps2 = shader(p, 14);
    snprintf(p, sizeof p, "%s/ps3_pred.ps_3_0.cso", cso); d3d9_vshader *ps3b = shader(p, 15);
    snprintf(p, sizeof p, "%s/ps3_mrt.ps_3_0.cso", cso); d3d9_vshader *mrt3 = shader(p, 16);
    snprintf(p, sizeof p, "%s/ps3_mrt.ps_2_0.cso", cso); d3d9_vshader *mrt2 = shader(p, 17);
    snprintf(p, sizeof p, "%s/ps3_shadow.ps_3_0.cso", cso); d3d9_vshader *shadow3 = shader(p, 18);
    snprintf(p, sizeof p, "%s/vs3_vtf.vs_3_0.cso", cso); d3d9_vshader *vtf = shader(p, 19);
    snprintf(p, sizeof p, "%s/ps3_many.ps_3_0.cso", cso); d3d9_vshader *many = shader(p, 20);
    int samplers_bad = 0;
    static d3d9_vdecl skin = { 0, 1, 6, { { 0, 0, D3DDECLTYPE_FLOAT4, 0, 0, 0 }, { 0, 16, D3DDECLTYPE_FLOAT4, 0, 1, 0 },
                                          { 0, 32, D3DDECLTYPE_D3DCOLOR, 0, 2, 0 }, { 0, 36, D3DDECLTYPE_FLOAT2, 0, 5, 0 } } };
    skin.n = 4;
    int lang0 = argc > 3 ? atoi(argv[3]) : 0;
    for (g_lang = lang0; g_lang <= lang0; g_lang++) {
        memset(&d3d9, 0, sizeof d3d9);
        static d3d9_surface rt, ds;
        rt.w = ds.w = 640, rt.h = ds.h = 480, rt.fmt = D3DFMT_X8R8G8B8, ds.fmt = D3DFMT_D24S8, rt.kind = D3D9_SURF_BACK, ds.kind = D3D9_SURF_DEPTH;
        d3d9.rt = d3d9.back = &rt, d3d9.ds = d3d9.back_ds = &ds;
        d3d9.vp.w = 640, d3d9.vp.h = 480, d3d9.vp.maxz = 1.0f, d3d9.w = 640, d3d9.h = 480;
        d3d9.rs[D3DRS_ZENABLE] = 1, d3d9.rs[D3DRS_ZFUNC] = 4, d3d9.rs[D3DRS_COLORWRITEENABLE] = 15;
        d3d9.tss[0][D3DTSS_COLOROP] = D3DTOP_MODULATE, d3d9.tss[0][D3DTSS_COLORARG1] = D3DTA_TEXTURE, d3d9.tss[0][D3DTSS_COLORARG2] = D3DTA_DIFFUSE;
        d3d9.tss[0][D3DTSS_ALPHAOP] = D3DTOP_SELECTARG1, d3d9.tss[0][D3DTSS_ALPHAARG1] = D3DTA_TEXTURE;
        for (int i = 0; i < 16; i++) d3d9.proj[i] = d3d9.view[i] = d3d9.world[i] = i % 5 == 0 ? 1.0f : 0.0f;
        d3d9.proj[11] = 1.0f, d3d9.proj[15] = 0.0f;
        if (d3d9_draw_open(640, 480, 1) != 0) return 1;
        static uint8_t verts[64 * 64];
        d3d9_draw dr = { D3DPT_TRIANGLELIST, 1, 0, verts, 32, NULL, 2, 0, 0, 0, 3 };
        /* fixed function: transformed + lit + fog; pre-transformed; each with alpha test */
        d3d9.fvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT);
        d3d9.rs[D3DRS_LIGHTING] = 1, d3d9.light[0].enabled = 1, d3d9.light[0].type = D3DLIGHT_SPOT;
        d3d9.rs[D3DRS_FOGENABLE] = 1, d3d9.rs[D3DRS_FOGVERTEXMODE] = D3DFOG_LINEAR;
        d3d9.rs[D3DRS_ALPHATESTENABLE] = 1, d3d9.rs[D3DRS_ALPHAFUNC] = 5;
        d3d9_draw_prims(&dr);
        d3d9.fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | (1 << D3DFVF_TEXCOUNT_SHIFT);
        d3d9_draw_prims(&dr);
        /* fixed-function vertices with a pixel shader of model 2 */
        d3d9.fvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT);
        d3d9.ps = ps2;
        d3d9_draw_prims(&dr);
        /* model 3 both */
        d3d9.vs = vs3, d3d9.ps = ps3;
        d3d9_draw_prims(&dr);
        d3d9.ps = ps3b;
        d3d9_draw_prims(&dr);
        /* model 2 both, a declaration with blend weights */
        d3d9.fvf = 0, d3d9.decl = &skin, d3d9.vs = vs2, d3d9.ps = ps2;
        d3d9.rs[D3DRS_FOGENABLE] = 0;
        d3d9_draw_prims(&dr);
        /* a vertex shader with the fixed-function pixel stage */
        d3d9.ps = NULL;
        d3d9_draw_prims(&dr);
        /* two targets, a cube and a volume sampler, stencil on: model 3, then model 2 with fixed-function vertices */
        static d3d9_surface rt1;
        rt1 = rt, rt1.kind = D3D9_SURF_TARGET;
        d3d9.rt_more[0] = &rt1;
        d3d9.rs[D3DRS_STENCILENABLE] = 1, d3d9.rs[D3DRS_TWOSIDEDSTENCILMODE] = 1, d3d9.rs[D3DRS_STENCILFUNC] = 3, d3d9.rs[D3DRS_STENCILPASS] = 3;
        d3d9.vs = vs3, d3d9.ps = mrt3, d3d9.decl = NULL, d3d9.fvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT);
        d3d9_draw_prims(&dr);
        d3d9.vs = NULL, d3d9.ps = mrt2;
        d3d9_draw_prims(&dr);
        d3d9.rt_more[0] = NULL;
        d3d9.rs[D3DRS_STENCILENABLE] = 0;

        /* The fixed-function texture stages: textures of each kind for them
         * (pixels never written: only the programs are looked at here). */
        static d3d9_surface ts[8];
        static d3d9_texture t2d, tcube, tvol;
        for (int i = 0; i < 8; i++) ts[i].kind = D3D9_SURF_LEVEL, ts[i].w = ts[i].h = 4, ts[i].depth = 1, ts[i].fmt = D3DFMT_A8R8G8B8, ts[i].pitch = 16;
        t2d.type = D3D9_TEX_2D, tcube.type = D3D9_TEX_CUBE, tvol.type = D3D9_TEX_VOLUME;
        d3d9_texture *all[3] = { &t2d, &tcube, &tvol };
        for (int j = 0; j < 3; j++) all[j]->w = all[j]->h = 4, all[j]->depth = 1, all[j]->levels = 1, all[j]->faces = 1, all[j]->fmt = D3DFMT_A8R8G8B8;
        tcube.faces = 6, tvol.depth = 4;
        t2d.level[0] = &ts[0], ts[0].tex = &t2d;
        for (int f = 0; f < 6; f++) D3D9_LEVEL(&tcube, f, 0) = &ts[1 + f], ts[1 + f].tex = &tcube, ts[1 + f].face = f;
        tvol.level[0] = &ts[7], ts[7].tex = &tvol, ts[7].kind = D3D9_SURF_VOLUME, ts[7].depth = 4;
        d3d9.vs = NULL, d3d9.ps = NULL, d3d9.decl = NULL;
        d3d9.fvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT);
        uint32_t (*ts_)[D3DTSS_COUNT] = d3d9.tss;
        /* a light map: two textures over two coordinate sets */
        d3d9.tex[0] = d3d9.tex[1] = &t2d;
        ts_[1][D3DTSS_COLOROP] = D3DTOP_MODULATE2X, ts_[1][D3DTSS_COLORARG1] = D3DTA_TEXTURE, ts_[1][D3DTSS_COLORARG2] = D3DTA_CURRENT;
        ts_[1][D3DTSS_ALPHAOP] = D3DTOP_SELECTARG2, ts_[1][D3DTSS_ALPHAARG2] = D3DTA_CURRENT, ts_[1][D3DTSS_TEXCOORDINDEX] = 1;
        d3d9_draw_prims(&dr);
        /* seven stages: a cube by the reflection vector through a matrix, TEMP and LERP,
         * the stage constant, DOT3, a volume projected, a sphere map */
        d3d9.tex[1] = &tcube;
        ts_[1][D3DTSS_COLOROP] = D3DTOP_ADD, ts_[1][D3DTSS_TEXCOORDINDEX] = 0x30000, ts_[1][D3DTSS_TEXTURETRANSFORMFLAGS] = 3;
        ts_[2][D3DTSS_COLOROP] = D3DTOP_LERP, ts_[2][D3DTSS_COLORARG0] = D3DTA_TFACTOR, ts_[2][D3DTSS_COLORARG1] = D3DTA_CURRENT;
        ts_[2][D3DTSS_COLORARG2] = D3DTA_DIFFUSE | D3DTA_COMPLEMENT, ts_[2][D3DTSS_ALPHAOP] = D3DTOP_MULTIPLYADD;
        ts_[2][D3DTSS_ALPHAARG0] = D3DTA_SPECULAR, ts_[2][D3DTSS_ALPHAARG1] = D3DTA_CURRENT, ts_[2][D3DTSS_ALPHAARG2] = D3DTA_DIFFUSE;
        ts_[2][D3DTSS_RESULTARG] = D3DTA_TEMP;
        ts_[3][D3DTSS_COLOROP] = D3DTOP_MODULATEALPHA_ADDCOLOR, ts_[3][D3DTSS_COLORARG1] = D3DTA_TEMP | D3DTA_ALPHAREPLICATE;
        ts_[3][D3DTSS_COLORARG2] = D3DTA_CONSTANT, ts_[3][D3DTSS_ALPHAOP] = D3DTOP_SELECTARG1, ts_[3][D3DTSS_ALPHAARG1] = D3DTA_TEMP;
        ts_[4][D3DTSS_COLOROP] = D3DTOP_DOTPRODUCT3, ts_[4][D3DTSS_COLORARG1] = D3DTA_TEXTURE, ts_[4][D3DTSS_COLORARG2] = D3DTA_CURRENT;
        d3d9.tex[4] = &t2d;
        ts_[5][D3DTSS_COLOROP] = D3DTOP_BLENDTEXTUREALPHAPM, ts_[5][D3DTSS_COLORARG1] = D3DTA_TEXTURE, ts_[5][D3DTSS_COLORARG2] = D3DTA_CURRENT;
        ts_[5][D3DTSS_TEXTURETRANSFORMFLAGS] = 4 | D3DTTFF_PROJECTED, ts_[5][D3DTSS_TEXCOORDINDEX] = 0x20000;
        d3d9.tex[5] = &tvol;
        ts_[6][D3DTSS_COLOROP] = D3DTOP_BLENDCURRENTALPHA, ts_[6][D3DTSS_COLORARG1] = D3DTA_TEXTURE, ts_[6][D3DTSS_COLORARG2] = D3DTA_CURRENT;
        ts_[6][D3DTSS_TEXCOORDINDEX] = 0x40000;
        d3d9.tex[6] = &t2d;
        d3d9_draw_prims(&dr);
        /* the same unlit, and pre-transformed with a projected 2D lookup */
        d3d9.rs[D3DRS_LIGHTING] = 0;
        d3d9_draw_prims(&dr);
        d3d9.fvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT);
        d3d9.tex[1] = &t2d, ts_[1][D3DTSS_TEXCOORDINDEX] = 1, ts_[1][D3DTSS_TEXTURETRANSFORMFLAGS] = 3 | D3DTTFF_PROJECTED;
        d3d9_draw_prims(&dr);
        /* fixed-function vertices under a pixel shader: its coordinates come through the stages' matrices */
        d3d9.fvf = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | (2 << D3DFVF_TEXCOUNT_SHIFT);
        d3d9.ps = mrt2;
        d3d9_draw_prims(&dr);
        d3d9.ps = NULL;
        for (int i = 0; i < 8; i++) d3d9.tex[i] = NULL;
        /* user clip planes 0 and 5: fixed function, and shaders of model 3 */
        d3d9.rs[D3DRS_CLIPPING] = 1, d3d9.rs[D3DRS_CLIPPLANEENABLE] = 0x21, d3d9.rs[D3DRS_LIGHTING] = 1;
        for (int i = 0; i < 6; i++) d3d9.clip[i][1] = 1.0f, d3d9.clip[i][3] = -0.5f;
        d3d9_draw_prims(&dr);
        d3d9.vs = vs3, d3d9.ps = ps3;
        d3d9_draw_prims(&dr);
        d3d9.vs = NULL, d3d9.ps = NULL, d3d9.rs[D3DRS_CLIPPLANEENABLE] = 0;
        /* hardware shadows: a D24S8 depth texture on s0 is read through a comparison; INTZ as it is */
        {
            static d3d9_surface dl;
            static d3d9_texture dt;
            memset(&dt, 0, sizeof dt), memset(&dl, 0, sizeof dl);
            dt.type = D3D9_TEX_2D, dt.w = dt.h = 64, dt.depth = 1, dt.levels = 1, dt.faces = 1, dt.fmt = D3DFMT_D24S8;
            dt.usage = D3DUSAGE_DEPTHSTENCIL, dt.level[0] = &dl;
            dl.kind = D3D9_SURF_LEVEL, dl.w = dl.h = 64, dl.depth = 1, dl.fmt = D3DFMT_D24S8, dl.tex = &dt, dl.usage = D3DUSAGE_DEPTHSTENCIL;
            d3d9.tex[0] = &dt;
            d3d9.vs = vs3, d3d9.ps = shadow3;
            d3d9_draw_prims(&dr);
            if (g_last_smp[0].compare != 1 + GFX_CMP_LEQUAL) printf("shadow: s0 is not compared\n"), shadow_bad = 1;
            if (g_last_smp[1].compare) printf("shadow: s1 is compared\n"), shadow_bad = 1;
            gfx_texture_desc *td = &g_tex_desc[g_ntex & 255];
            if (td->fmt != GFX_FMT_D24S8 || td->use != (GFX_USE_DEPTH | GFX_USE_SAMPLED)) printf("shadow: not a sampled depth texture\n"), shadow_bad = 1;
            static d3d9_surface il;
            static d3d9_texture it;
            it = dt, il = dl, it.fmt = il.fmt = D3DFMT_INTZ, it.level[0] = &il, il.tex = &it, it.hw = il.hw = 0;    /* a texture of its own */
            d3d9.tex[0] = &it;
            d3d9_draw_prims(&dr);
            td = &g_tex_desc[g_ntex & 255];
            if (g_last_smp[0].compare || td->swizzle[3] != GFX_SWZ_R) printf("shadow: INTZ is not read as it is\n"), shadow_bad = 1;
            d3d9.vs = NULL, d3d9.ps = NULL, d3d9.tex[0] = NULL;
        }
        /* samplers past the eighth: ps3_many's twelve (ten 2D, a cube on s10, a volume on s11),
         * and vertex texture fetch: vs3_vtf's two vertex samplers, on slots 16 and 17 */
        {
            for (int s = 0; s < 10; s++) d3d9.tex[s] = &t2d;
            d3d9.tex[10] = &tcube, d3d9.tex[11] = &tvol;
            d3d9.tex[D3D9_VERTEX_SAMPLER0] = d3d9.tex[D3D9_VERTEX_SAMPLER0 + 1] = &t2d;
            d3d9.vs = vtf, d3d9.ps = many;
            int before = g_nshader;
            memset(g_last_tex, 0, sizeof g_last_tex);
            d3d9_draw_prims(&dr);
            if (g_nshader == before) printf("samplers: no program for twelve pixel samplers and vertex textures\n"), samplers_bad = 1;
            int got = 0;
            for (int s = 0; s < 12; s++) got += g_last_tex[s] != 0;
            if (got != 12) printf("samplers: %d of the twelve pixel samplers have a texture\n", got), samplers_bad = 1;
            if (!g_last_tex[D3D9_VERTEX_SAMPLER0] || !g_last_tex[D3D9_VERTEX_SAMPLER0 + 1] || g_last_tex[D3D9_VERTEX_SAMPLER0 + 2])
                printf("samplers: the vertex samplers' textures are not on slots 16 and 17\n"), samplers_bad = 1;
            if (d3d9_sampler_slot(257) != D3D9_VERTEX_SAMPLER0 || d3d9_sampler_slot(15) != 15 || d3d9_sampler_slot(16) != -1)
                printf("samplers: stages are not mapped to slots as Direct3D numbers them\n"), samplers_bad = 1;
            d3d9.vs = NULL, d3d9.ps = NULL;
            memset(d3d9.tex, 0, sizeof d3d9.tex);
        }
        /* AUTOGENMIPMAP: one level the game sees, seven the backend has, made from the first once
         * it is filled (not again while it is unchanged); a NULL target: depth alone is drawn */
        {
            static d3d9_surface al;
            static d3d9_texture at;
            memset(&at, 0, sizeof at), memset(&al, 0, sizeof al);
            at.type = D3D9_TEX_2D, at.w = at.h = 64, at.depth = 1, at.levels = 1, at.hw_levels = 7, at.faces = 1;
            at.fmt = D3DFMT_A8R8G8B8, at.usage = D3DUSAGE_AUTOGENMIPMAP, at.level[0] = &al;
            al.kind = D3D9_SURF_LEVEL, al.w = al.h = 64, al.depth = 1, al.fmt = D3DFMT_A8R8G8B8, al.tex = &at, al.pitch = 256;
            d3d9.tex[0] = &at, d3d9.vs = vs3, d3d9.ps = ps3;
            int mips = g_nmips;
            d3d9_draw_prims(&dr);
            if (g_tex_desc[at.hw & 255].levels != 7) printf("autogen: the backend's texture has %d levels, not 7\n", g_tex_desc[at.hw & 255].levels), samplers_bad = 1;
            if (g_nmips != mips + 1) printf("autogen: the levels are not made once filled\n"), samplers_bad = 1;
            d3d9_draw_prims(&dr);
            if (g_nmips != mips + 1) printf("autogen: the levels are made again for nothing\n"), samplers_bad = 1;
            d3d9.tex[0] = NULL;
            static d3d9_surface nul;
            nul = rt, nul.kind = D3D9_SURF_TARGET, nul.fmt = D3DFMT_NULL, nul.hw = 0;
            d3d9.rt = &nul;
            d3d9_draw_prims(&dr);
            if (g_last_pd.ntargets != 0 || !g_last_pd.depth_fmt) printf("null target: not depth alone\n"), samplers_bad = 1;
            d3d9.rt = &rt, d3d9.vs = NULL, d3d9.ps = NULL;
        }
        /* sRGB: ps3_mrt's 2D s0 and cube s1 read decoded, both its targets written encoded */
        {
            static d3d9_surface rt1b;
            rt1b = rt, rt1b.kind = D3D9_SURF_TARGET;
            d3d9.rt_more[0] = &rt1b;
            d3d9.ss[0][D3DSAMP_SRGBTEXTURE] = d3d9.ss[1][D3DSAMP_SRGBTEXTURE] = 1, d3d9.rs[D3DRS_SRGBWRITEENABLE] = 1;
            d3d9.vs = vs3, d3d9.ps = mrt3;
            d3d9_draw_prims(&dr);
            if (!strstr(g_last_frag, "#define SRGB_s0(x) srgb_dec(x)") || !strstr(g_last_frag, "#define SRGB_s1(x) srgb_dec(x)") ||
                !strstr(g_last_frag, "#define SRGB_s2(x) (x)"))
                printf("srgb: the samplers are not read as they say\n"), samplers_bad = 1;
            if (!strstr(g_last_frag, "cur = srgb_enc(cur)") || !strstr(g_last_frag, "o_color1 = srgb_enc(oC1)"))
                printf("srgb: the targets are not written encoded\n"), samplers_bad = 1;
            d3d9.ss[0][D3DSAMP_SRGBTEXTURE] = d3d9.ss[1][D3DSAMP_SRGBTEXTURE] = 0, d3d9.rs[D3DRS_SRGBWRITEENABLE] = 0;
            int made = g_nshader;
            d3d9_draw_prims(&dr);                  /* (the same draw without sRGB: its program, if made now, has none) */
            if (g_nshader != made && strstr(g_last_frag, "srgb_"))
                printf("srgb: a program without sRGB has it\n"), samplers_bad = 1;
            d3d9.rt_more[0] = NULL, d3d9.vs = NULL, d3d9.ps = NULL;
        }
        /* drawing into a render-target cube's face and into a texture's second level: views of
         * that face and level of the textures themselves; then the cube sampled as it was drawn */
        {
            static d3d9_surface cf[6], l2[2];
            static d3d9_texture crt, t2rt;
            memset(&crt, 0, sizeof crt), memset(&t2rt, 0, sizeof t2rt), memset(cf, 0, sizeof cf), memset(l2, 0, sizeof l2);
            crt.type = D3D9_TEX_CUBE, crt.w = crt.h = 32, crt.depth = 1, crt.levels = 1, crt.faces = 6, crt.fmt = D3DFMT_A8R8G8B8;
            crt.usage = D3DUSAGE_RENDERTARGET;
            for (int f = 0; f < 6; f++) {
                cf[f].kind = D3D9_SURF_LEVEL, cf[f].w = cf[f].h = 32, cf[f].depth = 1, cf[f].fmt = D3DFMT_A8R8G8B8, cf[f].tex = &crt;
                cf[f].face = f, cf[f].usage = D3DUSAGE_RENDERTARGET, D3D9_LEVEL(&crt, f, 0) = &cf[f];
            }
            d3d9.rt = &cf[2], d3d9.vs = vs3, d3d9.ps = ps3;
            g_ntv = 0;
            d3d9_draw_prims(&dr);
            gfx_view_desc *fv = g_tv0 ? &g_vd[(g_tv0 - 1) & 31] : NULL;
            if (g_ntv != 1 || !fv || fv->first_layer != 2 || fv->first_level != 0 || fv->type != GFX_VIEW_2D)
                printf("targets: a cube's third face is not drawn into as a view of it\n"), samplers_bad = 1;
            gfx_texture_desc *cd = fv ? &g_tex_desc[fv->texture & 255] : NULL;
            if (!cd || cd->type != GFX_TEX_CUBE || !(cd->use & GFX_USE_TARGET) || !(cd->use & GFX_USE_SAMPLED))
                printf("targets: a render-target cube is not one texture drawn into and sampled\n"), samplers_bad = 1;
            if (!g_tvz) printf("targets: the depth buffer is not a view with them\n"), samplers_bad = 1;
            d3d9.rt = &rt;
            for (int s = 0; s < 10; s++) d3d9.tex[s] = &t2d;
            d3d9.tex[10] = &crt, d3d9.tex[11] = &tvol;
            d3d9.tex[D3D9_VERTEX_SAMPLER0] = d3d9.tex[D3D9_VERTEX_SAMPLER0 + 1] = &t2d;
            d3d9.vs = vtf, d3d9.ps = many;
            d3d9_draw_prims(&dr);
            if (!crt.hw || g_last_tex[10] != crt.hw) printf("targets: the cube drawn into is not what s10 reads\n"), samplers_bad = 1;
            memset(d3d9.tex, 0, sizeof d3d9.tex);
            t2rt.type = D3D9_TEX_2D, t2rt.w = t2rt.h = 64, t2rt.depth = 1, t2rt.levels = 2, t2rt.faces = 1, t2rt.fmt = D3DFMT_A8R8G8B8;
            t2rt.usage = D3DUSAGE_RENDERTARGET;
            for (int i = 0; i < 2; i++) {
                l2[i].kind = D3D9_SURF_LEVEL, l2[i].w = l2[i].h = 64 >> i, l2[i].depth = 1, l2[i].fmt = D3DFMT_A8R8G8B8;
                l2[i].tex = &t2rt, l2[i].level = i, l2[i].usage = D3DUSAGE_RENDERTARGET, t2rt.level[i] = &l2[i];
            }
            d3d9.rt = &l2[1], d3d9.vs = vs3, d3d9.ps = ps3;
            d3d9_draw_prims(&dr);
            fv = g_tv0 ? &g_vd[(g_tv0 - 1) & 31] : NULL;
            if (!fv || fv->first_level != 1) printf("targets: a texture's second level is not drawn into as a view of it\n"), samplers_bad = 1;
            d3d9.rt = &rt;
            g_ntv = 0;
            d3d9_draw_prims(&dr);
            if (g_ntv) printf("targets: the back buffer is drawn into through views\n"), samplers_bad = 1;
            d3d9.vs = NULL, d3d9.ps = NULL;
        }
    }
    printf("%d shaders written to %s\n", g_nshader, g_dir);
    printf("shadow test: %s\n", shadow_bad ? "FAILED" : "ok");
    printf("sampler test: %s\n", samplers_bad ? "FAILED" : "ok");
    return shadow_bad | samplers_bad | streams_test() | formats_test();
}
