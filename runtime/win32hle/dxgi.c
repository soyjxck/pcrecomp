/*
 * dxgi.c - DXGI as a Direct3D 11 game sees it (docs/D3D11.md): the factory,
 * one adapter (the backend's), one output (the desktop, with its modes),
 * swap chains on the game's window, and the device's DXGI face.
 *
 * The window itself is the gfx backend's; a swap chain's back buffer is a
 * Texture2D of d3d11.c's that the swap chain holds, shown as large as fits
 * at each present. The window's events are read on the thread that made it,
 * and its mouse is mapped back to the back buffer (as d3d9_window.c does for
 * Direct3D 9).
 *
 * Built only with HLE_WITH_D3D11.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"

static int g_desk_w = 1920, g_desk_h = 1080;   /* (the host's settings exist in every build) */
void hle_dxgi_desktop(int w, int h) { if (w > 0 && h > 0) g_desk_w = w, g_desk_h = h; }
void (*hle_d3d11_frame_hook)(unsigned frame);
#ifndef HLE_WITH_D3D11
const win32hle_shim win32hle_dxgi[] = { { NULL, NULL } };
#else
#include <pthread.h>
#include <SDL.h>
#include "d3d11_com.h"
#include "sdl_keys.h"

enum { K_FACTORY = 24, K_ADAPTER, K_OUTPUT, K_SWAP, K_DXGIDEV };
#define KM(k) (1u << (k))
/* DXGI_SWAP_CHAIN_DESC's words: 0 width, 1 height, 2-3 refresh rate, 4 format, 5 scan lines, 6 scaling,
 * 7-8 samples, 9 usage, 10 buffer count, 11 window, 12 windowed, 13 swap effect, 14 flags */
typedef struct {
    com_head h;
    uint32_t desc[15];                  /* DXGI_SWAP_CHAIN_DESC as given, its sizes made real */
    uint32_t back;                      /* the back buffer: a Texture2D the swap chain holds */
    d3d11_resource *res;
    unsigned presents;
    int fullscreen;
} swap_t;
static com_head g_factory_head, g_adapter_head, g_output_head, g_dxdev_head;
static uint32_t g_factory, g_adapter, g_output, g_dxdev;
static uint32_t g_vt_factory, g_vt_adapter, g_vt_output, g_vt_swap, g_vt_dxdev;
static swap_t *g_swap;                          /* the one the window's events are mapped onto */

/* ---- the window's events ------------------------------------------------------------ */
#define WM_MOUSEMOVE_   0x0200u
#define WM_LBUTTONDOWN_ 0x0201u
#define WM_LBUTTONUP_   0x0202u
#define WM_RBUTTONDOWN_ 0x0204u
#define WM_RBUTTONUP_   0x0205u
#define WM_MBUTTONDOWN_ 0x0207u
#define WM_MBUTTONUP_   0x0208u
static SDL_Window *g_win;
static pthread_t g_win_thread;
static void pointer_at(uint32_t message, int x, int y) {        /* a point of the back buffer */
    if (!g_swap) return;
    int w = (int)g_swap->desc[0], h = (int)g_swap->desc[1];
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;
    hle_client_to_screen(g_swap->desc[11], &x, &y);
    hle_input_mouse(message, x, y);
}
/* A point of the window in the back buffer's pixels: the present's sums, backwards. */
static void from_window(int wx, int wy, int *x, int *y) {
    int lw = 0, lh = 0, ww = 0, wh = 0, bw = (int)g_swap->desc[0], bh = (int)g_swap->desc[1];
    SDL_GetWindowSize(g_win, &lw, &lh);
    const gfx_backend *g = d3d11_backend();
    if (g) g->drawable_size(&ww, &wh);
    if (lw > 0 && lh > 0) wx = wx * ww / lw, wy = wy * wh / lh;
    int w = ww, h = bw ? ww * bh / bw : wh;
    if (h > wh) h = wh, w = bh ? wh * bw / bh : ww;
    *x = w > 0 ? (wx - (ww - w) / 2) * bw / w : 0;
    *y = h > 0 ? (wy - (wh - h) / 2) * bh / h : 0;
}
static void window_pump(void) {
    SDL_Event e;
    int x, y;
    if (!g_win || !g_swap || !pthread_equal(pthread_self(), g_win_thread)) return;
    while (SDL_PollEvent(&e)) switch (e.type) {
    case SDL_QUIT:
        hle_post_message(g_swap->desc[11], 0x0010 /* WM_CLOSE */, 0, 0);
        break;
    case SDL_MOUSEMOTION:
        from_window(e.motion.x, e.motion.y, &x, &y);
        pointer_at(WM_MOUSEMOVE_, x, y);
        break;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
        int down = e.type == SDL_MOUSEBUTTONDOWN;
        from_window(e.button.x, e.button.y, &x, &y);
        pointer_at(e.button.button == SDL_BUTTON_RIGHT ? (down ? WM_RBUTTONDOWN_ : WM_RBUTTONUP_)
                   : e.button.button == SDL_BUTTON_MIDDLE ? (down ? WM_MBUTTONDOWN_ : WM_MBUTTONUP_)
                   : (down ? WM_LBUTTONDOWN_ : WM_LBUTTONUP_), x, y);
        break;
    }
    case SDL_KEYDOWN: case SDL_KEYUP: {
        int vk = sdl_vk_of(e.key.keysym.scancode);
        if (vk) hle_input_key(e.type == SDL_KEYDOWN, (uint32_t)vk, sdl_scan_of(e.key.keysym.scancode));
        break;
    }
    }
}
static void window_open(void) {
    const gfx_backend *g = d3d11_backend();
    if (g_win || !g || !g->window) return;
    g_win = (SDL_Window *)g->window();
    if (!g_win) return;
    g_win_thread = pthread_self();
    hle_set_pump_hook(window_pump);
}

