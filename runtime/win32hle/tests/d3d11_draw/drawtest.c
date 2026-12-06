/* drawtest OUTDIR DXBCDIR HEREDIR LANG: d3d11_draw.c driven through a backend that keeps what it
 * is given (LANG 1: Vulkan's GLSL 4.50 and bindings, 0: OpenGL ES 3.20's). Each scenario's calls
 * are checked against what Direct3D 11 means; each pipeline's stages are written to OUTDIR
 * (pNNN.vert, .geom, .frag) for glslangValidator to link. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d11_priv.h"

static int g_vk, bad;
static void expect_(const char *what, long long got, long long want) {
    if (got != want) printf("FAIL  %s: %lld, not %lld\n", what, got, want), bad = 1;
}
#define EXPECT(what, got, want) expect_(what, (long long)(got), (long long)(want))

/* ---- the backend: it keeps what it is given ---- */
static char *g_src[512];
static int g_nsh;
static gfx_layout_desc g_lay[64];
static int g_nlay;
static gfx_pipeline_desc g_pd[256];
static int g_npd;
static gfx_texture_desc g_td[64];
static int g_ntd;
static gfx_view_desc g_vd[64];
static int g_nvd;
static struct { gfx_buffer b; size_t off, size; gfx_view v; gfx_sampler s; } g_bind[GFX_RES_KINDS][256];
static gfx_draw_desc g_dd;
static int g_ndraw, g_nstream, g_nbufup, g_ncopy, g_nbcopy, g_nmips, g_nbread, g_ntread, g_tread_row;
static struct { int kind; size_t size, align, off; } g_stream;
static size_t g_ring;
static gfx_view g_tv[GFX_MAX_TARGETS], g_tdepth;
static int g_ntv;
static unsigned g_clear;
static gfx_pipeline g_pipe;

