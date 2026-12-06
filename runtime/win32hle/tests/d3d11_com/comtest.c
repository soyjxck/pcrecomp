/* comtest VSFILE PSFILE: Direct3D 11 and DXGI as a guest calls them, through each object's vtable,
 * drawn by d3d11_draw.c into a backend that keeps what it is given. Every call is made on a guest
 * stack of the test's own and the stack must be where it was after it: each method takes off as
 * many arguments as the SDK's headers give it (d3d11_vtables.h), the ones done here and the ones
 * that only say they are not. Then: a device and its DXGI face, the adapter, the factory, a swap
 * chain and its back buffer, buffers, shaders, an input layout, a texture and its view, states
 * found again by content, a draw, a dynamic constant buffer mapped, a present, the Get methods,
 * a query, format support, display modes, and a bound buffer released (freed once unbound). */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "host.h"
#include "d3d11_priv.h"
#include "d3d11_vtables.h"

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;
static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL  %s\n", what); fails++; } }

/* ---- the backend: it keeps what it is given ---- */
static int g_ndraw, g_npresent, g_nstream, g_nbufdel, g_ntv;
static gfx_texture g_presented;
static gfx_pipeline_desc g_pd;
static uint32_t g_ntex, g_nbuf = 100, g_nview, g_nsh, g_npipe, g_nlay;
static int s_open(const gfx_open_desc *d) { (void)d; return 0; }
static void s_caps(gfx_caps *c) {
    memset(c, 0, sizeof *c);
    c->name = "stub", c->lang = GFX_LANG_GLSL_VK450, c->lang11 = GFX_LANG_GLSL_VK450, c->flip_y = 1, c->max_texture = 16384;
    c->max_targets = 4, c->write_mask_each = c->blend_each = 1, c->sampled = c->target = ~0ull, c->views = 1;
    c->geometry = c->compute = c->storage = 1, c->uniform_align = 256;
    c->texel_buffers = 1;
    for (int s = 0; s < GFX_STAGES; s++)
        for (int k = 0; k < GFX_RES_KINDS - 1; k++) c->binding_base[s][k] = (uint16_t)(64 * s + 16 * k);
}
static void *s_window(void) { return NULL; }
static void s_size(int *w, int *h) { *w = 1280, *h = 720; }
static gfx_texture s_tex(const gfx_texture_desc *d) { (void)d; return ++g_ntex; }
static void s_upload(gfx_texture t, int l, int z, int x, int y, int w, int h, const void *p, int r) {
    (void)t, (void)l, (void)z, (void)x, (void)y, (void)w, (void)h, (void)p, (void)r;
}
static void s_texdel(gfx_texture t) { (void)t; }
static gfx_buffer s_buf_use(unsigned u, size_t s, const void *d) { (void)u, (void)s, (void)d; return ++g_nbuf; }
static void s_bufup(gfx_buffer b, size_t o, size_t s, const void *d) { (void)b, (void)o, (void)s, (void)d; }
static void s_bufdel(gfx_buffer b) { (void)b; g_nbufdel++; }
static void s_stream(gfx_buffer_kind k, const void *d, size_t s, size_t a, gfx_buffer *b, size_t *o) {
    (void)d, (void)s, (void)a;
    *b = 900 + (gfx_buffer)k, *o = 0, g_nstream++;
}
static gfx_shader s_shader(gfx_stage st, const char *src) { (void)st, (void)src; return ++g_nsh; }
static void s_shdel(gfx_shader s) { (void)s; }
static gfx_pipeline s_pipe(const gfx_pipeline_desc *d) { g_pd = *d; return ++g_npipe; }
static void s_pipedel(gfx_pipeline p) { (void)p; }
static gfx_layout s_layout(const gfx_layout_desc *d) { (void)d; return ++g_nlay; }
static gfx_view s_view(const gfx_view_desc *d) { (void)d; return ++g_nview; }
static void s_viewdel(gfx_view v) { (void)v; }
static void s_uniform(int i, gfx_buffer b, size_t o, size_t s) { (void)i, (void)b, (void)o, (void)s; }
static void s_sampled(int i, gfx_view v, const gfx_sampler *s) { (void)i, (void)v, (void)s; }
static void s_storage(int i, gfx_buffer b, size_t o, size_t s) { (void)i, (void)b, (void)o, (void)s; }
static void s_image(int i, gfx_view v) { (void)i, (void)v; }
static void s_tviews(const gfx_view *c, int n, gfx_view d) { (void)c, (void)d; g_ntv = n; }
static void s_vp(int x, int y, int w, int h, float a, float b) { (void)x, (void)y, (void)w, (void)h, (void)a, (void)b; }
static void s_sc(int on, int x, int y, int w, int h) { (void)on, (void)x, (void)y, (void)w, (void)h; }
static void s_bc(const float c[4]) { (void)c; }
static void s_ref(unsigned r) { (void)r; }
static void s_setpipe(gfx_pipeline p) { (void)p; }
static void s_draw(const gfx_draw_desc *d) { (void)d; g_ndraw++; }
static void s_clear(unsigned f, const float c[4], float z, unsigned s, int x, int y, int w, int h) {
    (void)f, (void)c, (void)z, (void)s, (void)x, (void)y, (void)w, (void)h;
}
static void s_present(gfx_texture t, int w, int h, int v) { (void)w, (void)h, (void)v; g_presented = t, g_npresent++; }
static void s_leave(int w) { (void)w; }
static const char *s_err(void) { return ""; }
const gfx_backend gfx_gles = {
    .open = s_open, .caps = s_caps, .window = s_window, .drawable_size = s_size, .texture_create = s_tex,
    .texture_upload = s_upload, .texture_destroy = s_texdel, .buffer_update = s_bufup, .buffer_destroy = s_bufdel,
    .stream = s_stream, .shader_create = s_shader, .shader_destroy = s_shdel, .pipeline_create = s_pipe,
    .pipeline_destroy = s_pipedel, .set_viewport = s_vp, .set_scissor = s_sc, .set_blend_color = s_bc, .set_stencil_ref = s_ref,
    .set_pipeline = s_setpipe, .draw = s_draw, .clear = s_clear, .present = s_present, .leave = s_leave, .last_error = s_err,
    .buffer_create_use = s_buf_use, .layout_create = s_layout, .view_create = s_view, .view_destroy = s_viewdel,
    .bind_uniform = s_uniform, .bind_sampled = s_sampled, .bind_storage = s_storage, .bind_image = s_image,
    .set_target_views = s_tviews,
};
void (*gfx_yield)(void);