/* ---- QueryInterface ---------------------------------------------------------------- */
static void dx_QueryInterface(void) {          /* (this, iid, &out) */
    uint32_t self = A32(0), iid = A32(1), out = A32(2);
    com_head *h = COM_HOST(self);
    if (!out) RET(E_POINTER_, 3);
    int yes = com_is(iid, iid_IUnknown) || com_is(iid, iid_IDXGIObject);
    switch (h ? h->kind : 0) {
    case K_FACTORY: yes |= com_is(iid, iid_IDXGIFactory) || com_is(iid, iid_IDXGIFactory1); break;
    case K_ADAPTER: yes |= com_is(iid, iid_IDXGIAdapter) || com_is(iid, iid_IDXGIAdapter1); break;
    case K_OUTPUT: yes |= com_is(iid, iid_IDXGIOutput); break;
    case K_SWAP: yes |= com_is(iid, iid_IDXGISwapChain) || com_is(iid, iid_IDXGIDeviceSubObject); break;
    case K_DXGIDEV:
        yes |= com_is(iid, iid_IDXGIDevice) || com_is(iid, iid_IDXGIDevice1);
        if (com_is(iid, iid_ID3D11Device)) { com_out(out, d3d11_device()); RET(S_OK_, 3); }
        break;
    }
    if (yes) { com_out(out, self); RET(S_OK_, 3); }
    MEM32(out) = 0;
    RET(E_NOINTERFACE__, 3);
}
static void dx_Release_kept(void) { RET(COM_COUNT(A32(0)) > 1 ? --COM_COUNT(A32(0)) : 0, 1); }   /* the factory and its kin live on */

/* ---- the factory --------------------------------------------------------------------- */
static void f_GetParent(void) { if (A32(2)) MEM32(A32(2)) = 0; RET(E_NOINTERFACE__, 3); }
static void f_EnumAdapters(void) {             /* (this, index, &adapter) */
    if (!A32(2)) RET(E_INVALIDARG_, 3);
    if (A32(1) != 0) { MEM32(A32(2)) = 0; RET(DXGI_ERROR_NOT_FOUND_, 3); }
    com_out(A32(2), g_adapter);
    RET(S_OK_, 3);
}
static void f_MakeWindowAssociation(void) { RET(S_OK_, 3); }
static void f_GetWindowAssociation(void) { if (A32(1)) MEM32(A32(1)) = g_swap ? g_swap->desc[11] : 0; RET(S_OK_, 2); }
static void f_CreateSwapChain(void) {          /* (this, device, desc, &swap chain) */
    if (!A32(1) || !A32(2) || !A32(3)) RET(E_INVALIDARG_, 4);
    uint32_t out = 0, hr = dxgi_swap_chain_new(A32(2), &out);
    MEM32(A32(3)) = out;
    RET(hr, 4);
}
static void f_IsCurrent(void) { RET(1, 1); }

