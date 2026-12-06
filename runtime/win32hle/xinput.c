/*
 * xinput.c - XInput (xinput1_1 to 1_4, 9_1_0) on SDL2's game controllers.
 *
 * The first four controllers SDL knows (a mapping makes any pad one) are
 * users 0 to 3, each read as an Xbox 360 pad: the buttons, the triggers as
 * 0..255, the sticks with y up (SDL's points down); the guide button only
 * through XInputGetStateEx (ordinal 100), as XInput hides it. The packet
 * number moves when the state does. XInputSetState rumbles the pad through
 * SDL (the left motor the low one); XInputEnable(FALSE) reads every pad as
 * released and stills it. A pad plugged in is found within a second; one
 * pulled out is gone at once. Keystrokes are never reported (ERROR_EMPTY),
 * batteries are a wired pad's, audio devices none.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <SDL.h>
#include "win32hle.h"

#define ERROR_SUCCESS_              0u
#define ERROR_BAD_ARGUMENTS_        160u
#define ERROR_DEVICE_NOT_CONNECTED_ 1167u
#define ERROR_EMPTY_                4306u

static SDL_GameController *g_pad[4];
static uint32_t g_packet[4];
static uint8_t g_last[4][12];
static int g_enabled = 1, g_init;

/* The controllers: those gone let go of at once, new ones looked for once a second. */
static void pads_scan(void) {
    if (!g_init) g_init = SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0 ? 1 : -1;
    if (g_init < 0) return;
    SDL_GameControllerUpdate();
    for (int u = 0; u < 4; u++)
        if (g_pad[u] && !SDL_GameControllerGetAttached(g_pad[u])) {
            SDL_GameControllerClose(g_pad[u]), g_pad[u] = NULL;
            fprintf(stderr, "[xinput] controller %d gone\n", u + 1);
        }
    static uint32_t next;
    static int scanned;
    uint32_t now = SDL_GetTicks();
    if (scanned && (int32_t)(now - next) < 0) return;
    scanned = 1, next = now + 1000;
    for (int j = 0; j < SDL_NumJoysticks(); j++) {
        if (!SDL_IsGameController(j)) continue;
        SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(j);
        int have = 0, u;
        for (u = 0; u < 4; u++) have |= g_pad[u] && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pad[u])) == id;
        if (have) continue;
        for (u = 0; u < 4 && g_pad[u]; u++) {}
        if (u == 4) break;
        if ((g_pad[u] = SDL_GameControllerOpen(j)) != NULL)
            fprintf(stderr, "[xinput] controller %d: %s\n", u + 1, SDL_GameControllerName(g_pad[u]) ? SDL_GameControllerName(g_pad[u]) : "?");
    }
}
static int16_t stick(int v, int flip) {        /* SDL's -32768..32767, y down; XInput's y up */
    if (flip) v = -v - 1;                      /* (-32768 <-> 32767, as a 360 pad's ends are) */
    return (int16_t)(v < -32768 ? -32768 : v > 32767 ? 32767 : v);
}
/* XINPUT_GAMEPAD: buttons (WORD), the triggers (BYTE each), the sticks (SHORT each). */
static void gamepad_of(SDL_GameController *c, uint8_t g[12], int guide) {
    static const struct { int b; uint16_t x; } map[] = {
        { SDL_CONTROLLER_BUTTON_DPAD_UP, 0x0001 }, { SDL_CONTROLLER_BUTTON_DPAD_DOWN, 0x0002 },
        { SDL_CONTROLLER_BUTTON_DPAD_LEFT, 0x0004 }, { SDL_CONTROLLER_BUTTON_DPAD_RIGHT, 0x0008 },
        { SDL_CONTROLLER_BUTTON_START, 0x0010 }, { SDL_CONTROLLER_BUTTON_BACK, 0x0020 },
        { SDL_CONTROLLER_BUTTON_LEFTSTICK, 0x0040 }, { SDL_CONTROLLER_BUTTON_RIGHTSTICK, 0x0080 },
        { SDL_CONTROLLER_BUTTON_LEFTSHOULDER, 0x0100 }, { SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, 0x0200 },
        { SDL_CONTROLLER_BUTTON_A, 0x1000 }, { SDL_CONTROLLER_BUTTON_B, 0x2000 }, { SDL_CONTROLLER_BUTTON_X, 0x4000 },
        { SDL_CONTROLLER_BUTTON_Y, 0x8000 } };
    uint16_t buttons = 0;
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (SDL_GameControllerGetButton(c, (SDL_GameControllerButton)map[i].b)) buttons |= map[i].x;
    if (guide && SDL_GameControllerGetButton(c, SDL_CONTROLLER_BUTTON_GUIDE)) buttons |= 0x0400;
    int lt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERLEFT), rt = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    int16_t s[4] = { stick(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX), 0), stick(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY), 1),
                     stick(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX), 0), stick(SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY), 1) };
    memcpy(g, &buttons, 2);
    g[2] = (uint8_t)(lt <= 0 ? 0 : (lt * 255 + 16383) / 32767), g[3] = (uint8_t)(rt <= 0 ? 0 : (rt * 255 + 16383) / 32767);
    memcpy(g + 4, s, 8);
}
static uint32_t get_state(uint32_t user, uint32_t out, int guide) {     /* XINPUT_STATE: packet number, then the pad */
    if (user >= 4) return ERROR_BAD_ARGUMENTS_;
    pads_scan();
    if (!g_pad[user]) return ERROR_DEVICE_NOT_CONNECTED_;
    uint8_t g[12] = { 0 };
    if (g_enabled) gamepad_of(g_pad[user], g, guide);
    if (memcmp(g, g_last[user], 12)) g_packet[user]++, memcpy(g_last[user], g, 12);
    if (out) MEM32(out) = g_packet[user], memcpy(hle_ptr(out + 4), g, 12);
    return ERROR_SUCCESS_;
}
static void k_XInputGetState(void) { RET(get_state(A32(0), A32(1), 0), 2); }          /* (user, &state) */
static void k_XInputGetStateEx(void) { RET(get_state(A32(0), A32(1), 1), 2); }
static void k_XInputSetState(void) {           /* (user, &vibration: left and right motor speeds, a WORD each) */
    uint32_t u = A32(0);
    if (u >= 4) RET(ERROR_BAD_ARGUMENTS_, 2);
    pads_scan();
    if (!g_pad[u]) RET(ERROR_DEVICE_NOT_CONNECTED_, 2);
    uint16_t low = A32(1) && g_enabled ? MEM16(A32(1)) : 0, high = A32(1) && g_enabled ? MEM16(A32(1) + 2) : 0;
    SDL_GameControllerRumble(g_pad[u], low, high, low || high ? 60000 : 0);
    RET(ERROR_SUCCESS_, 2);
}
static void k_XInputGetCapabilities(void) {    /* (user, flags, &XINPUT_CAPABILITIES) */
    uint32_t u = A32(0), c = A32(2);
    if (u >= 4 || !c) RET(ERROR_BAD_ARGUMENTS_, 3);
    pads_scan();
    if (!g_pad[u]) RET(ERROR_DEVICE_NOT_CONNECTED_, 3);
    uint8_t *p = hle_ptr(c);
    memset(p, 0, 20);
    p[0] = 1, p[1] = 1;                        /* XINPUT_DEVTYPE_GAMEPAD, XINPUT_DEVSUBTYPE_GAMEPAD; wired */
    uint16_t all = 0xF3FF, res = 0xFFC0, full = 0xFFFF;
    memcpy(p + 4, &all, 2), p[6] = p[7] = 0xFF;     /* every button; triggers and sticks at their full resolution */
    for (int i = 0; i < 4; i++) memcpy(p + 8 + 2 * i, &res, 2);
    memcpy(p + 16, &full, 2), memcpy(p + 18, &full, 2);
    RET(ERROR_SUCCESS_, 3);
}
static void k_XInputEnable(void) {             /* (enable) */
    g_enabled = A32(0) != 0;
    if (!g_enabled) for (int u = 0; u < 4; u++) if (g_pad[u]) SDL_GameControllerRumble(g_pad[u], 0, 0, 0);
    RETV(1);
}
static void k_XInputGetBatteryInformation(void) {   /* (user, device type, &info): a wired pad */
    uint32_t u = A32(0);
    if (u >= 4) RET(ERROR_BAD_ARGUMENTS_, 3);
    pads_scan();
    if (!g_pad[u]) RET(ERROR_DEVICE_NOT_CONNECTED_, 3);
    if (A32(2)) MEM8(A32(2)) = 1, MEM8(A32(2) + 1) = 3;   /* BATTERY_TYPE_WIRED, BATTERY_LEVEL_FULL */
    RET(ERROR_SUCCESS_, 3);
}
static void k_XInputGetKeystroke(void) {       /* (user, reserved, &keystroke) */
    uint32_t u = A32(0);
    pads_scan();
    if (u != 0xFFu && u >= 4) RET(ERROR_BAD_ARGUMENTS_, 3);
    RET(u == 0xFFu || g_pad[u] ? ERROR_EMPTY_ : ERROR_DEVICE_NOT_CONNECTED_, 3);
}
static void k_XInputGetDSoundAudioDeviceGuids(void) {   /* (user, &render, &capture): none */
    if (A32(1)) memset(hle_ptr(A32(1)), 0, 16);
    if (A32(2)) memset(hle_ptr(A32(2)), 0, 16);
    RET(A32(0) < 4 && g_pad[A32(0)] ? ERROR_SUCCESS_ : ERROR_DEVICE_NOT_CONNECTED_, 3);
}
static void k_XInputGetAudioDeviceIds(void) {  /* (user, render id, &render count, capture id, &capture count): none */
    if (A32(2)) MEM32(A32(2)) = 0;
    if (A32(4)) MEM32(A32(4)) = 0;
    RET(A32(0) < 4 && g_pad[A32(0)] ? ERROR_SUCCESS_ : ERROR_DEVICE_NOT_CONNECTED_, 5);
}
#define ORD(dll, n, fn) { dll "#" #n, fn }
#define ORDS(dll) ORD(dll, 2, k_XInputGetState), ORD(dll, 3, k_XInputSetState), ORD(dll, 4, k_XInputGetCapabilities), \
    ORD(dll, 5, k_XInputEnable), ORD(dll, 7, k_XInputGetBatteryInformation), ORD(dll, 8, k_XInputGetKeystroke), \
    ORD(dll, 100, k_XInputGetStateEx)
const win32hle_shim win32hle_xinput[] = {
    { "XInputGetState", k_XInputGetState }, { "XInputSetState", k_XInputSetState },
    { "XInputGetCapabilities", k_XInputGetCapabilities }, { "XInputEnable", k_XInputEnable },
    { "XInputGetBatteryInformation", k_XInputGetBatteryInformation }, { "XInputGetKeystroke", k_XInputGetKeystroke },
    { "XInputGetDSoundAudioDeviceGuids", k_XInputGetDSoundAudioDeviceGuids }, { "XInputGetAudioDeviceIds", k_XInputGetAudioDeviceIds },
    { "XInputGetStateEx", k_XInputGetStateEx },
    ORDS("xinput1_3.dll"), ORDS("xinput1_4.dll"), ORDS("xinput1_2.dll"), ORDS("xinput1_1.dll"),
    { NULL, NULL } };
