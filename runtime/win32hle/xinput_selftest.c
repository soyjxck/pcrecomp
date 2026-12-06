/*
 * xinput_selftest.c - XInput on SDL's game controllers, through the shims as
 * a guest calls them:
 *
 *   - with no pad, user 0 is not connected and user 4 is a bad argument;
 *   - a virtual pad (SDL 2.0.14 and on) is user 0: A pressed, the left stick
 *     pushed down (XInput's y is up), the left trigger full;
 *   - the packet number moves when the state does, and only then;
 *   - the guide button shows through XInputGetStateEx (by its ordinal,
 *     xinput1_3.dll#100), not through XInputGetState;
 *   - its capabilities are a gamepad's; XInputEnable(FALSE) reads it released.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <SDL.h>
#include "win32hle.h"
#include "host.h"

static int fails;
static void ok(const char *what, int cond) { if (!cond) { printf("FAIL %s\n", what); fails++; } }
static uint32_t call(const char *name, int n, const uint32_t *a) { return hle_call_guest(hle_resolve(name), n, a); }
#define A(p) hle_va(p)

const recomp_dispatch_entry_t recomp_dispatch_table[1];
const uint32_t recomp_dispatch_count = 0;

static uint32_t state(const char *fn, uint32_t user, uint8_t *st) {
    uint32_t a[2] = { user, A(st) };
    return call(fn, 2, a);
}
int main(void) {
    recomp_host_init();
    uint8_t *st = hle_alloc(16);
    ok("no pad: user 0 is not connected", state("XInputGetState", 0, st) == 1167);
    ok("user 4: a bad argument", state("XInputGetState", 4, st) == 160);
#if SDL_VERSION_ATLEAST(2, 0, 14)
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    int idx = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
    SDL_Joystick *j = idx >= 0 ? SDL_JoystickOpen(idx) : NULL;
    if (!j || !SDL_IsGameController(idx)) {
        printf("(no virtual game controller here: %s)\n", SDL_GetError());
    } else {
        SDL_Delay(1100);                       /* (new pads are looked for once a second) */
        ok("a virtual pad: user 0", state("XInputGetState", 0, st) == 0);
        uint32_t p0;
        memcpy(&p0, st, 4);
        SDL_JoystickSetVirtualButton(j, SDL_CONTROLLER_BUTTON_A, 1);
        SDL_JoystickSetVirtualAxis(j, SDL_CONTROLLER_AXIS_LEFTY, 32767);
        SDL_JoystickSetVirtualAxis(j, SDL_CONTROLLER_AXIS_TRIGGERLEFT, 32767);
        state("XInputGetState", 0, st);
        uint32_t p1;
        uint16_t buttons;
        int16_t ly;
        memcpy(&p1, st, 4), memcpy(&buttons, st + 4, 2), memcpy(&ly, st + 10, 2);
        ok("A pressed", buttons & 0x1000);
        ok("the stick pushed down: y negative", ly == -32768);
        ok("the trigger full", st[6] == 255);
        ok("the packet number moved", p1 != p0);
        state("XInputGetState", 0, st);
        uint32_t p2;
        memcpy(&p2, st, 4);
        ok("unchanged: the same packet number", p2 == p1);
        SDL_JoystickSetVirtualButton(j, SDL_CONTROLLER_BUTTON_GUIDE, 1);
        state("XInputGetState", 0, st);
        memcpy(&buttons, st + 4, 2);
        ok("the guide button hidden from XInputGetState", !(buttons & 0x0400));
        state("xinput1_3.dll#100", 0, st);
        memcpy(&buttons, st + 4, 2);
        ok("XInputGetStateEx (ordinal 100) shows it", buttons & 0x0400);
        uint8_t *caps = hle_alloc(20);
        uint32_t ca[3] = { 0, 0, A(caps) };
        ok("capabilities", call("XInputGetCapabilities", 3, ca) == 0 && caps[0] == 1 && caps[1] == 1);
        uint32_t off[1] = { 0 };
        call("XInputEnable", 1, off);
        state("XInputGetState", 0, st);
        memcpy(&buttons, st + 4, 2);
        ok("XInputEnable(FALSE): released", buttons == 0 && st[6] == 0);
        uint32_t on[1] = { 1 };
        call("XInputEnable", 1, on);
    }
#endif
    printf("%s\n", fails ? "xinput: FAILED" : "xinput: ok");
    return fails != 0;
}