/* ---- the adapter: the backend's ------------------------------------------------------ */
static void a_GetParent(void) {                /* (this, iid, &parent) */
    if (!A32(2)) RET(E_INVALIDARG_, 3);
    com_out(A32(2), g_factory);
    RET(S_OK_, 3);
}
static void a_EnumOutputs(void) {              /* (this, index, &output) */
    if (!A32(2)) RET(E_INVALIDARG_, 3);
    if (A32(1) != 0) { MEM32(A32(2)) = 0; RET(DXGI_ERROR_NOT_FOUND_, 3); }
    com_out(A32(2), g_output);
    RET(S_OK_, 3);
}
/* DXGI_ADAPTER_DESC(1): the name, made-up ids of a common card, 2 GB of its own memory. */
static void adapter_desc(uint32_t d, int one) {
    memset(hle_ptr(d), 0, one ? 296 : 292);
    const gfx_caps *c = d3d11d_caps();
    char name[128];
    snprintf(name, sizeof name, "pcrecomp (%s)", c && c->name ? c->name : "gfx");
    for (int i = 0; name[i] && i < 127; i++) *(uint16_t *)hle_ptr(d + 2u * (uint32_t)i) = (uint16_t)(uint8_t)name[i];
    MEM32(d + 256) = 0x10DE, MEM32(d + 260) = 0x13C2;   /* VendorId, DeviceId */
    MEM32(d + 272) = 2048u << 20;                       /* DedicatedVideoMemory */
    MEM32(d + 280) = 1024u << 20;                       /* SharedSystemMemory */
    MEM32(d + 284) = 0x1234;                            /* AdapterLuid */
}
static void a_GetDesc(void) { if (!A32(1)) RET(E_INVALIDARG_, 2); adapter_desc(A32(1), 0); RET(S_OK_, 2); }
static void a_GetDesc1(void) { if (!A32(1)) RET(E_INVALIDARG_, 2); adapter_desc(A32(1), 1); RET(S_OK_, 2); }
static void a_CheckInterfaceSupport(void) { RET(DXGI_ERROR_UNSUPPORTED_, 3); }    /* (Direct3D 10 is not offered) */