/* ---- calls as the guest makes them ---- */
static uint32_t g_stack_top;
/* A call of the shim at va with argc words: the stack must be back where it was. */
static uint32_t call_va(const char *what, uint32_t va, int argc, const uint32_t *a) {
    recomp_func_t f = recomp_lookup_import(va);
    if (!f) { printf("FAIL  %s: no shim\n", what); fails++; return 0x80004005u; }
    g_esp = g_stack_top;
    for (int i = argc - 1; i >= 0; i--) PUSH32(g_esp, a[i]);
    PUSH32(g_esp, 0xDEAD0000u);
    f();
    if (g_esp != g_stack_top) printf("FAIL  %s: the stack moved %d bytes\n", what, (int)(g_esp - g_stack_top)), fails++;
    return g_eax;
}
static uint32_t ecall(const char *name, int argc, ...) {           /* an export */
    uint32_t a[16];
    va_list ap;
    va_start(ap, argc);
    for (int i = 0; i < argc; i++) a[i] = va_arg(ap, uint32_t);
    va_end(ap);
    return call_va(name, hle_resolve(name), argc, a);
}
/* A method, through the object's vtable: its slot found by name in the SDK's order. */
static uint32_t vcall_(uint32_t obj, const com_slot *t, int n, const char *iface, const char *m, int argc, ...) {
    int s = 0;
    while (s < n && strcmp(t[s].name, m)) s++;
    char what[128];
    snprintf(what, sizeof what, "%s::%s", iface, m);
    if (s == n) { printf("FAIL  %s: no such method\n", what); fails++; return 0; }
    if (argc != t[s].slots) { printf("FAIL  %s: the test gives %d words, the method takes %d\n", what, argc, t[s].slots); fails++; }
    if (!obj) { printf("FAIL  %s: no object\n", what); fails++; return 0; }
    uint32_t a[16];
    va_list ap;
    va_start(ap, argc);
    a[0] = obj;
    for (int i = 1; i < argc; i++) a[i] = va_arg(ap, uint32_t);
    va_end(ap);
    return call_va(what, MEM32(MEM32(obj) + 4u * (uint32_t)s), argc, a);
}
#define VC(obj, iface, m, argc, ...) vcall_(obj, vt_##iface, VT_SLOTS(vt_##iface), #iface, m, argc, __VA_ARGS__)
#define VC0(obj, iface, m) vcall_(obj, vt_##iface, VT_SLOTS(vt_##iface), #iface, m, 1)
static uint32_t gmem(size_t n) { void *p = hle_alloc((uint32_t)n); memset(p, 0, n); return hle_va(p); }
static uint32_t gcopy(const void *p, size_t n) { uint32_t g = gmem(n); memcpy(hle_ptr(g), p, n); return g; }
static uint32_t out_word(void) { return gmem(4); }
static uint32_t gfile(const char *path, uint32_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FAIL  cannot read %s\n", path); exit(1); }
    static uint8_t b[1 << 16];
    *size = (uint32_t)fread(b, 1, sizeof b, f);
    fclose(f);
    return gcopy(b, *size);
}
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* Every method of an object, in its vtable's order, with all-zero arguments (every one takes NULL
 * and nothing; AddRef comes before Release): each must take its own words off the stack. */