static void s_caps(gfx_caps *c) {
    memset(c, 0, sizeof *c);
    c->name = "stub", c->lang = g_vk ? GFX_LANG_GLSL_VK450 : GFX_LANG_GLSL_ES300;
    c->lang11 = g_vk ? GFX_LANG_GLSL_VK450 : GFX_LANG_GLSL_ES320;
    c->flip_y = 1, c->z_minus1 = !g_vk, c->max_texture = 16384, c->max_targets = 4, c->write_mask_each = c->blend_each = 1;
    c->sampled = c->target = ~0ull, c->views = 1, c->geometry = c->compute = c->storage = 1, c->uniform_align = 256;
    c->wireframe = c->depth_clamp = c->depth_bias_clamp = 1;
    c->texel_buffers = 1;
    static const uint16_t within[GFX_RES_KINDS - 1] = { 0, 16, 56, 48 };    /* (as the backends give them) */
    for (int s = 0; s < GFX_STAGES; s++)
        for (int k = 0; k < GFX_RES_KINDS - 1; k++)
            c->binding_base[s][k] = (uint16_t)(g_vk ? 64 * s + within[k] : k == 0 ? 14 * s : k == 1 ? 16 * s : 8 * s);
}
static gfx_texture s_tex(const gfx_texture_desc *d) { g_td[g_ntd & 63] = *d; return (gfx_texture)++g_ntd; }
static void s_upload(gfx_texture t, int l, int z, int x, int y, int w, int h, const void *p, int r) {
    (void)t, (void)l, (void)z, (void)x, (void)y, (void)w, (void)h, (void)p, (void)r;
}
static void s_texdel(gfx_texture t) { (void)t; }
static gfx_buffer g_nbuf = 100;
static gfx_buffer s_buf_use(unsigned use, size_t size, const void *d) { (void)use, (void)size, (void)d; return ++g_nbuf; }
static void s_bufup(gfx_buffer b, size_t o, size_t s, const void *d) { (void)b, (void)o, (void)s, (void)d; g_nbufup++; }
static void s_bufdel(gfx_buffer b) { (void)b; }
static void s_stream(gfx_buffer_kind k, const void *d, size_t s, size_t a, gfx_buffer *b, size_t *o) {
    (void)d;
    g_ring = (g_ring + a - 1) / a * a, *o = g_ring, g_ring += s, *b = 900 + (gfx_buffer)k;
    g_nstream++, g_stream.kind = (int)k, g_stream.size = s, g_stream.align = a, g_stream.off = *o;
}
static gfx_shader s_shader(gfx_stage st, const char *src) { (void)st; if (g_nsh >= 512) return 0; g_src[g_nsh] = strdup(src); return (gfx_shader)++g_nsh; }
static void s_shdel(gfx_shader s) { (void)s; }
static gfx_pipeline s_pipe(const gfx_pipeline_desc *d) { if (g_npd >= 256) return 0; g_pd[g_npd] = *d; return (gfx_pipeline)++g_npd; }
static gfx_layout s_layout(const gfx_layout_desc *d) { if (g_nlay >= 64) return 0; g_lay[g_nlay] = *d; return (gfx_layout)++g_nlay; }
static gfx_view s_view(const gfx_view_desc *d) { g_vd[g_nvd & 63] = *d; return (gfx_view)++g_nvd; }
static void s_viewdel(gfx_view v) { (void)v; }
static void s_uniform(int i, gfx_buffer b, size_t o, size_t s) { if (i >= 0 && i < 256) g_bind[GFX_RES_UNIFORM][i].b = b, g_bind[GFX_RES_UNIFORM][i].off = o, g_bind[GFX_RES_UNIFORM][i].size = s; }
static void s_sampled(int i, gfx_view v, const gfx_sampler *s) { if (i >= 0 && i < 256) g_bind[GFX_RES_SAMPLED][i].v = v, g_bind[GFX_RES_SAMPLED][i].s = *s; }
static void s_storage(int i, gfx_buffer b, size_t o, size_t s) { if (i >= 0 && i < 256) g_bind[GFX_RES_STORAGE][i].b = b, g_bind[GFX_RES_STORAGE][i].off = o, g_bind[GFX_RES_STORAGE][i].size = s; }
static void s_image(int i, gfx_view v) { if (i >= 0 && i < 256) g_bind[GFX_RES_IMAGE][i].v = v; }
static gfx_pipeline s_compute(gfx_shader cs, gfx_layout l) { (void)cs, (void)l; return 77; }
static void s_dispatch(gfx_pipeline p, uint32_t x, uint32_t y, uint32_t z) { (void)p, (void)x, (void)y, (void)z; }
static void s_tviews(const gfx_view *c, int n, gfx_view d) {
    memset(g_tv, 0, sizeof g_tv);
    for (int i = 0; i < n && i < GFX_MAX_TARGETS; i++) g_tv[i] = c[i];
    g_ntv = n, g_tdepth = d;
}
static void s_vp(int x, int y, int w, int h, float a, float b) { (void)x, (void)y, (void)w, (void)h, (void)a, (void)b; }
static void s_sc(int on, int x, int y, int w, int h) { (void)on, (void)x, (void)y, (void)w, (void)h; }
static void s_bc(const float c[4]) { (void)c; }
static void s_ref(unsigned r) { (void)r; }
static void s_setpipe(gfx_pipeline p) { g_pipe = p; }
static void s_draw(const gfx_draw_desc *d) { g_dd = *d, g_ndraw++; }
static void s_clear(unsigned f, const float c[4], float z, unsigned s, int x, int y, int w, int h) {
    (void)c, (void)z, (void)s, (void)x, (void)y, (void)w, (void)h;
    g_clear = f;
}
static void s_copy(gfx_texture a, int b, int c, int d, int e, gfx_texture f, int g, int h, int i, int j, int k, int l) {
    (void)a, (void)b, (void)c, (void)d, (void)e, (void)f, (void)g, (void)h, (void)i, (void)j, (void)k, (void)l;
    g_ncopy++;
}
static void s_present(gfx_texture t, int w, int h, int v) { (void)t, (void)w, (void)h, (void)v; }
static void s_bcopy(gfx_buffer a, size_t b, gfx_buffer c, size_t d, size_t e) { (void)a, (void)b, (void)c, (void)d, (void)e; g_nbcopy++; }
static void s_mips(gfx_texture t) { (void)t; g_nmips++; }
static int s_tread(gfx_texture t, int l, int z, int x, int y, int w, int h, void *o, int r) {
    (void)t, (void)l, (void)z, (void)x, (void)y, (void)w, (void)h, (void)o;
    g_ntread++, g_tread_row = r;
    return 0;
}
static int s_bread(gfx_buffer b, size_t o, size_t s, void *out) { (void)b, (void)o; memset(out, 7, s); g_nbread++; return 0; }
static gfx_view g_cleared;
static uint32_t g_clear_bits[4];
static struct { gfx_buffer b; size_t off, size; uint32_t word; } g_fill;
static void s_clear_image(gfx_view v, const uint32_t bits[4]) { g_cleared = v, memcpy(g_clear_bits, bits, 16); }
static void s_fill(gfx_buffer b, size_t o, size_t s, uint32_t w) { g_fill.b = b, g_fill.off = o, g_fill.size = s, g_fill.word = w; }
static const char *s_err(void) { return ""; }
static const gfx_backend g_stub = {
    .caps = s_caps, .texture_create = s_tex, .texture_upload = s_upload, .texture_destroy = s_texdel,
    .buffer_update = s_bufup, .buffer_destroy = s_bufdel, .stream = s_stream, .shader_create = s_shader, .shader_destroy = s_shdel,
    .pipeline_create = s_pipe, .set_viewport = s_vp, .set_scissor = s_sc, .set_blend_color = s_bc, .set_stencil_ref = s_ref,
    .set_pipeline = s_setpipe, .draw = s_draw, .clear = s_clear, .present = s_present, .last_error = s_err,
    .buffer_create_use = s_buf_use, .layout_create = s_layout, .view_create = s_view, .view_destroy = s_viewdel,
    .bind_uniform = s_uniform, .bind_sampled = s_sampled, .bind_storage = s_storage, .bind_image = s_image,
    .compute_create = s_compute, .dispatch = s_dispatch, .set_target_views = s_tviews, .texture_copy = s_copy,
    .buffer_copy = s_bcopy, .generate_mips = s_mips, .texture_read_raw = s_tread, .buffer_read = s_bread,
    .clear_image = s_clear_image, .fill_buffer = s_fill,
};