/* ---- the output: the desktop ------------------------------------------------------- */
static void o_GetParent(void) { if (!A32(2)) RET(E_INVALIDARG_, 3); com_out(A32(2), g_adapter); RET(S_OK_, 3); }
static void o_GetDesc(void) {                  /* (this, &DXGI_OUTPUT_DESC) */
    uint32_t d = A32(1);
    if (!d) RET(E_INVALIDARG_, 2);
    memset(hle_ptr(d), 0, 92);
    static const char name[] = "\\\\.\\DISPLAY1";
    for (int i = 0; name[i]; i++) *(uint16_t *)hle_ptr(d + 2u * (uint32_t)i) = (uint16_t)name[i];
    MEM32(d + 72) = (uint32_t)g_desk_w, MEM32(d + 76) = (uint32_t)g_desk_h;    /* DesktopCoordinates (right, bottom) */
    MEM32(d + 80) = 1, MEM32(d + 84) = 1;                                     /* attached; DXGI_MODE_ROTATION_IDENTITY */
    MEM32(d + 88) = 0x10001;                                                  /* (a monitor handle) */
    RET(S_OK_, 2);
}
static int display_format(uint32_t f) { return f == 28 || f == 29 || f == 87 || f == 91 || f == 24 || f == 10; }
/* The modes: the common sizes up to the desktop's, and the desktop's own, at 60 Hz. */
static int modes(int *w, int *h) {
    static const int cw[] = { 640, 800, 1024, 1280, 1280, 1366, 1600, 1920, 2560, 3840 };
    static const int ch[] = { 480, 600, 768, 720, 800, 768, 900, 1080, 1440, 2160 };
    int n = 0, desk = 0;
    for (int i = 0; i < 10; i++)
        if (cw[i] <= g_desk_w && ch[i] <= g_desk_h) {
            w[n] = cw[i], h[n] = ch[i], n++;
            if (cw[i] == g_desk_w && ch[i] == g_desk_h) desk = 1;
        }
    if (!desk) w[n] = g_desk_w, h[n] = g_desk_h, n++;
    return n;
}
static void mode_write(uint32_t d, int w, int h, uint32_t fmt) {
    MEM32(d) = (uint32_t)w, MEM32(d + 4) = (uint32_t)h, MEM32(d + 8) = 60, MEM32(d + 12) = 1, MEM32(d + 16) = fmt;
    MEM32(d + 20) = 0, MEM32(d + 24) = 0;
}
static void o_GetDisplayModeList(void) {       /* (this, format, flags, &count, modes) */
    int w[11], h[11], n = display_format(A32(1)) ? modes(w, h) : 0;
    if (!A32(3)) RET(E_INVALIDARG_, 5);
    if (!A32(4)) { MEM32(A32(3)) = (uint32_t)n; RET(S_OK_, 5); }
    uint32_t room = MEM32(A32(3)), k = (uint32_t)n < room ? (uint32_t)n : room;
    for (uint32_t i = 0; i < k; i++) mode_write(A32(4) + 28u * i, w[i], h[i], A32(1));
    MEM32(A32(3)) = k;
    RET(k < (uint32_t)n ? DXGI_ERROR_MORE_DATA_ : S_OK_, 5);
}
static void o_FindClosestMatchingMode(void) {  /* (this, mode, &closest, device) */
    if (!A32(1) || !A32(2)) RET(E_INVALIDARG_, 4);
    int w[11], h[11], n = modes(w, h), best = n - 1;
    int want_w = (int)MEM32(A32(1)), want_h = (int)MEM32(A32(1) + 4);
    if (want_w && want_h) {
        long bd = -1;
        for (int i = 0; i < n; i++) {
            long dd = labs((long)w[i] - want_w) + labs((long)h[i] - want_h);
            if (bd < 0 || dd < bd) bd = dd, best = i;
        }
    }
    uint32_t fmt = MEM32(A32(1) + 16);
    mode_write(A32(2), w[best], h[best], display_format(fmt) ? fmt : 28);
    RET(S_OK_, 4);
}
static void o_WaitForVBlank(void) { RET(S_OK_, 1); }
static void o_TakeOwnership(void) { RET(S_OK_, 3); }
static void o_ReleaseOwnership(void) { RET(0, 1); }
static void o_GetGammaControlCapabilities(void) { if (A32(1)) memset(hle_ptr(A32(1)), 0, 4116); RET(S_OK_, 2); }
static void o_SetGammaControl(void) { RET(S_OK_, 2); }
static void o_GetFrameStatistics(void) { if (A32(1)) memset(hle_ptr(A32(1)), 0, 28); RET(DXGI_ERROR_FRAME_STATISTICS_DISJOINT_, 2); }