static int g_swept;
static void sweep(uint32_t obj, const com_slot *t, int n, const char *iface) {
    for (int s = 0; s < n; s++) {
        uint32_t a[16] = { obj };
        char what[128];
        snprintf(what, sizeof what, "%s::%s (all zero)", iface, t[s].name);
        call_va(what, MEM32(MEM32(obj) + 4u * (uint32_t)s), t[s].slots, a);
        g_swept++;
    }
}
#define SWEEP(obj, iface) sweep(obj, vt_##iface, VT_SLOTS(vt_##iface), #iface)

static unsigned g_hooked;
static void frame_hook(unsigned n) { g_hooked = n; }

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "comtest VSFILE PSFILE\n"); return 2; }
    recomp_host_init();
    hle_d3d11_headless = 1, hle_d3d11_frame_hook = frame_hook;
    g_stack_top = gmem(1 << 16) + (1 << 16) - 64;
    uint32_t iid_dev1 = gcopy(iid_ID3D11Device1, 16), iid_dxdev = gcopy(iid_IDXGIDevice, 16), iid_fac = gcopy(iid_IDXGIFactory, 16);
    uint32_t iid_tex2d = gcopy(iid_ID3D11Texture2D, 16);

    /* the device, its DXGI face, the adapter, the factory, a swap chain */
    uint32_t pdev = out_word(), plevel = out_word(), pctx = out_word();
    ok("D3D11CreateDevice", ecall("D3D11CreateDevice", 10, 0, 1, 0, 0, 0, 0, 7, pdev, plevel, pctx) == 0);
    uint32_t dev = MEM32(pdev), ctx = MEM32(pctx);
    ok("feature level 11_0 with compute and storage", MEM32(plevel) == 0xb000);
    uint32_t p = out_word();
    ok("no ID3D11Device1", VC(dev, ID3D11Device, "QueryInterface", 3, iid_dev1, p) == 0x80004002u && MEM32(p) == 0);
    ok("the device's DXGI face", VC(dev, ID3D11Device, "QueryInterface", 3, iid_dxdev, p) == 0 && MEM32(p));
    uint32_t dxdev = MEM32(p);
    ok("its adapter", VC(dxdev, IDXGIDevice1, "GetAdapter", 2, p) == 0 && MEM32(p));
    uint32_t adapter = MEM32(p);
    ok("the adapter's factory", VC(adapter, IDXGIAdapter1, "GetParent", 3, iid_fac, p) == 0 && MEM32(p));
    uint32_t factory = MEM32(p);
    uint32_t desc[15] = { 800, 600, 60, 1, 28, 0, 0, 1, 0, 0x20, 2, 0x1234, 1, 0, 0 };
    ok("CreateSwapChain", VC(factory, IDXGIFactory1, "CreateSwapChain", 4, dev, gcopy(desc, 60), p) == 0 && MEM32(p));
    uint32_t sc = MEM32(p);
    ok("its back buffer", VC(sc, IDXGISwapChain, "GetBuffer", 4, 0, iid_tex2d, p) == 0 && MEM32(p));
    uint32_t back = MEM32(p);
    uint32_t tdesc = gmem(44);
    VC(back, ID3D11Texture2D, "GetDesc", 2, tdesc);
    ok("the back buffer's size", MEM32(tdesc) == 800 && MEM32(tdesc + 4) == 600);
    ok("an output", VC(adapter, IDXGIAdapter1, "EnumOutputs", 3, 0, p) == 0 && MEM32(p));
    uint32_t output = MEM32(p), pn = out_word();
    ok("display modes", VC(output, IDXGIOutput, "GetDisplayModeList", 5, 28, 0, pn, 0) == 0 && MEM32(pn) > 0);
    ok("no second adapter", VC(factory, IDXGIFactory1, "EnumAdapters", 3, 1, p) == 0x887A0002u);

    /* resources, shaders, states */
    ok("a target view of it", VC(dev, ID3D11Device, "CreateRenderTargetView", 4, back, 0, p) == 0 && MEM32(p));
    uint32_t rtv = MEM32(p);
    float verts[27] = { 0 };
    uint32_t bdesc[6] = { sizeof verts, 0, 1, 0, 0, 0 }, init[3] = { gcopy(verts, sizeof verts), 0, 0 };
    ok("a vertex buffer", VC(dev, ID3D11Device, "CreateBuffer", 4, gcopy(bdesc, 24), gcopy(init, 12), p) == 0 && MEM32(p));
    uint32_t vb = MEM32(p);
    uint32_t cdesc[6] = { 16, 2, 4, 0x10000, 0, 0 };
    ok("a dynamic constant buffer", VC(dev, ID3D11Device, "CreateBuffer", 4, gcopy(cdesc, 24), 0, p) == 0 && MEM32(p));
    uint32_t cb = MEM32(p), vsz, psz, vcode = gfile(argv[1], &vsz), pcode = gfile(argv[2], &psz);
    ok("a vertex shader", VC(dev, ID3D11Device, "CreateVertexShader", 5, vcode, vsz, 0, p) == 0 && MEM32(p));
    uint32_t vs = MEM32(p);
    ok("a pixel shader", VC(dev, ID3D11Device, "CreatePixelShader", 5, pcode, psz, 0, p) == 0 && MEM32(p));
    uint32_t ps = MEM32(p);
    ok("a pixel shader is not a vertex shader", VC(dev, ID3D11Device, "CreateVertexShader", 5, pcode, psz, 0, p) == 0x80070057u);
    static const char *const names[4] = { "POSITION", "NORMAL", "TEXCOORD", "BLENDINDICES" };
    static const uint32_t fmts[4] = { 6, 6, 16, 30 };
    uint32_t el = gmem(4 * 28);
    for (int i = 0; i < 4; i++) {
        uint32_t e = el + 28u * (uint32_t)i;
        MEM32(e) = gcopy(names[i], strlen(names[i]) + 1), MEM32(e + 8) = fmts[i], MEM32(e + 16) = 0xFFFFFFFFu;
    }
    ok("an input layout", VC(dev, ID3D11Device, "CreateInputLayout", 6, el, 4, vcode, vsz, p) == 0 && MEM32(p));
    uint32_t il = MEM32(p);
    uint32_t t2[11] = { 64, 64, 1, 1, 28, 1, 0, 0, 8, 0, 0 };
    static uint8_t pixels[64 * 64 * 4];
    uint32_t tinit[3] = { gcopy(pixels, sizeof pixels), 256, 0 };
    ok("a texture", VC(dev, ID3D11Device, "CreateTexture2D", 4, gcopy(t2, 44), gcopy(tinit, 12), p) == 0 && MEM32(p));
    uint32_t tex = MEM32(p);
    ok("its view", VC(dev, ID3D11Device, "CreateShaderResourceView", 4, tex, 0, p) == 0 && MEM32(p));
    uint32_t srv = MEM32(p);
    uint32_t sd[13] = { 0x15, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0, fbits(3.4e38f) };
    ok("a sampler", VC(dev, ID3D11Device, "CreateSamplerState", 3, gcopy(sd, 52), p) == 0 && MEM32(p));
    uint32_t smp = MEM32(p);
    uint32_t bd = gmem(264), b1 = out_word(), b2 = out_word();
    MEM32(bd + 8 + 28) = 15;                   /* RenderTarget[0].RenderTargetWriteMask */
    VC(dev, ID3D11Device, "CreateBlendState", 3, bd, b1);
    VC(dev, ID3D11Device, "CreateBlendState", 3, bd, b2);
    ok("a state of the same content is the same object", MEM32(b1) && MEM32(b1) == MEM32(b2));
    ok("a method not done returns E_NOTIMPL and goes on", VC(dev, ID3D11Device, "CreateClassLinkage", 2, p) == 0x80004001u);
    uint32_t support = out_word();
    ok("RGBA8 is drawn into", VC(dev, ID3D11Device, "CheckFormatSupport", 3, 28, support) == 0 && (MEM32(support) & 0x4000));
    uint32_t thr = gmem(8);
    ok("threading: creates from any thread", VC(dev, ID3D11Device, "CheckFeatureSupport", 4, 0, thr, 8) == 0 && MEM32(thr) == 1);

    /* a draw */
    uint32_t one = gcopy(&vb, 4), stride = gcopy(&(uint32_t){ 36 }, 4), zero = gmem(4);
    VC(ctx, ID3D11DeviceContext, "IASetInputLayout", 2, il);
    VC(ctx, ID3D11DeviceContext, "IASetVertexBuffers", 6, 0, 1, one, stride, zero);
    VC(ctx, ID3D11DeviceContext, "IASetPrimitiveTopology", 2, 4);
    VC(ctx, ID3D11DeviceContext, "VSSetShader", 4, vs, 0, 0);
    VC(ctx, ID3D11DeviceContext, "PSSetShader", 4, ps, 0, 0);
    VC(ctx, ID3D11DeviceContext, "PSSetConstantBuffers", 4, 2, 1, gcopy(&cb, 4));
    VC(ctx, ID3D11DeviceContext, "PSSetShaderResources", 4, 0, 1, gcopy(&srv, 4));
    VC(ctx, ID3D11DeviceContext, "PSSetSamplers", 4, 0, 1, gcopy(&smp, 4));
    VC(ctx, ID3D11DeviceContext, "OMSetRenderTargets", 4, 1, gcopy(&rtv, 4), 0);
    VC(ctx, ID3D11DeviceContext, "OMSetBlendState", 4, MEM32(b1), 0, 0xFFFFFFFFu);
    float vp[6] = { 0, 0, 800, 600, 0, 1 };
    VC(ctx, ID3D11DeviceContext, "RSSetViewports", 3, 1, gcopy(vp, 24));
    uint32_t mapped = gmem(12);
    ok("Map with WRITE_DISCARD", VC(ctx, ID3D11DeviceContext, "Map", 6, cb, 0, 4, 0, mapped) == 0 && MEM32(mapped));
    VC(ctx, ID3D11DeviceContext, "Unmap", 3, cb, 0);
    VC(ctx, ID3D11DeviceContext, "Draw", 3, 3, 0);
    ok("drawn", g_ndraw == 1);
    ok("the input layout's four attributes", g_pd.nattribs == 4);
    ok("into the back buffer's format", g_pd.ntargets == 1 && g_pd.color_fmt[0] == GFX_FMT_RGBA8 && g_ntv == 1);
    int streams = g_nstream;
    VC(ctx, ID3D11DeviceContext, "Map", 6, cb, 0, 4, 0, mapped);
    VC(ctx, ID3D11DeviceContext, "Unmap", 3, cb, 0);
    VC(ctx, ID3D11DeviceContext, "Draw", 3, 3, 0);
    ok("mapped again: sent again", g_nstream == streams + 1);
    ok("Present", VC(sc, IDXGISwapChain, "Present", 3, 1, 0) == 0);
    ok("the back buffer presented", g_npresent == 1 && g_presented != 0 && g_hooked == 1);

    /* Get methods, a query */
    ok("VSGetShader", (VC(ctx, ID3D11DeviceContext, "VSGetShader", 4, p, 0, 0), MEM32(p) == vs));
    VC0(vs, ID3D11VertexShader, "Release");
    uint32_t pr = out_word(), pd = out_word();
    VC(ctx, ID3D11DeviceContext, "OMGetRenderTargets", 4, 1, pr, pd);
    ok("OMGetRenderTargets", MEM32(pr) == rtv && MEM32(pd) == 0);
    VC0(rtv, ID3D11RenderTargetView, "Release");
    uint32_t qd = gmem(8), data = gmem(8);
    ok("an event query", VC(dev, ID3D11Device, "CreateQuery", 3, qd, p) == 0 && MEM32(p));
    uint32_t q = MEM32(p);
    VC(ctx, ID3D11DeviceContext, "End", 2, q);
    ok("it is done", VC(ctx, ID3D11DeviceContext, "GetData", 5, q, data, 4, 0) == 0 && MEM32(data) == 1);

    /* a bound buffer released to nothing lives until it is unbound */
    int dels = g_nbufdel;
    ok("the vertex buffer released to nothing", VC0(vb, ID3D11Buffer, "Release") == 0);
    VC(sc, IDXGISwapChain, "Present", 3, 0, 0);
    ok("still bound: kept", g_nbufdel == dels);
    VC(ctx, ID3D11DeviceContext, "IASetVertexBuffers", 6, 0, 1, zero, zero, zero);
    VC(sc, IDXGISwapChain, "Present", 3, 0, 0);
    ok("unbound: freed at the present", g_nbufdel == dels + 1);

    /* a deferred context: recorded, then played on the immediate context */
    ok("CreateDeferredContext", VC(dev, ID3D11Device, "CreateDeferredContext", 3, 0, p) == 0 && MEM32(p));
    uint32_t dc = MEM32(p);
    ok("a deferred context's type", VC0(dc, ID3D11DeviceContext, "GetType") == 1);
    VC(dc, ID3D11DeviceContext, "IASetInputLayout", 2, il);
    VC(dc, ID3D11DeviceContext, "IASetVertexBuffers", 6, 0, 1, zero, stride, zero);
    VC(dc, ID3D11DeviceContext, "IASetPrimitiveTopology", 2, 4);
    VC(dc, ID3D11DeviceContext, "VSSetShader", 4, vs, 0, 0);
    VC(dc, ID3D11DeviceContext, "PSSetShader", 4, ps, 0, 0);
    VC(dc, ID3D11DeviceContext, "PSSetConstantBuffers", 4, 2, 1, gcopy(&cb, 4));
    VC(dc, ID3D11DeviceContext, "PSSetShaderResources", 4, 0, 1, gcopy(&srv, 4));
    VC(dc, ID3D11DeviceContext, "PSSetSamplers", 4, 0, 1, gcopy(&smp, 4));
    VC(dc, ID3D11DeviceContext, "OMSetRenderTargets", 4, 1, gcopy(&rtv, 4), 0);
    VC(dc, ID3D11DeviceContext, "RSSetViewports", 3, 1, gcopy(vp, 24));
    uint32_t dmapped = gmem(12);
    ok("Map on a deferred context", VC(dc, ID3D11DeviceContext, "Map", 6, cb, 0, 4, 0, dmapped) == 0 && MEM32(dmapped));
    float quarter = 0.25f;
    memcpy(hle_ptr(MEM32(dmapped)), &quarter, 4);
    VC(dc, ID3D11DeviceContext, "Unmap", 3, cb, 0);
    int draws = g_ndraw;
    VC(dc, ID3D11DeviceContext, "Draw", 3, 3, 0);
    ok("a deferred draw is recorded, not drawn", g_ndraw == draws);
    ok("the deferred context's own state", (VC(dc, ID3D11DeviceContext, "VSGetShader", 4, p, 0, 0), MEM32(p) == vs));
    VC0(vs, ID3D11VertexShader, "Release");
    VC0(ctx, ID3D11DeviceContext, "ClearState");
    ok("the immediate context's is its own", (VC(ctx, ID3D11DeviceContext, "VSGetShader", 4, p, 0, 0), MEM32(p) == 0));
    ok("FinishCommandList", VC(dc, ID3D11DeviceContext, "FinishCommandList", 3, 0, p) == 0 && MEM32(p));
    uint32_t cl = MEM32(p);
    ok("the deferred state cleared", (VC(dc, ID3D11DeviceContext, "VSGetShader", 4, p, 0, 0), MEM32(p) == 0));
    VC(ctx, ID3D11DeviceContext, "ExecuteCommandList", 3, cl, 0);
    ok("the command list's draw, drawn", g_ndraw == draws + 1);
    uint32_t cmapped = gmem(12);
    VC(ctx, ID3D11DeviceContext, "Map", 6, cb, 0, 4, 0, cmapped);
    float got;
    memcpy(&got, hle_ptr(MEM32(cmapped)), 4);
    VC(ctx, ID3D11DeviceContext, "Unmap", 3, cb, 0);
    ok("the deferred Map's bytes in the buffer", got == 0.25f);
    ok("the immediate state cleared after", (VC(ctx, ID3D11DeviceContext, "VSGetShader", 4, p, 0, 0), MEM32(p) == 0));
    VC(ctx, ID3D11DeviceContext, "ExecuteCommandList", 3, cl, 0);
    ok("played again", g_ndraw == draws + 2);

    ok("ClearState", (VC0(ctx, ID3D11DeviceContext, "ClearState"), 1));

    /* every method of every kind of object */
    SWEEP(dev, ID3D11Device), SWEEP(ctx, ID3D11DeviceContext), SWEEP(cb, ID3D11Buffer), SWEEP(tex, ID3D11Texture2D);
    SWEEP(srv, ID3D11ShaderResourceView), SWEEP(rtv, ID3D11RenderTargetView), SWEEP(vs, ID3D11VertexShader);
    SWEEP(ps, ID3D11PixelShader), SWEEP(il, ID3D11InputLayout), SWEEP(smp, ID3D11SamplerState);
    SWEEP(MEM32(b1), ID3D11BlendState), SWEEP(q, ID3D11Query), SWEEP(dxdev, IDXGIDevice1), SWEEP(adapter, IDXGIAdapter1);
    SWEEP(factory, IDXGIFactory1), SWEEP(output, IDXGIOutput), SWEEP(sc, IDXGISwapChain);
    SWEEP(dc, ID3D11DeviceContext), SWEEP(cl, ID3D11CommandList);

    printf("%s   Direct3D 11 and DXGI through their vtables, %d methods swept (%d checks failed)\n", fails ? "FAIL" : "ok", g_swept, fails);
    return fails != 0;
}
