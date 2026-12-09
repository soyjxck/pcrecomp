/*
 * SDL2 on the PlayStation 5 (payload SDK homebrew): the pad.
 *
 * One joystick, the pad of the user who started the title, always there (as
 * SDL's PS Vita driver does it): the pad service can come up after the title,
 * and a pad switched on later works without a hot-plug event. It has six axes
 * (the sticks, then L2 and R2) and fourteen buttons, and says how it maps to
 * SDL's game controller itself (no database line is needed): Cross is A,
 * Circle B, Square X, Triangle Y, OPTIONS start, the touch pad's click back.
 * The PS button is the shell's.
 *
 * The pad's sample is 120 bytes with the buttons in the PS3's own bit layout;
 * the top bit says the shell has the pad, and such a sample is not input.
 * The calls are as the Drakengard 3 port's PS5 host makes them (ps3recomp,
 * runtime/platform/ps5/ps5_io.c), which has read a pad on a console.
 */
#include "../../SDL_internal.h"

#ifdef SDL_JOYSTICK_PS5

#include "SDL_events.h"
#include "SDL_timer.h"
#include "../SDL_sysjoystick.h"
#include "../SDL_joystick_c.h"

#include <stdint.h>
#include <stdio.h>
#include <time.h>

int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t port_type, int32_t index, const void *params);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadRead(int32_t handle, void *samples, int32_t capacity);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetVibration(int32_t handle, const void *vibration);

struct ps5_pad_sample
{
    uint32_t buttons;
    uint8_t lx, ly, rx, ry, l2, r2;
    uint8_t reserved[66];
    int32_t connected;
    uint64_t timestamp_us;
    uint8_t extension[16];
    uint8_t connected_count;
    uint8_t remaining[15];
};
SDL_COMPILE_TIME_ASSERT(ps5_pad_sample, sizeof(struct ps5_pad_sample) == 120);

#define PS5_PAD_INTERCEPTED 0x80000000u
#define PS5_PAD_RUMBLE_MOTORS 2

/* SDL's button numbers, in the order the mapping below names them. */
static const uint32_t s_button_bits[] = {
    0x4000,   /* 0  Cross     a */
    0x2000,   /* 1  Circle    b */
    0x8000,   /* 2  Square    x */
    0x1000,   /* 3  Triangle  y */
    0x0400,   /* 4  L1 */
    0x0800,   /* 5  R1 */
    0x0002,   /* 6  L3 */
    0x0004,   /* 7  R3 */
    0x0008,   /* 8  OPTIONS   start */
    0x100000, /* 9  touch pad back */
    0x0010,   /* 10 up */
    0x0040,   /* 11 down */
    0x0080,   /* 12 left */
    0x0020,   /* 13 right */
};
#define PS5_PAD_BUTTONS ((int)SDL_arraysize(s_button_bits))

static SDL_JoystickID s_instance = -1;
static int s_service;           /* 0 not tried, 1 up, -1 none */
static int32_t s_user = -1;
static int32_t s_handle = -1;
static Uint32 s_retry_at;
static struct ps5_pad_sample s_last;
static uint32_t s_sent_buttons;
static Sint16 s_sent_axes[6];

static void PS5_PadRest(struct ps5_pad_sample *s)
{
    SDL_zerop(s);
    s->lx = s->ly = s->rx = s->ry = 128;
}

/* The pad of the user who started the title; a failed open is tried again,
 * at most once a second. */
static int PS5_PadOpen(void)
{
    int32_t handle;
    Uint32 now;
    if (s_handle >= 0) {
        return 1;
    }
    now = SDL_GetTicks();
    if (s_retry_at && !SDL_TICKS_PASSED(now, s_retry_at)) {
        return 0;
    }
    s_retry_at = now + 1000;
    if (s_service == 0) {
        (void)sceUserServiceInitialize(NULL);
        if (sceUserServiceGetInitialUser(&s_user) < 0 || scePadInit() < 0) {
            fprintf(stderr, "[SDL ps5] no user or no pad service\n");
            s_service = -1;
            return 0;
        }
        s_service = 1;
    }
    if (s_service < 0) {
        return 0;
    }
    handle = scePadOpen(s_user, 0, 0, NULL);
    if (handle < 0) {
        handle = scePadGetHandle(s_user, 0, 0);   /* one this process holds already */
    }
    if (handle < 0) {
        return 0;
    }
    s_handle = handle;
    fprintf(stderr, "[SDL ps5] pad opened for user %d (rumble mode %d)\n", (int)s_user,
            scePadSetVibrationMode(handle, PS5_PAD_RUMBLE_MOTORS));
    return 1;
}

