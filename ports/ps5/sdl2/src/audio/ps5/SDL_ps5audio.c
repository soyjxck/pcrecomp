/*
 * SDL2 on the PlayStation 5 (payload SDK homebrew): the audio driver.
 *
 * The console's output (sceAudioOut, which no SDK header declares) is
 * interleaved 16-bit stereo at 48 kHz, handed over a grain at a time: 256 to
 * 2048 frames in steps of 256, fixed when the port is opened. A call blocks
 * while the grain before it plays, which paces SDL's audio thread; SDL
 * converts from whatever the program asked for.
 *
 * Modelled on SDL's PS Vita driver (src/audio/vita), whose console has the
 * same kind of output; the calls are as the Drakengard 3 port's PS5 host makes
 * them (ps3recomp, runtime/platform/ps5/ps5_io.c), which has played on a
 * console.
 */
#include "../../SDL_internal.h"

#ifdef SDL_AUDIO_DRIVER_PS5

#include "SDL_audio.h"
#include "SDL_timer.h"
#include "../SDL_audio_c.h"
#include "../SDL_sysaudio.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t grain, uint32_t rate, uint32_t format);
int sceAudioOutOutput(int32_t port, const void *samples);
int sceAudioOutClose(int32_t port);

#define PS5AUDIO_USER_SYSTEM       0xff        /* the system's user: the main output */
#define PS5AUDIO_PORT_MAIN         0
#define PS5AUDIO_FORMAT_S16_STEREO 1
#define PS5AUDIO_ALREADY_UP        ((int)0x8026000e)
#define PS5AUDIO_BUFFERS           2

struct SDL_PrivateAudioData
{
    int32_t port;
    Uint8 *raw;
    Uint8 *buffers[PS5AUDIO_BUFFERS];
    int next;
};

static int PS5AUDIO_OpenDevice(SDL_AudioDevice *_this, const char *devname)
{
    int init, port, i;
    Uint32 grain;
    if (_this->iscapture) {
        return SDL_SetError("this console's audio driver does not record");
    }
    _this->hidden = (struct SDL_PrivateAudioData *)SDL_calloc(1, sizeof(*_this->hidden));
    if (!_this->hidden) {
        return SDL_OutOfMemory();
    }
    _this->hidden->port = -1;

    init = sceAudioOutInit();
    if (init < 0 && init != PS5AUDIO_ALREADY_UP) {
        return SDL_SetError("sceAudioOutInit: 0x%08x", (unsigned)init);
    }

    /* What the output takes; SDL converts to it. The grain is the nearest
     * whole number of 256 frames to what was asked for, 256 to 2048. */
    grain = ((Uint32)_this->spec.samples + 128u) / 256u * 256u;
    if (grain < 256u) {
        grain = 256u;
    }
    if (grain > 2048u) {
        grain = 2048u;
    }
    _this->spec.format = AUDIO_S16LSB;
    _this->spec.channels = 2;
    _this->spec.freq = 48000;
    _this->spec.samples = (Uint16)grain;
    SDL_CalculateAudioSpec(&_this->spec);

    _this->hidden->raw = (Uint8 *)aligned_alloc(64, (size_t)_this->spec.size * PS5AUDIO_BUFFERS);
    if (!_this->hidden->raw) {
        return SDL_OutOfMemory();
    }
    SDL_memset(_this->hidden->raw, 0, (size_t)_this->spec.size * PS5AUDIO_BUFFERS);
    for (i = 0; i < PS5AUDIO_BUFFERS; i++) {
        _this->hidden->buffers[i] = _this->hidden->raw + (size_t)i * _this->spec.size;
    }

    port = sceAudioOutOpen(PS5AUDIO_USER_SYSTEM, PS5AUDIO_PORT_MAIN, 0, grain, 48000, PS5AUDIO_FORMAT_S16_STEREO);
    if (port < 0) {
        return SDL_SetError("sceAudioOutOpen: 0x%08x", (unsigned)port);
    }
    _this->hidden->port = port;
    fprintf(stderr, "[SDL ps5] sound: 48 kHz 16-bit stereo, %u frames a call\n", (unsigned)grain);
    return 0;
}

static void PS5AUDIO_PlayDevice(SDL_AudioDevice *_this)
{
    /* Blocks while the grain before plays: what paces the thread. */
    if (sceAudioOutOutput(_this->hidden->port, _this->hidden->buffers[_this->hidden->next]) < 0) {
        SDL_Delay(5);
    }
    _this->hidden->next = (_this->hidden->next + 1) % PS5AUDIO_BUFFERS;
}

static void PS5AUDIO_WaitDevice(SDL_AudioDevice *_this)
{
    /* PlayDevice waits. */
}

static Uint8 *PS5AUDIO_GetDeviceBuf(SDL_AudioDevice *_this)
{
    return _this->hidden->buffers[_this->hidden->next];
}

static void PS5AUDIO_CloseDevice(SDL_AudioDevice *_this)
{
    if (!_this->hidden) {
        return;
    }
    if (_this->hidden->port >= 0) {
        (void)sceAudioOutOutput(_this->hidden->port, NULL);   /* the grain still queued */
        sceAudioOutClose(_this->hidden->port);
        _this->hidden->port = -1;
    }
    free(_this->hidden->raw);
    SDL_free(_this->hidden);
    _this->hidden = NULL;
}

static SDL_bool PS5AUDIO_Init(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = PS5AUDIO_OpenDevice;
    impl->PlayDevice = PS5AUDIO_PlayDevice;
    impl->WaitDevice = PS5AUDIO_WaitDevice;
    impl->GetDeviceBuf = PS5AUDIO_GetDeviceBuf;
    impl->CloseDevice = PS5AUDIO_CloseDevice;
    impl->OnlyHasDefaultOutputDevice = SDL_TRUE;
    return SDL_TRUE;
}

AudioBootStrap PS5AUDIO_bootstrap = {
    "ps5", "PlayStation 5 audio output", PS5AUDIO_Init, SDL_FALSE
};

#endif /* SDL_AUDIO_DRIVER_PS5 */