/* ---- swap chains ------------------------------------------------------------------ */
static void swap_free(com_head *h) {
    swap_t *s = (swap_t *)h;
    com_head *b = com_of(s->back, ~0u);
    if (b) com_let_go(b);
    if (g_swap == s) g_swap = NULL;
    free(s);
}
/* The back buffer of the swap chain's size and format, held by it; the old one let go. */
static int back_buffer(swap_t *s) {
    if (s->back) {
        com_head *b = com_of(s->back, ~0u);
        if (b) {
            com_let_go(b);
            if (!COM_COUNT(s->back)) COM_COUNT(s->back) = 1, com_release(s->back);       /* (dead: freed at a present) */
        }
        s->back = 0, s->res = NULL;
    }
    s->back = d3d11_back_buffer(s->desc[0], s->desc[1], s->desc[4], &s->res);
    if (!s->back) return -1;
    COM_COUNT(s->back) = 0;                    /* the guest's references come with GetBuffer */
    com_hold(com_of(s->back, ~0u));
    return 0;
}
uint32_t dxgi_swap_chain_new(uint32_t desc, uint32_t *out) {
    *out = 0;
    if (!desc || !d3d11_device()) return E_INVALIDARG_;
    swap_t *s = calloc(1, sizeof *s);
    memcpy(s->desc, hle_ptr(desc), 60);
    if (!s->desc[0] || !s->desc[1]) s->desc[0] = 1280, s->desc[1] = 720;     /* (the window's size: ours is the backend's) */
    if (!s->desc[4]) s->desc[4] = 28;          /* DXGI_FORMAT_R8G8B8A8_UNORM */
    if (s->desc[7] > 1) fprintf(stderr, "[dxgi] a swap chain of %u samples is drawn with one\n", s->desc[7]);
    s->desc[7] = 1, s->desc[8] = 0;            /* SampleDesc */
    s->fullscreen = !s->desc[12];
    if (back_buffer(s) != 0) { free(s); return E_OUTOFMEMORY_; }
    s->h.free = swap_free;
    if (!com_new(g_vt_swap, &s->h, K_SWAP)) { free(s); return E_OUTOFMEMORY_; }
    g_swap = s;
    window_open();
    fprintf(stderr, "[dxgi] swap chain %ux%u, DXGI format %u, %s\n", s->desc[0], s->desc[1], s->desc[4],
            s->fullscreen ? "full screen" : "windowed");
    *out = s->h.self;
    return S_OK_;
}
static swap_t *swap_of(uint32_t obj) { return (swap_t *)com_of(obj, KM(K_SWAP)); }
static void sc_GetParent(void) { if (!A32(2)) RET(E_INVALIDARG_, 3); com_out(A32(2), g_factory); RET(S_OK_, 3); }
static void sc_GetDevice(void) {               /* (this, iid, &device) */
    if (!A32(2)) RET(E_INVALIDARG_, 3);
    if (com_is(A32(1), iid_ID3D11Device) || com_is(A32(1), iid_IUnknown)) { com_out(A32(2), d3d11_device()); RET(S_OK_, 3); }
    if (com_is(A32(1), iid_IDXGIDevice) || com_is(A32(1), iid_IDXGIDevice1)) { com_out(A32(2), g_dxdev); RET(S_OK_, 3); }
    MEM32(A32(2)) = 0;
    RET(E_NOINTERFACE__, 3);
}
static void sc_Present(void) {                 /* (this, sync interval, flags) */
    swap_t *s = swap_of(A32(0));
    if (!s) RET(E_INVALIDARG_, 3);
    if (A32(2) & 1) RET(S_OK_, 3);             /* DXGI_PRESENT_TEST */
    g_swap = s;
    d3d11d_present(s->res, (int)A32(1));
    window_pump();
    s->presents++;
    d3d11_frame_done();
    if (hle_d3d11_frame_hook) hle_d3d11_frame_hook(s->presents);
    RET(S_OK_, 3);
}
static void sc_GetBuffer(void) {               /* (this, index, iid, &surface) */
    swap_t *s = swap_of(A32(0));
    if (!s || !A32(3)) RET(E_INVALIDARG_, 4);
    if (com_is(A32(2), iid_ID3D11Texture2D) || com_is(A32(2), iid_ID3D11Resource) || com_is(A32(2), iid_IUnknown)) {
        com_out(A32(3), s->back);
        RET(S_OK_, 4);
    }
    MEM32(A32(3)) = 0;
    fprintf(stderr, "[dxgi] a swap chain's buffer was asked for as an interface not served (a DXGI surface?)\n");
    RET(E_NOINTERFACE__, 4);
}
static void sc_SetFullscreenState(void) {      /* (this, full screen, output) */
    swap_t *s = swap_of(A32(0));
    if (s) s->fullscreen = A32(1) != 0, s->desc[12] = !s->fullscreen;
    RET(S_OK_, 3);
}
static void sc_GetFullscreenState(void) {      /* (this, &full screen, &output) */
    swap_t *s = swap_of(A32(0));
    if (A32(1)) MEM32(A32(1)) = s && s->fullscreen;
    if (A32(2)) com_out(A32(2), s && s->fullscreen ? g_output : 0);
    RET(S_OK_, 3);
}
static void sc_GetDesc(void) {
    swap_t *s = swap_of(A32(0));
    if (!s || !A32(1)) RET(E_INVALIDARG_, 2);
    memcpy(hle_ptr(A32(1)), s->desc, 60);
    RET(S_OK_, 2);
}
static void sc_ResizeBuffers(void) {           /* (this, count, width, height, format, flags) */
    swap_t *s = swap_of(A32(0));
    if (!s) RET(E_INVALIDARG_, 6);
    if (A32(1)) s->desc[10] = A32(1);
    if (A32(2) && A32(3)) s->desc[0] = A32(2), s->desc[1] = A32(3);
    if (A32(4)) s->desc[4] = A32(4);
    s->desc[14] = A32(5);
    if (back_buffer(s) != 0) RET(E_OUTOFMEMORY_, 6);
    fprintf(stderr, "[dxgi] swap chain now %ux%u\n", s->desc[0], s->desc[1]);
    RET(S_OK_, 6);
}
static void sc_ResizeTarget(void) { RET(S_OK_, 2); }
static void sc_GetContainingOutput(void) { if (!A32(1)) RET(E_INVALIDARG_, 2); com_out(A32(1), g_output); RET(S_OK_, 2); }
static void sc_GetFrameStatistics(void) { if (A32(1)) memset(hle_ptr(A32(1)), 0, 28); RET(DXGI_ERROR_FRAME_STATISTICS_DISJOINT_, 2); }
static void sc_GetLastPresentCount(void) { swap_t *s = swap_of(A32(0)); if (A32(1)) MEM32(A32(1)) = s ? s->presents : 0; RET(S_OK_, 2); }