static int PS5_JoystickInit(void)
{
    PS5_PadRest(&s_last);
    s_instance = SDL_GetNextJoystickInstanceID();
    SDL_PrivateJoystickAdded(s_instance);
    (void)PS5_PadOpen();
    return 0;
}

static int PS5_JoystickGetCount(void)
{
    return 1;
}

static void PS5_JoystickDetect(void)
{
}

static const char *PS5_JoystickGetDeviceName(int device_index)
{
    return "PS5 Controller";
}

static const char *PS5_JoystickGetDevicePath(int device_index)
{
    return NULL;
}

static int PS5_JoystickGetDeviceSteamVirtualGamepadSlot(int device_index)
{
    return -1;
}

static int PS5_JoystickGetDevicePlayerIndex(int device_index)
{
    return 0;
}

static void PS5_JoystickSetDevicePlayerIndex(int device_index, int player_index)
{
}

static SDL_JoystickGUID PS5_JoystickGetDeviceGUID(int device_index)
{
    return SDL_CreateJoystickGUIDForName(PS5_JoystickGetDeviceName(device_index));
}

static SDL_JoystickID PS5_JoystickGetDeviceInstanceID(int device_index)
{
    return s_instance;
}

static int PS5_JoystickOpen(SDL_Joystick *joystick, int device_index)
{
    int i;
    joystick->nbuttons = PS5_PAD_BUTTONS;
    joystick->naxes = 6;
    joystick->nhats = 0;
    joystick->instance_id = s_instance;
    s_sent_buttons = 0;
    for (i = 0; i < 6; i++) {
        s_sent_axes[i] = i < 4 ? 0 : SDL_JOYSTICK_AXIS_MIN;
    }
    return 0;
}

static Sint16 PS5_Axis(uint8_t v)
{
    /* 0..255, 128 at rest, to -32768..32767 with 0 at rest */
    int a = ((int)v - 128) * 256;
    if (v == 255) {
        a = 32767;
    }
    return (Sint16)a;
}

static Sint16 PS5_Trigger(uint8_t v)
{
    /* 0..255, 0 let go, to the whole range from its bottom */
    return (Sint16)((int)v * 257 - 32768);
}

static void PS5_JoystickUpdate(SDL_Joystick *joystick)
{
    static struct ps5_pad_sample samples[64];
    int count, i;
    uint32_t buttons, changed;
    Sint16 axes[6];

    if (!PS5_PadOpen()) {
        return;
    }
    /* Every sample since the last read, oldest first: the newest that is the
     * title's own is the pad's state. */
    count = scePadRead(s_handle, samples, 64);
    if (count < 0) {
        PS5_PadRest(&s_last);
    }
    for (i = 0; i < count && i < 64; i++) {
        if (!samples[i].connected) {
            PS5_PadRest(&s_last);
            continue;
        }
        if (samples[i].buttons & PS5_PAD_INTERCEPTED) {
            /* the shell's: let go of everything rather than hold what was down */
            PS5_PadRest(&s_last);
            s_last.connected = 1;
            continue;
        }
        s_last = samples[i];
    }

    buttons = 0;
    for (i = 0; i < PS5_PAD_BUTTONS; i++) {
        if (s_last.buttons & s_button_bits[i]) {
            buttons |= 1u << i;
        }
    }
    changed = buttons ^ s_sent_buttons;
    for (i = 0; changed && i < PS5_PAD_BUTTONS; i++) {
        if (changed & (1u << i)) {
            SDL_PrivateJoystickButton(joystick, (Uint8)i, (buttons & (1u << i)) ? SDL_PRESSED : SDL_RELEASED);
        }
    }
    s_sent_buttons = buttons;

    axes[0] = PS5_Axis(s_last.lx);
    axes[1] = PS5_Axis(s_last.ly);
    axes[2] = PS5_Axis(s_last.rx);
    axes[3] = PS5_Axis(s_last.ry);
    axes[4] = PS5_Trigger(s_last.l2);
    axes[5] = PS5_Trigger(s_last.r2);
    for (i = 0; i < 6; i++) {
        if (axes[i] != s_sent_axes[i]) {
            SDL_PrivateJoystickAxis(joystick, (Uint8)i, axes[i]);
            s_sent_axes[i] = axes[i];
        }
    }
}

