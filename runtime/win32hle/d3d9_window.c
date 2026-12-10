/*
 * d3d9_window.c — the Direct3D 9 device's window as input: the mouse, a
 * touch screen and the keys, handed to the guest through win32hle's input.
 *
 * The window itself is the gfx backend's (it makes it with what its API
 * needs); this reads its events on the thread that made it, and maps a point
 * of the window back to the back buffer with the present's own sums.
 *
 * On a Windows host (HLE_ON_NATIVE32) the window is the game's own, a real
 * one, and Windows hands its input to the game: nothing to do here.
 */
#if defined(HLE_WITH_D3D9) && defined(HLE_ON_NATIVE32)
#include "d3d9_priv.h"
void d3d9_window_due(void) {}
void d3d9_window_pump(void) {}
void d3d9_window_open(void) {}
void hle_d3d9_touch(int down, int x, int y) { (void)down, (void)x, (void)y; }
#elif defined(HLE_WITH_D3D9)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <SDL.h>
#include "d3d9_priv.h"
#include "sdl_keys.h"

static pthread_t g_window_thread;
static SDL_Window *g_win;

/* ---- the pointer ------------------------------------------------------------------- *
 * The window's mouse is the guest's mouse, at the point of the back buffer
 * the present has put under it. A touch screen is a mouse too (SDL reports a
 * finger as one), with one difference: a finger does not hover. It lands and
 * presses at once, and a menu that takes "what the pointer is over" a frame
 * before it takes the click would miss the press. So a touch moves the pointer
 * at once, presses two frames later, and lets go no sooner than two frames
 * after that. */
#define WM_MOUSEMOVE_   0x0200u
#define WM_LBUTTONDOWN_ 0x0201u
#define WM_LBUTTONUP_   0x0202u
#define WM_RBUTTONDOWN_ 0x0204u
#define WM_RBUTTONUP_   0x0205u
#define WM_MBUTTONDOWN_ 0x0207u
#define WM_MBUTTONUP_   0x0208u
static struct { uint32_t message; int x, y; unsigned frame; } g_later[8];
static int g_nlater;
static unsigned g_touch_pressed;        /* the frame the last touch's press is due */

static void pointer_at(uint32_t message, int x, int y) {       /* a point of the back buffer */
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= d3d9.w) x = d3d9.w - 1;
    if (y >= d3d9.h) y = d3d9.h - 1;
    hle_client_to_screen(d3d9.window, &x, &y);
    hle_input_mouse(message, x, y);
}
static void pointer_later(uint32_t message, int x, int y, unsigned frame) {
    if (g_nlater == 8) pointer_at(g_later[0].message, g_later[0].x, g_later[0].y), memmove(g_later, g_later + 1, 7 * sizeof g_later[0]), g_nlater--;
    g_later[g_nlater].message = message, g_later[g_nlater].x = x, g_later[g_nlater].y = y, g_later[g_nlater].frame = frame;
    g_nlater++;
}
void d3d9_window_due(void) {
    while (g_nlater && (int)(d3d9.frame - g_later[0].frame) >= 0) {
        pointer_at(g_later[0].message, g_later[0].x, g_later[0].y);
        memmove(g_later, g_later + 1, (size_t)(--g_nlater) * sizeof g_later[0]);
    }
}
void hle_d3d9_touch(int down, int x, int y) {
    if (!d3d9.open) return;
    if (down) {
        pointer_at(WM_MOUSEMOVE_, x, y);
        g_touch_pressed = d3d9.frame + 2;
        pointer_later(WM_LBUTTONDOWN_, x, y, g_touch_pressed);
    } else {
        unsigned at = d3d9.frame + 1;
        if ((int)(g_touch_pressed + 2 - at) > 0) at = g_touch_pressed + 2;
        pointer_later(WM_LBUTTONUP_, x, y, at);
    }
}
/* A point of the window, in the back buffer's pixels: the present's own sums, backwards. */
static void from_window(int wx, int wy, int *x, int *y) {
    int lw = 0, lh = 0, ww = 0, wh = 0;
    SDL_GetWindowSize(g_win, &lw, &lh);
    const gfx_backend *g = d3d9_draw_backend();
    if (g) g->drawable_size(&ww, &wh);
    if (lw > 0 && lh > 0) wx = wx * ww / lw, wy = wy * wh / lh;
    int w = ww, h = d3d9.w ? ww * d3d9.h / d3d9.w : wh;
    if (h > wh) h = wh, w = d3d9.h ? wh * d3d9.w / d3d9.h : ww;
    *x = w > 0 ? (wx - (ww - w) / 2) * d3d9.w / w : 0;
    *y = h > 0 ? (wy - (wh - h) / 2) * d3d9.h / h : 0;
}

/* ---- the window's events ------------------------------------------------------------ */
void d3d9_window_pump(void) {
    SDL_Event e;
    int x, y;
    if (!g_win || !pthread_equal(pthread_self(), g_window_thread)) return;     /* events belong to the window's thread */
    while (SDL_PollEvent(&e)) switch (e.type) {
    case SDL_QUIT:
        hle_post_message(d3d9.window, 0x0010 /* WM_CLOSE */, 0, 0);
        break;
    case SDL_MOUSEMOTION:
        from_window(e.motion.x, e.motion.y, &x, &y);
        pointer_at(WM_MOUSEMOVE_, x, y);
        break;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: {
        int down = e.type == SDL_MOUSEBUTTONDOWN;
        from_window(e.button.x, e.button.y, &x, &y);
        if (e.button.which == SDL_TOUCH_MOUSEID) hle_d3d9_touch(down, x, y);
        else pointer_at(e.button.button == SDL_BUTTON_RIGHT ? (down ? WM_RBUTTONDOWN_ : WM_RBUTTONUP_)
                      : e.button.button == SDL_BUTTON_MIDDLE ? (down ? WM_MBUTTONDOWN_ : WM_MBUTTONUP_)
                      : (down ? WM_LBUTTONDOWN_ : WM_LBUTTONUP_), x, y);
        break;
    }
    /* The keys: the key state GetAsyncKeyState answers from, and WM_KEYDOWN
     * and WM_KEYUP to the window. SDL lets go of every key itself when the
     * window loses the focus. */
    case SDL_KEYDOWN: case SDL_KEYUP: {
        int vk = sdl_vk_of(e.key.keysym.scancode);
        if (vk) hle_input_key(e.type == SDL_KEYDOWN, (uint32_t)vk, sdl_scan_of(e.key.keysym.scancode));
        break;
    }
    }
}
void d3d9_window_open(void) {
    const gfx_backend *g = d3d9_draw_backend();
    g_win = g ? (SDL_Window *)g->window() : NULL;
    if (!g_win) return;
    g_window_thread = pthread_self();
    hle_set_pump_hook(d3d9_window_pump);
}
#endif /* HLE_WITH_D3D9 */