/* ---- the guest's side ---- */
static d3d11_shader *load(const char *dir, const char *name) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL  cannot read %s\n", path); exit(1); }
    d3d11_shader *s = calloc(1, sizeof *s);
    s->blob = malloc(1 << 16);
    s->size = fread(s->blob, 1, 1 << 16, f);
    fclose(f);
    if (d3d11d_shader_create(s)) { printf("FAIL  %s does not parse\n", name); exit(1); }
    return s;
}
static d3d11_resource *buffer(uint32_t usage, uint32_t bind, uint32_t size) {
    d3d11_resource *r = calloc(1, sizeof *r);
    r->dim = D3D11_DIM_BUFFER, r->usage = usage, r->bind = bind, r->size = size;
    if (usage == D3D11_USAGE_DYNAMIC_) r->mem = calloc(1, size);
    if (d3d11d_resource_create(r, NULL)) { printf("FAIL  a buffer\n"); bad = 1; }
    return r;
}
static d3d11_resource *texture(uint32_t fmt, uint32_t bind, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers, uint32_t misc) {
    d3d11_resource *r = calloc(1, sizeof *r);
    r->dim = D3D11_DIM_TEXTURE2D, r->fmt = fmt, r->bind = bind, r->w = w, r->h = h, r->levels = levels, r->layers = layers, r->misc = misc;
    r->samples = 1;
    if (d3d11d_resource_create(r, NULL)) { printf("FAIL  a texture of format %u\n", fmt); bad = 1; }
    return r;
}
static d3d11_view *view(int kind, d3d11_resource *r, uint32_t fmt, int vtype) {
    d3d11_view *v = calloc(1, sizeof *v);
    v->kind = kind, v->res = r, v->fmt = fmt, v->vtype = vtype;
    if (d3d11d_view_create(v)) { printf("FAIL  a view of format %u\n", fmt); bad = 1; }
    return v;
}
static const char *source(gfx_shader h) { return h >= 1 && (int)h <= g_nsh ? g_src[h - 1] : ""; }
static const gfx_resource *find(const gfx_layout_desc *d, int binding, int kind) {
    for (int i = 0; i < d->n; i++) if (d->r[i].binding == binding && d->r[i].kind == kind) return &d->r[i];
    return NULL;
}
static int base(int stage, int kind) { gfx_caps c; s_caps(&c); return c.binding_base[stage][kind - 1]; }

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "drawtest OUTDIR DXBCDIR HEREDIR LANG\n"); return 2; }
    const char *out = argv[1], *dx = argv[2], *here = argv[3];
    g_vk = atoi(argv[4]);
    if (d3d11d_use(&g_stub)) { printf("FAIL  the stub is not taken\n"); return 1; }

    /* ---- resources and views: formats as gfx makes them ---- */
    d3d11_resource *depth = texture(DXGI_FMT_R24G8_TYPELESS, D3D11_BIND_DEPTH_STENCIL_ | D3D11_BIND_SHADER_RESOURCE_, 640, 360, 1, 1, 0);
    gfx_texture_desc *td = &g_td[(depth->tex - 1) & 63];
    EXPECT("a typeless depth texture's format", td->fmt, GFX_FMT_D24S8);
    EXPECT("its uses", td->use, GFX_USE_DEPTH | GFX_USE_SAMPLED);
    d3d11_resource *rt0 = texture(DXGI_FMT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET_ | D3D11_BIND_SHADER_RESOURCE_, 640, 360, 1, 1, 0);
    td = &g_td[(rt0->tex - 1) & 63];
    EXPECT("a typeless target's format", td->fmt, GFX_FMT_RGBA8);
    EXPECT("its uses (views of other formats)", td->use, GFX_USE_TARGET | GFX_USE_SAMPLED | GFX_USE_VIEWS);
    d3d11_resource *rt1 = texture(DXGI_FMT_R16G16B16A16_FLOAT, D3D11_BIND_RENDER_TARGET_, 640, 360, 1, 1, 0);
    d3d11_resource *albedo = texture(DXGI_FMT_BC1_UNORM_SRGB, D3D11_BIND_SHADER_RESOURCE_, 256, 256, 9, 1, 0);
    d3d11_resource *arr = texture(DXGI_FMT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE_, 64, 64, 1, 4, 0);
    EXPECT("an array's layers", g_td[(arr->tex - 1) & 63].layers, 4);
    d3d11_resource *cube = texture(DXGI_FMT_B8G8R8X8_UNORM, D3D11_BIND_SHADER_RESOURCE_, 64, 64, 7, 12, D3D11_MISC_TEXTURECUBE_);
    td = &g_td[(cube->tex - 1) & 63];
    EXPECT("a cube array's type", td->type, GFX_TEX_CUBE);
    EXPECT("its layers", td->layers, 12);
    EXPECT("an X8 format's alpha", td->swizzle[3], GFX_SWZ_ONE);
    EXPECT("BGRX's format", td->fmt, GFX_FMT_BGRA8);
    d3d11_view *dsv = view(D3D11V_DSV, depth, DXGI_FMT_D24_UNORM_S8_UINT, GFX_VIEW_2D);
    d3d11_view *dsrv = view(D3D11V_SRV, depth, DXGI_FMT_R24_UNORM_X8_TYPELESS, GFX_VIEW_2D);
    EXPECT("a view of depth: the texture's own format", g_vd[(dsrv->hw - 1) & 63].fmt, GFX_FMT_NONE);
    d3d11_view *rtv0 = view(D3D11V_RTV, rt0, DXGI_FMT_R8G8B8A8_UNORM_SRGB, GFX_VIEW_2D);
    EXPECT("an sRGB view of a typeless target", g_vd[(rtv0->hw - 1) & 63].fmt, GFX_FMT_RGBA8_SRGB);
    d3d11_view *rtv1 = view(D3D11V_RTV, rt1, 0, GFX_VIEW_2D);
    d3d11_view *salb = view(D3D11V_SRV, albedo, 0, GFX_VIEW_2D);
    d3d11_view *sarr = view(D3D11V_SRV, arr, 0, GFX_VIEW_2D_ARRAY);
    d3d11_view *scube = view(D3D11V_SRV, cube, 0, GFX_VIEW_CUBE);

    /* ---- states ---- */
    D3D11_SAMPLER_DESC_ sd = { 0x15, 1, 1, 1, 0.0f, 1, 0, { 0 }, -3.4e38f, 3.4e38f };
    d3d11_sampler lin, shadow, aniso;
    d3d11d_sampler_decode(&lin, &sd);
    EXPECT("a linear sampler's filters", lin.s.min + lin.s.mag * 2 + lin.s.mip * 4, 1 + 2 + 4 * GFX_MIP_LINEAR);
    EXPECT("no level limits by default", lin.s.lod_limits, 0);
    sd.Filter = 0x94, sd.ComparisonFunc = 4, sd.AddressU = sd.AddressV = sd.AddressW = 3;
    d3d11d_sampler_decode(&shadow, &sd);
    EXPECT("a comparison sampler", shadow.s.compare, 1 + GFX_CMP_LEQUAL);
    EXPECT("its mip filter", shadow.s.mip, GFX_MIP_NEAREST);
    D3D11_SAMPLER_DESC_ ad = { 0xD5, 4, 4, 4, 0.5f, 8, 4, { 1, 1, 1, 1 }, 2.0f, 5.0f };
    d3d11d_sampler_decode(&aniso, &ad);
    EXPECT("anisotropy", aniso.s.aniso, 8);
    EXPECT("a white border", aniso.s.border, GFX_BORDER_WHITE);
    EXPECT("level limits", aniso.s.lod_limits * 100 + (int)aniso.s.min_lod * 10 + (int)aniso.s.max_lod, 125);

    /* ---- a draw: vs_basic + ps_flow, indexed, two targets and depth ---- */
    d3d11_shader *vs = load(dx, "vs_basic.vs_5_0.cso"), *ps = load(dx, "ps_flow.ps_5_0.cso");
    static d3d11_input_layout il = { 4, { { "POSITION", 0, DXGI_FMT_R32G32B32_FLOAT, 0, ~0u, 0, 0 },
                                          { "NORMAL", 0, DXGI_FMT_R32G32B32_FLOAT, 0, ~0u, 0, 0 },
                                          { "texcoord", 0, DXGI_FMT_R32G32_FLOAT, 0, ~0u, 0, 0 },
                                          { "BLENDINDICES", 0, DXGI_FMT_R8G8B8A8_UINT, 0, ~0u, 0, 0 } } };
    EXPECT("an input layout of vertex data", d3d11d_layout_resolve(&il), 0);
    EXPECT("TEXCOORD's offset, appended", il.e[2].offset, 24);
    EXPECT("BLENDINDICES' offset", il.e[3].offset, 32);
    d3d11_resource *vb = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_VERTEX_BUFFER_, 36 * 1000);
    d3d11_resource *ib = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_INDEX_BUFFER_, 2 * 3000);
    d3d11_resource *cb0 = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_CONSTANT_BUFFER_, 1024);
    d3d11_resource *cb1 = buffer(D3D11_USAGE_DYNAMIC_, D3D11_BIND_CONSTANT_BUFFER_, 256);
    static d3d11_state st;
    st.il = &il, st.topology = D3D11_TOPO_TRIANGLELIST;
    st.vb[0].b = vb, st.vb[0].stride = 36, st.vb[0].offset = 72;
    st.ib = ib, st.ib_fmt = DXGI_FMT_R16_UINT, st.ib_offset = 8;
    st.sh[D3D11S_VS] = vs, st.sh[D3D11S_PS] = ps;
    st.cb[D3D11S_VS][0].b = cb0, st.cb[D3D11S_PS][1].b = cb1;
    st.srv[D3D11S_PS][0] = salb, st.srv[D3D11S_PS][1] = sarr, st.srv[D3D11S_PS][2] = scube, st.srv[D3D11S_PS][3] = dsrv;
    st.smp[D3D11S_PS][0] = &lin, st.smp[D3D11S_PS][1] = &shadow;
    st.rtv[0] = rtv0, st.rtv[1] = rtv1, st.nrtv = 2, st.dsv = dsv;
    st.nvp = 1, st.vp[0].w = 640, st.vp[0].h = 360, st.vp[0].zmax = 1;
    d3d11_call call = { 1, 300, 0, 6, 10, 0 };
    d3d11d_draw(&st, &call);
    EXPECT("draws made", g_ndraw, 1);
    const gfx_pipeline_desc *pd = &g_pd[g_npd - 1];
    EXPECT("attributes", pd->nattribs, 4);
    EXPECT("BLENDINDICES read as integers", pd->attrib[3].format, GFX_VF_UBYTE4I);
    EXPECT("its location: its register", pd->attrib[3].location, vs->sh.in[3].reg);
    EXPECT("the stride", pd->stride[0], 36);
    EXPECT("targets", pd->ntargets, 2);
    EXPECT("target 0's format, as viewed", pd->color_fmt[0], GFX_FMT_RGBA8_SRGB);
    EXPECT("target 1's format", pd->color_fmt[1], GFX_FMT_RGBA16F);
    EXPECT("the depth format", pd->depth_fmt, GFX_FMT_D24S8);
    EXPECT("the default depth test", pd->depth_test * 10 + pd->depth_func, 10 + GFX_CMP_LESS);
    EXPECT("the default culling (back faces: counter-clockwise)", pd->cull, GFX_CULL_CCW);
    EXPECT("every channel written", pd->write_mask[0] + pd->write_mask[1], 30);
    const gfx_layout_desc *ld = &g_lay[g_nlay - 1];
    const gfx_resource *r = find(ld, base(GFX_STAGE_VERTEX, GFX_RES_UNIFORM), GFX_RES_UNIFORM);
    EXPECT("the vertex stage's b0 in the layout", r && r->stages == 1u << GFX_STAGE_VERTEX, 1);
    r = find(ld, base(GFX_STAGE_FRAGMENT, GFX_RES_UNIFORM) + 1, GFX_RES_UNIFORM);
    EXPECT("the pixel stage's b1", r && r->stages == 1u << GFX_STAGE_FRAGMENT, 1);
    int shadows = 0, arrays = 0, cubes = 0, sampled = 0;
    for (int i = 0; i < ld->n; i++)
        if (ld->r[i].kind == GFX_RES_SAMPLED)
            sampled++, shadows += ld->r[i].shadow, arrays += ld->r[i].dim == GFX_VIEW_2D_ARRAY, cubes += ld->r[i].dim == GFX_VIEW_CUBE;
    EXPECT("a compared pair", shadows, 1);
    EXPECT("an array pair", arrays, 1);
    EXPECT("a cube pair", cubes, 1);
    int b0 = base(GFX_STAGE_VERTEX, GFX_RES_UNIFORM), b1 = base(GFX_STAGE_FRAGMENT, GFX_RES_UNIFORM) + 1;
    EXPECT("b0 bound: the buffer", g_bind[GFX_RES_UNIFORM][b0].b, cb0->buf);
    EXPECT("b0's size", g_bind[GFX_RES_UNIFORM][b0].size, 1024);
    EXPECT("b1 (dynamic) bound from the uniform ring", g_bind[GFX_RES_UNIFORM][b1].b, 900 + GFX_BUF_UNIFORM);
    EXPECT("its place, aligned", g_bind[GFX_RES_UNIFORM][b1].off % 256, 0);
    int pairs_bound = 0;
    for (int i = 0; i < sampled; i++) pairs_bound += g_bind[GFX_RES_SAMPLED][base(GFX_STAGE_FRAGMENT, GFX_RES_SAMPLED) + i].v != 0;
    EXPECT("every pair bound", pairs_bound, sampled);
    EXPECT("16-bit indices", g_dd.index_size, 2);
    EXPECT("the first index's place", g_dd.ib_offset, 8 + 6 * 2);
    EXPECT("the base vertex moves the stream", g_dd.vb_offset[0], 72 + 10 * 36);
    EXPECT("indices drawn", g_dd.count, 300);
    EXPECT("target views", g_ntv * 100 + (g_tv[0] == rtv0->hw) * 10 + (g_tdepth == dsv->hw), 211);
    int streams = g_nstream;
    d3d11d_draw(&st, &call);
    EXPECT("a dynamic buffer unchanged is not sent again in a frame", g_nstream, streams);
    EXPECT("the same pipeline found again", g_npd, 1);
    d3d11d_buffer_mapped(cb1);
    d3d11d_draw(&st, &call);
    EXPECT("written again: sent again", g_nstream, streams + 1);
    d3d11d_present(NULL, 1);
    d3d11d_draw(&st, &call);
    EXPECT("a new frame: sent again", g_nstream, streams + 2);

    /* ---- the same with every state of its own ---- */
    D3D11_RASTERIZER_DESC_ rd = { 2, 3, 1, 100, 0.01f, 1.5f, 0, 1, 0, 0 };
    D3D11_DEPTH_STENCIL_DESC_ zd = { 1, 0, 4, 1, 0xF0, 0x0F, { 0, 0 }, { 1, 7, 3, 3 }, { 2, 1, 1, 8 } };
    D3D11_BLEND_DESC_ bd;
    memset(&bd, 0, sizeof bd);
    bd.IndependentBlendEnable = 1;
    bd.RenderTarget[0] = (D3D11_RT_BLEND_DESC_){ 1, 5, 6, 1, 2, 1, 1, 15, { 0 } };
    bd.RenderTarget[1] = (D3D11_RT_BLEND_DESC_){ 1, 2, 2, 1, 2, 2, 5, 7, { 0 } };
    d3d11_raster rs;
    d3d11_depth ds;
    d3d11_blend bs;
    d3d11d_raster_decode(&rs, &rd), d3d11d_depth_decode(&ds, &zd), d3d11d_blend_decode(&bs, &bd);
    st.rs = &rs, st.ds = &ds, st.bs = &bs;
    d3d11d_draw(&st, &call);
    pd = &g_pd[g_npd - 1];
    EXPECT("back faces culled, the front counter-clockwise: clockwise culled", pd->cull, GFX_CULL_CW);
    EXPECT("the edges alone", pd->fill, 1);
    EXPECT("depth not clipped: clamped", pd->depth_clamp, 1);
    EXPECT("depth bias", (int)pd->depth_bias * 10 + (int)(pd->depth_bias_slope * 2), 1003);
    EXPECT("its clamp", pd->depth_bias_clamp == 0.01f, 1);
    EXPECT("depth tested, not written", pd->depth_test * 10 + pd->depth_write, 10);
    EXPECT("LESS_EQUAL", pd->depth_func, GFX_CMP_LEQUAL);
    EXPECT("stencil on", pd->stencil, 1);
    EXPECT("the clockwise faces take Direct3D's back face", pd->front.func * 10 + pd->front.fail, GFX_CMP_ALWAYS * 10 + GFX_STENCIL_ZERO);
    EXPECT("the counter-clockwise take its front", pd->back.zfail * 10 + pd->back.pass, GFX_STENCIL_INCR * 10 + GFX_STENCIL_REPLACE);
    EXPECT("stencil masks", pd->stencil_read * 1000 + pd->stencil_write, 0xF0 * 1000 + 0x0F);
    EXPECT("target 0 blends source alpha", pd->blend * 100 + pd->src * 10 + pd->dst, 100 + GFX_BLEND_SRC_ALPHA * 10 + GFX_BLEND_INV_SRC_ALPHA);
    EXPECT("each target its own", pd->blend_each, 1);
    EXPECT("target 1 adds", pd->more[0].blend * 100 + pd->more[0].src * 10 + pd->more[0].dst, 100 + GFX_BLEND_ONE * 10 + GFX_BLEND_ONE);
    EXPECT("target 1's alpha takes the larger", pd->more[0].op_a, GFX_BLENDOP_MAX);
    EXPECT("target 1's write mask", pd->write_mask[1], 7);
    st.rs = NULL, st.ds = NULL, st.bs = NULL;

    /* ---- depth alone: no pixel shader, no colour target ---- */
    static d3d11_state zs;
    zs = st;
    zs.sh[D3D11S_PS] = NULL, zs.nrtv = 0, zs.rtv[0] = zs.rtv[1] = NULL;
    d3d11d_draw(&zs, &call);
    pd = &g_pd[g_npd - 1];
    EXPECT("no colour targets", pd->ntargets, 0);
    EXPECT("a fragment shader that does nothing", strstr(source(pd->fs), "void main() {}") != NULL, 1);
    EXPECT("depth drawn", pd->depth_fmt, GFX_FMT_D24S8);

    /* ---- vs_gs + gs_quad + ps_simple: points made quads, instanced, colour B, G, R, A ---- */
    d3d11_shader *vg = load(here, "vs_gs.vs_5_0.cso"), *gs = load(dx, "gs_quad.gs_5_0.cso"), *pss = load(here, "ps_simple.ps_5_0.cso");
    static d3d11_input_layout il2 = { 3, { { "POSITION", 0, DXGI_FMT_R32G32B32_FLOAT, 0, 0, 0, 0 },
                                           { "COLOR", 0, DXGI_FMT_B8G8R8A8_UNORM, 0, 12, 0, 0 },
                                           { "INSTOFS", 0, DXGI_FMT_R32G32B32A32_FLOAT, 1, 0, 1, 1 } } };
    d3d11_resource *vb2 = buffer(D3D11_USAGE_DYNAMIC_, D3D11_BIND_VERTEX_BUFFER_, 16 * 100);
    d3d11_resource *inst = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_VERTEX_BUFFER_, 16 * 64);
    d3d11_resource *cbg = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_CONSTANT_BUFFER_, 80);
    d3d11_resource *cbp = buffer(D3D11_USAGE_DYNAMIC_, D3D11_BIND_CONSTANT_BUFFER_, 16);
    static d3d11_state gst;
    gst.il = &il2, gst.topology = D3D11_TOPO_POINTLIST;
    gst.vb[0].b = vb2, gst.vb[0].stride = 16, gst.vb[1].b = inst, gst.vb[1].stride = 16;
    gst.sh[D3D11S_VS] = vg, gst.sh[D3D11S_GS] = gs, gst.sh[D3D11S_PS] = pss;
    gst.cb[D3D11S_GS][0].b = cbg, gst.cb[D3D11S_PS][2].b = cbp;
    gst.srv[D3D11S_PS][0] = salb, gst.smp[D3D11S_PS][0] = &aniso;
    gst.rtv[0] = rtv1, gst.nrtv = 1;
    d3d11_call pts = { 0, 100, 7, 0, 0, 5 };
    d3d11d_draw(&gst, &pts);
    pd = &g_pd[g_npd - 1];
    EXPECT("a geometry shader in the pipeline", pd->gs != 0, 1);
    EXPECT("points", pd->topology, GFX_TOPO_POINTS);
    EXPECT("slot 1 per instance", pd->per_instance, 2);
    EXPECT("the first instance moves slot 1", g_dd.vb_offset[1], 5 * 16);
    EXPECT("slot 0 (dynamic) from the vertex ring", g_dd.vb[0], 900 + GFX_BUF_VERTEX);
    EXPECT("instances", g_dd.instances, 7);
    EXPECT("the colour read B, G, R, A", strstr(source(pd->vs), ".zyxw") != NULL, 1);
    const gfx_layout_desc *gl = &g_lay[g_nlay - 1];
    r = find(gl, base(GFX_STAGE_GEOMETRY, GFX_RES_UNIFORM), GFX_RES_UNIFORM);
    EXPECT("the geometry stage's b0 in the layout", r && r->stages == 1u << GFX_STAGE_GEOMETRY, 1);
    EXPECT("its sampler as decoded", g_bind[GFX_RES_SAMPLED][base(GFX_STAGE_FRAGMENT, GFX_RES_SAMPLED)].s.aniso, 8);

    /* ---- clears and copies ---- */
    static const float black[4];
    d3d11d_clear_rtv(rtv0, black);
    EXPECT("a target cleared", g_clear * 10 + g_ntv, GFX_CLEAR_COLOR * 10 + 1);
    d3d11d_clear_dsv(dsv, D3D11_CLEAR_DEPTH_ | D3D11_CLEAR_STENCIL_, 1.0f, 0);
    EXPECT("depth and stencil cleared", g_clear * 10 + (g_tdepth == dsv->hw), (GFX_CLEAR_DEPTH | GFX_CLEAR_STENCIL) * 10 + 1);
    uint32_t box[6] = { 0, 0, 0, 16, 16, 1 };
    d3d11d_copy(rt1, 0, 4, 4, 0, arr, 2, box);
    EXPECT("a texture copy", g_ncopy, 1);
    d3d11_resource *gpu1 = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_SHADER_RESOURCE_, 256);
    d3d11_resource *gpu2 = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_SHADER_RESOURCE_, 256);
    d3d11_resource *stg = buffer(D3D11_USAGE_STAGING_, 0, 256);
    stg->mem = calloc(1, 256);
    d3d11d_copy(gpu2, 0, 0, 0, 0, gpu1, 0, NULL);
    EXPECT("a buffer copied on the GPU", g_nbcopy, 1);
    uint32_t bbox[6] = { 16, 0, 0, 48, 1, 1 };
    d3d11d_copy(stg, 0, 8, 0, 0, gpu1, 0, bbox);
    EXPECT("a buffer read back into a staging one", g_nbread * 1000 + stg->mem[8] * 10 + stg->mem[40] + stg->mem[7], 1070);
    d3d11d_generate_mips(albedo);
    EXPECT("GenerateMips", g_nmips, 1);
    static uint8_t back[640 * 360 * 4];
    EXPECT("a target read back", d3d11d_texture_read(rt0, 0, NULL, back, 640 * 4, 640 * 360 * 4), 0);
    EXPECT("its rows", g_ntread * 10000 + g_tread_row, 10000 + 640 * 4);

    /* ---- typed buffers: a compute shader reading texels and writing image buffers ---- */
    d3d11_shader *cs = load(dx, "cs_typed.cs_5_0.cso");
    d3d11_resource *tb = buffer(D3D11_USAGE_DEFAULT_, D3D11_BIND_SHADER_RESOURCE_ | D3D11_BIND_UNORDERED_ACCESS_, 4096);
    d3d11_view *tv[4];
    static const uint32_t tfmt[4] = { DXGI_FMT_R32G32B32A32_FLOAT, DXGI_FMT_R32_UINT, DXGI_FMT_R32G32B32A32_FLOAT, DXGI_FMT_R32_UINT };
    for (int i = 0; i < 4; i++) {
        tv[i] = calloc(1, sizeof *tv[i]);
        tv[i]->kind = i < 2 ? D3D11V_SRV : D3D11V_UAV, tv[i]->res = tb, tv[i]->fmt = tfmt[i], tv[i]->first_elem = 2, tv[i]->elems = 16;
        EXPECT("a typed view of a buffer", d3d11d_view_create(tv[i]), 0);
    }
    const gfx_view_desc *bv = &g_vd[(tv[0]->hw - 1) & 63];
    EXPECT("a texel view", bv->type, GFX_VIEW_BUFFER);
    EXPECT("its range", (long long)bv->offset * 10000 + (long long)bv->size, 32 * 10000 + 256);
    EXPECT("its format", bv->fmt, GFX_FMT_RGBA32F);
    static d3d11_state cst;
    cst.sh[D3D11S_CS] = cs;
    cst.srv[D3D11S_CS][0] = tv[0], cst.srv[D3D11S_CS][1] = tv[1], cst.cs_uav[0] = tv[2], cst.cs_uav[1] = tv[3];
    d3d11d_dispatch(&cst, 4, 1, 1);
    const gfx_layout_desc *cl = &g_lay[g_nlay - 1];
    int texels = 0, images = 0, uints = 0;
    for (int i = 0; i < cl->n; i++) {
        if (cl->r[i].dim != GFX_VIEW_BUFFER) continue;
        texels += cl->r[i].kind == GFX_RES_SAMPLED, images += cl->r[i].kind == GFX_RES_IMAGE;
        uints += cl->r[i].kind == GFX_RES_IMAGE && cl->r[i].integer == 2;
    }
    EXPECT("two texel buffers read", texels, 2);
    EXPECT("two image buffers written", images, 2);
    EXPECT("the counts', uint", uints, 1);
    EXPECT("RWBuffer u0 bound", g_bind[GFX_RES_IMAGE][base(GFX_STAGE_COMPUTE, GFX_RES_IMAGE)].v, tv[2]->hw);

    /* ---- ClearUnorderedAccessView: a texture view's texels, a raw buffer view's range ---- */
    d3d11_resource *ut = texture(DXGI_FMT_R32G32B32A32_FLOAT, D3D11_BIND_UNORDERED_ACCESS_, 32, 32, 1, 1, 0);
    d3d11_view *uv = view(D3D11V_UAV, ut, 0, GFX_VIEW_2D);
    static const uint32_t four[4] = { 1, 2, 3, 4 };
    d3d11d_clear_uav(uv, four);
    EXPECT("an image view cleared", g_cleared == uv->hw && g_clear_bits[3] == 4, 1);
    d3d11_view *rawv = calloc(1, sizeof *rawv);
    rawv->kind = D3D11V_UAV, rawv->res = tb, rawv->raw = 1, rawv->first_elem = 8, rawv->elems = 64;
    d3d11d_view_create(rawv);
    d3d11d_clear_uav(rawv, four);
    EXPECT("a raw buffer's range filled", g_fill.b == tb->buf && g_fill.off == 32 && g_fill.size == 256 && g_fill.word == 1, 1);

    /* ---- every pipeline's stages, for glslangValidator ---- */
    for (int i = 0; i < g_npd; i++) {
        const gfx_shader st3[3] = { g_pd[i].vs, g_pd[i].gs, g_pd[i].fs };
        static const char *const ext[3] = { "vert", "geom", "frag" };
        for (int k = 0; k < 3; k++) {
            if (!st3[k]) continue;
            char path[512];
            snprintf(path, sizeof path, "%s/p%03d.%s", out, i, ext[k]);
            FILE *f = fopen(path, "w");
            if (f) fputs(source(st3[k]), f), fclose(f);
        }
    }
    printf("%s   %d pipelines, %d layouts, %d shaders (%s)\n", bad ? "FAIL" : "ok", g_npd, g_nlay, g_nsh, g_vk ? "Vulkan" : "OpenGL ES");
    return bad;
}