static int PS5_JoystickRumble(SDL_Joystick *joystick, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble)
{
    uint8_t motors[2];
    if (s_handle < 0) {
        return SDL_Unsupported();
    }
    motors[0] = (uint8_t)(low_frequency_rumble >> 8);    /* the large motor */
    motors[1] = (uint8_t)(high_frequency_rumble >> 8);   /* the small one */
    return scePadSetVibration(s_handle, motors) < 0 ? SDL_Unsupported() : 0;
}

static int PS5_JoystickRumbleTriggers(SDL_Joystick *joystick, Uint16 left_rumble, Uint16 right_rumble)
{
    return SDL_Unsupported();
}

static Uint32 PS5_JoystickGetCapabilities(SDL_Joystick *joystick)
{
    return SDL_JOYCAP_RUMBLE;
}

static int PS5_JoystickSetLED(SDL_Joystick *joystick, Uint8 red, Uint8 green, Uint8 blue)
{
    return SDL_Unsupported();
}

static int PS5_JoystickSendEffect(SDL_Joystick *joystick, const void *data, int size)
{
    return SDL_Unsupported();
}

static int PS5_JoystickSetSensorsEnabled(SDL_Joystick *joystick, SDL_bool enabled)
{
    return SDL_Unsupported();
}

static void PS5_JoystickClose(SDL_Joystick *joystick)
{
}

static void PS5_JoystickQuit(void)
{
}

static SDL_bool PS5_JoystickGetGamepadMapping(int device_index, SDL_GamepadMapping *out)
{
#define BUTTON(field, n) out->field.kind = EMappingKind_Button, out->field.target = (n)
#define AXIS(field, n)   out->field.kind = EMappingKind_Axis, out->field.target = (n)
    BUTTON(a, 0);
    BUTTON(b, 1);
    BUTTON(x, 2);
    BUTTON(y, 3);
    BUTTON(leftshoulder, 4);
    BUTTON(rightshoulder, 5);
    BUTTON(leftstick, 6);
    BUTTON(rightstick, 7);
    BUTTON(start, 8);
    BUTTON(back, 9);
    BUTTON(dpup, 10);
    BUTTON(dpdown, 11);
    BUTTON(dpleft, 12);
    BUTTON(dpright, 13);
    AXIS(leftx, 0);
    AXIS(lefty, 1);
    AXIS(rightx, 2);
    AXIS(righty, 3);
    AXIS(lefttrigger, 4);
    AXIS(righttrigger, 5);
#undef BUTTON
#undef AXIS
    return SDL_TRUE;
}

SDL_JoystickDriver SDL_PS5_JoystickDriver = {
    PS5_JoystickInit,
    PS5_JoystickGetCount,
    PS5_JoystickDetect,
    PS5_JoystickGetDeviceName,
    PS5_JoystickGetDevicePath,
    PS5_JoystickGetDeviceSteamVirtualGamepadSlot,
    PS5_JoystickGetDevicePlayerIndex,
    PS5_JoystickSetDevicePlayerIndex,
    PS5_JoystickGetDeviceGUID,
    PS5_JoystickGetDeviceInstanceID,
    PS5_JoystickOpen,
    PS5_JoystickRumble,
    PS5_JoystickRumbleTriggers,
    PS5_JoystickGetCapabilities,
    PS5_JoystickSetLED,
    PS5_JoystickSendEffect,
    PS5_JoystickSetSensorsEnabled,
    PS5_JoystickUpdate,
    PS5_JoystickClose,
    PS5_JoystickQuit,
    PS5_JoystickGetGamepadMapping,
};

#endif /* SDL_JOYSTICK_PS5 */