/* ---- the device's DXGI face ------------------------------------------------------------ */
static void dd_GetParent(void) { if (!A32(2)) RET(E_INVALIDARG_, 3); com_out(A32(2), g_adapter); RET(S_OK_, 3); }
static void dd_GetAdapter(void) { if (!A32(1)) RET(E_INVALIDARG_, 2); com_out(A32(1), g_adapter); RET(S_OK_, 2); }
static void dd_QueryResourceResidency(void) {  /* (this, resources, &status, count): all resident */
    for (uint32_t i = 0; i < A32(3); i++) if (A32(2)) MEM32(A32(2) + 4 * i) = 1;
    RET(S_OK_, 4);
}
static void dd_SetGPUThreadPriority(void) { RET(S_OK_, 2); }
static void dd_GetGPUThreadPriority(void) { if (A32(1)) MEM32(A32(1)) = 0; RET(S_OK_, 2); }
static void dd_SetMaximumFrameLatency(void) { RET(S_OK_, 2); }
static void dd_GetMaximumFrameLatency(void) { if (A32(1)) MEM32(A32(1)) = 3; RET(S_OK_, 2); }

/* ---- making them ---------------------------------------------------------------------- */
#define OBJECT_METHODS(release, parent) \
    { "QueryInterface", dx_QueryInterface }, { "AddRef", com_AddRef }, { "Release", release }, \
    { "SetPrivateData", com_SetPrivateData }, { "SetPrivateDataInterface", com_SetPrivateDataInterface }, \
    { "GetPrivateData", com_GetPrivateData }, { "GetParent", parent }
static void make(void) {
    if (g_factory) return;
    static const com_method factory[] = {
        OBJECT_METHODS(dx_Release_kept, f_GetParent), { "EnumAdapters", f_EnumAdapters }, { "EnumAdapters1", f_EnumAdapters },
        { "MakeWindowAssociation", f_MakeWindowAssociation }, { "GetWindowAssociation", f_GetWindowAssociation },
        { "CreateSwapChain", f_CreateSwapChain }, { "IsCurrent", f_IsCurrent }, { NULL, NULL } };
    static const com_method adapter[] = {
        OBJECT_METHODS(dx_Release_kept, a_GetParent), { "EnumOutputs", a_EnumOutputs }, { "GetDesc", a_GetDesc },
        { "CheckInterfaceSupport", a_CheckInterfaceSupport }, { "GetDesc1", a_GetDesc1 }, { NULL, NULL } };
    static const com_method output[] = {
        OBJECT_METHODS(dx_Release_kept, o_GetParent), { "GetDesc", o_GetDesc }, { "GetDisplayModeList", o_GetDisplayModeList },
        { "FindClosestMatchingMode", o_FindClosestMatchingMode }, { "WaitForVBlank", o_WaitForVBlank },
        { "TakeOwnership", o_TakeOwnership }, { "ReleaseOwnership", o_ReleaseOwnership },
        { "GetGammaControlCapabilities", o_GetGammaControlCapabilities }, { "SetGammaControl", o_SetGammaControl },
        { "GetFrameStatistics", o_GetFrameStatistics }, { NULL, NULL } };
    static const com_method swap[] = {
        OBJECT_METHODS(com_Release, sc_GetParent), { "GetDevice", sc_GetDevice }, { "Present", sc_Present },
        { "GetBuffer", sc_GetBuffer }, { "SetFullscreenState", sc_SetFullscreenState }, { "GetFullscreenState", sc_GetFullscreenState },
        { "GetDesc", sc_GetDesc }, { "ResizeBuffers", sc_ResizeBuffers }, { "ResizeTarget", sc_ResizeTarget },
        { "GetContainingOutput", sc_GetContainingOutput }, { "GetFrameStatistics", sc_GetFrameStatistics },
        { "GetLastPresentCount", sc_GetLastPresentCount }, { NULL, NULL } };
    static const com_method dxdev[] = {
        OBJECT_METHODS(dx_Release_kept, dd_GetParent), { "GetAdapter", dd_GetAdapter },
        { "QueryResourceResidency", dd_QueryResourceResidency }, { "SetGPUThreadPriority", dd_SetGPUThreadPriority },
        { "GetGPUThreadPriority", dd_GetGPUThreadPriority }, { "SetMaximumFrameLatency", dd_SetMaximumFrameLatency },
        { "GetMaximumFrameLatency", dd_GetMaximumFrameLatency }, { NULL, NULL } };
    g_vt_factory = COM_VT(IDXGIFactory1, factory), g_vt_adapter = COM_VT(IDXGIAdapter1, adapter);
    g_vt_output = COM_VT(IDXGIOutput, output), g_vt_swap = COM_VT(IDXGISwapChain, swap), g_vt_dxdev = COM_VT(IDXGIDevice1, dxdev);
    g_factory = com_new(g_vt_factory, &g_factory_head, K_FACTORY), g_adapter = com_new(g_vt_adapter, &g_adapter_head, K_ADAPTER);
    g_output = com_new(g_vt_output, &g_output_head, K_OUTPUT), g_dxdev = com_new(g_vt_dxdev, &g_dxdev_head, K_DXGIDEV);
}
uint32_t dxgi_factory(void) { make(); COM_COUNT(g_factory)++; return g_factory; }
uint32_t dxgi_adapter(void) { make(); return g_adapter; }
uint32_t d3d11_dxgi_device(void) { make(); return g_dxdev; }

/* CreateDXGIFactory(iid, &factory), CreateDXGIFactory1 the same; CreateDXGIFactory2(flags, iid, &factory) */
static uint32_t factory_for(uint32_t iid, uint32_t out) {
    if (!out) return E_INVALIDARG_;
    MEM32(out) = 0;
    if (!com_is(iid, iid_IDXGIFactory) && !com_is(iid, iid_IDXGIFactory1) && !com_is(iid, iid_IUnknown)) return E_NOINTERFACE__;
    if (d3d11_open() != 0) return E_FAIL__;    /* (the adapter is the backend's) */
    MEM32(out) = dxgi_factory();
    return S_OK_;
}
static void k_CreateDXGIFactory(void) { RET(factory_for(A32(0), A32(1)), 2); }
static void k_CreateDXGIFactory1(void) { RET(factory_for(A32(0), A32(1)), 2); }
static void k_CreateDXGIFactory2(void) { RET(factory_for(A32(1), A32(2)), 3); }
const win32hle_shim win32hle_dxgi[] = {
    { "CreateDXGIFactory", k_CreateDXGIFactory }, { "CreateDXGIFactory1", k_CreateDXGIFactory1 },
    { "CreateDXGIFactory2", k_CreateDXGIFactory2 }, { NULL, NULL } };
#endif /* HLE_WITH_D3D11 */
