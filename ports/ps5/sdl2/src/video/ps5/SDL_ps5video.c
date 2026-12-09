/*
 * SDL2 on the PlayStation 5 (payload SDK homebrew): the video driver.
 *
 * The console has one display and no window system. Its Vulkan driver (RADV,
 * built for the console and linked into the title) is reached through its
 * own vk_icdGetInstanceProcAddr, there being no loader, and the display
 * through VK_KHR_display: a plane surface in one of the display's modes,
 * 3840x2160, 2560x1440 or 1920x1080, at 59.94 Hz or (where the title's
 * param.json allows it and the screen takes it) 119.88 Hz. The console
 * scales the mode to the screen.
 *
 * SDL_PS5_DISPLAY_MODE=<width>x<height>[@<hertz>] picks the mode (default
 * 1920x1080@60). A window is the display: whatever size is asked for, it is
 * the mode's, and so is a Vulkan surface made for it.
 *
 * A window's framebuffer (SDL's software renderer, SDL_GetWindowSurface) is
 * kept but not shown: on this console a title shows pictures through Vulkan.
 *
 * Written for pcrecomp (ports/ps5); the surface code is the one the
 * Drakengard 3 port's PS5 host runs (ps3recomp, runtime/platform/ps5).
 */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_PS5

#include "../SDL_sysvideo.h"
#include "../SDL_pixels_c.h"
#include "../../events/SDL_events_c.h"
#include "../../events/SDL_mouse_c.h"
#include "../../events/SDL_keyboard_c.h"
#include "../SDL_vulkan_internal.h"

#include <stdio.h>

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);
int sceSystemServiceHideSplashScreen(void);

#define PS5_FRAMEBUFFER "_SDL_PS5Framebuffer"

/* The mode of the surface once there is one; until then the one asked for. */
static int s_mode_w, s_mode_h;

static void PS5_WantedMode(int *w, int *h, int *hz)
{
    unsigned ww = 0, wh = 0, whz = 0;
    const char *e = SDL_getenv("SDL_PS5_DISPLAY_MODE");
    *w = 1920;
    *h = 1080;
    *hz = 60;
    if (e && SDL_sscanf(e, "%ux%u@%u", &ww, &wh, &whz) >= 2 && ww >= 640 && wh >= 360) {
        *w = (int)ww;
        *h = (int)wh;
        if (whz >= 24 && whz <= 240) {
            *hz = (int)whz;
        }
    }
}

static void PS5_ModeSize(int *w, int *h)
{
    if (s_mode_w > 0 && s_mode_h > 0) {
        *w = s_mode_w;
        *h = s_mode_h;
    } else {
        int hz;
        PS5_WantedMode(w, h, &hz);
    }
}

/* ---- the display and windows --------------------------------------------- */

static int PS5_VideoInit(_THIS)
{
    SDL_DisplayMode mode;
    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_RGB888;
    PS5_WantedMode(&mode.w, &mode.h, &mode.refresh_rate);
    if (SDL_AddBasicVideoDisplay(&mode) < 0) {
        return -1;
    }
    SDL_AddDisplayMode(&_this->displays[0], &mode);
    return 0;
}

static void PS5_VideoQuit(_THIS)
{
}

static int PS5_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode)
{
    return 0;
}

/* A window is the display, at the mode's size. */
static void PS5_PinWindow(SDL_Window *window)
{
    int w, h;
    PS5_ModeSize(&w, &h);
    window->x = 0;
    window->y = 0;
    window->w = w;
    window->h = h;
}

static int PS5_CreateWindow(_THIS, SDL_Window *window)
{
    PS5_PinWindow(window);
    window->windowed.x = 0;
    window->windowed.y = 0;
    window->windowed.w = window->w;
    window->windowed.h = window->h;
    SDL_SetMouseFocus(window);
    SDL_SetKeyboardFocus(window);
    return 0;
}

static void PS5_SetWindowSize(_THIS, SDL_Window *window)
{
    PS5_PinWindow(window);
}

static void PS5_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display, SDL_bool fullscreen)
{
    PS5_PinWindow(window);
}

static void PS5_PumpEvents(_THIS)
{
}

/* ---- the framebuffer, kept and not shown ------------------------------------ */

static void PS5_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    SDL_Surface *surface = (SDL_Surface *)SDL_SetWindowData(window, PS5_FRAMEBUFFER, NULL);
    SDL_FreeSurface(surface);
}

static int PS5_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format, void **pixels, int *pitch)
{
    static int said;
    const Uint32 surface_format = SDL_PIXELFORMAT_RGB888;
    SDL_Surface *surface;
    PS5_DestroyWindowFramebuffer(_this, window);
    surface = SDL_CreateRGBSurfaceWithFormat(0, window->w, window->h, 0, surface_format);
    if (!surface) {
        return -1;
    }
    if (!said) {
        said = 1;
        fprintf(stderr, "[SDL ps5] a window's framebuffer is not shown on this console: draw with Vulkan\n");
    }
    SDL_SetWindowData(window, PS5_FRAMEBUFFER, surface);
    *format = surface_format;
    *pixels = surface->pixels;
    *pitch = surface->pitch;
    return 0;
}

static int PS5_UpdateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    return 0;
}

/* ---- Vulkan ---------------------------------------------------------------- */

static int PS5_Vulkan_LoadLibrary(_THIS, const char *path)
{
    _this->vulkan_config.vkGetInstanceProcAddr = (void *)vk_icdGetInstanceProcAddr;
    _this->vulkan_config.vkEnumerateInstanceExtensionProperties =
        (void *)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    if (!_this->vulkan_config.vkEnumerateInstanceExtensionProperties) {
        return SDL_SetError("the console's Vulkan driver has no vkEnumerateInstanceExtensionProperties");
    }
    SDL_strlcpy(_this->vulkan_config.loader_path, "(the driver linked into the title)",
                SDL_arraysize(_this->vulkan_config.loader_path));
    return 0;
}

static void PS5_Vulkan_UnloadLibrary(_THIS)
{
}

static SDL_bool PS5_Vulkan_GetInstanceExtensions(_THIS, SDL_Window *window, unsigned *count, const char **names)
{
    static const char *const extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME };
    return SDL_Vulkan_GetInstanceExtensions_Helper(count, names, SDL_arraysize(extensions), extensions);
}

static void PS5_Vulkan_GetDrawableSize(_THIS, SDL_Window *window, int *w, int *h)
{
    int mw, mh;
    PS5_ModeSize(&mw, &mh);
    if (w) {
        *w = mw;
    }
    if (h) {
        *h = mh;
    }
}

/* The display's surface: the mode of the size asked for whose refresh is
 * nearest (failing the size, the smallest mode, which comes last), on a
 * plane that shows the display. */
static SDL_bool PS5_Vulkan_CreateSurface(_THIS, SDL_Window *window, VkInstance instance, VkSurfaceKHR *surface)
{
#define GET(name)                                                                       \
    const PFN_##name name = (PFN_##name)vk_icdGetInstanceProcAddr(instance, #name);    \
    if (!name) {                                                                        \
        SDL_SetError("the console's Vulkan driver has no " #name);                     \
        return SDL_FALSE;                                                               \
    }
    GET(vkEnumeratePhysicalDevices)
    GET(vkGetPhysicalDeviceDisplayPropertiesKHR)
    GET(vkGetDisplayModePropertiesKHR)
    GET(vkCreateDisplayPlaneSurfaceKHR)
#undef GET
    const PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR vkGetPhysicalDeviceDisplayPlanePropertiesKHR =
        (PFN_vkGetPhysicalDeviceDisplayPlanePropertiesKHR)vk_icdGetInstanceProcAddr(instance, "vkGetPhysicalDeviceDisplayPlanePropertiesKHR");
    const PFN_vkGetDisplayPlaneSupportedDisplaysKHR vkGetDisplayPlaneSupportedDisplaysKHR =
        (PFN_vkGetDisplayPlaneSupportedDisplaysKHR)vk_icdGetInstanceProcAddr(instance, "vkGetDisplayPlaneSupportedDisplaysKHR");
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDisplayPropertiesKHR display;
    VkDisplayModePropertiesKHR modes[32];
    VkDisplayPlanePropertiesKHR planes[8];
    VkDisplaySurfaceCreateInfoKHR info;
    uint32_t n = 1, plane_count = 0, plane = 0, stack_index = 0, best = 0xFFFFFFFFu, i;
    int want_w, want_h, want_hz, pick = -1;
    VkResult r;

    r = vkEnumeratePhysicalDevices(instance, &n, &phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0 || !phys) {
        SDL_SetError("no Vulkan device (%d)", (int)r);
        return SDL_FALSE;
    }
    n = 1;
    r = vkGetPhysicalDeviceDisplayPropertiesKHR(phys, &n, &display);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
        SDL_SetError("no display (%d)", (int)r);
        return SDL_FALSE;
    }
    n = SDL_arraysize(modes);
    r = vkGetDisplayModePropertiesKHR(phys, display.display, &n, modes);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) {
        SDL_SetError("the display has no modes (%d)", (int)r);
        return SDL_FALSE;
    }
    PS5_WantedMode(&want_w, &want_h, &want_hz);
    for (i = 0; i < n; i++) {
        const VkDisplayModeParametersKHR *p = &modes[i].parameters;
        const uint32_t want_mhz = (uint32_t)want_hz * 1000u;
        uint32_t d;
        fprintf(stderr, "[SDL ps5] mode %u: %ux%u at %u.%03u Hz\n", i, p->visibleRegion.width,
                p->visibleRegion.height, p->refreshRate / 1000u, p->refreshRate % 1000u);
        if ((int)p->visibleRegion.width != want_w || (int)p->visibleRegion.height != want_h) {
            continue;
        }
        d = p->refreshRate > want_mhz ? p->refreshRate - want_mhz : want_mhz - p->refreshRate;
        if (d < best) {
            best = d;
            pick = (int)i;
        }
    }
    if (pick < 0) {
        pick = (int)n - 1;
    }

    SDL_zeroa(planes);
    if (vkGetPhysicalDeviceDisplayPlanePropertiesKHR) {
        plane_count = SDL_arraysize(planes);
        r = vkGetPhysicalDeviceDisplayPlanePropertiesKHR(phys, &plane_count, planes);
        if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
            plane_count = 0;
        }
    }
    for (i = 0; vkGetDisplayPlaneSupportedDisplaysKHR && i < plane_count; i++) {
        VkDisplayKHR shown[4];
        uint32_t shown_count = 4, k;
        int ok = 0;
        if (vkGetDisplayPlaneSupportedDisplaysKHR(phys, i, &shown_count, shown) < 0) {
            continue;
        }
        for (k = 0; k < shown_count && k < 4; k++) {
            ok |= shown[k] == display.display;
        }
        if (ok) {
            plane = i;
            break;
        }
    }
    if (plane < plane_count) {
        stack_index = planes[plane].currentStackIndex;
    }

    SDL_zero(info);
    info.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    info.displayMode = modes[pick].displayMode;
    info.planeIndex = plane;
    info.planeStackIndex = stack_index;
    info.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    info.globalAlpha = 1.0f;
    info.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    info.imageExtent = modes[pick].parameters.visibleRegion;
    r = vkCreateDisplayPlaneSurfaceKHR(instance, &info, NULL, surface);
    if (r != VK_SUCCESS) {
        SDL_SetError("vkCreateDisplayPlaneSurfaceKHR: %d", (int)r);
        return SDL_FALSE;
    }
    s_mode_w = (int)info.imageExtent.width;
    s_mode_h = (int)info.imageExtent.height;
    PS5_PinWindow(window);
    fprintf(stderr, "[SDL ps5] %dx%d at %u.%03u Hz (mode %d of %u), plane %u\n", s_mode_w, s_mode_h,
            modes[pick].parameters.refreshRate / 1000u, modes[pick].parameters.refreshRate % 1000u, pick, n, plane);
    /* The shell's splash screen covers the title until it is told to go. */
    (void)sceSystemServiceHideSplashScreen();
    return SDL_TRUE;
}

/* ---- the driver ---------------------------------------------------------- */

static void PS5_DeleteDevice(SDL_VideoDevice *device)
{
    SDL_free(device);
}

static SDL_VideoDevice *PS5_CreateDevice(void)
{
    SDL_VideoDevice *device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) {
        SDL_OutOfMemory();
        return NULL;
    }
    device->VideoInit = PS5_VideoInit;
    device->VideoQuit = PS5_VideoQuit;
    device->SetDisplayMode = PS5_SetDisplayMode;
    device->PumpEvents = PS5_PumpEvents;
    device->CreateSDLWindow = PS5_CreateWindow;
    device->SetWindowSize = PS5_SetWindowSize;
    device->SetWindowFullscreen = PS5_SetWindowFullscreen;
    device->CreateWindowFramebuffer = PS5_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = PS5_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = PS5_DestroyWindowFramebuffer;
    device->Vulkan_LoadLibrary = PS5_Vulkan_LoadLibrary;
    device->Vulkan_UnloadLibrary = PS5_Vulkan_UnloadLibrary;
    device->Vulkan_GetInstanceExtensions = PS5_Vulkan_GetInstanceExtensions;
    device->Vulkan_CreateSurface = PS5_Vulkan_CreateSurface;
    device->Vulkan_GetDrawableSize = PS5_Vulkan_GetDrawableSize;
    device->free = PS5_DeleteDevice;
    return device;
}

VideoBootStrap PS5_bootstrap = {
    "ps5", "PlayStation 5 display (Vulkan)", PS5_CreateDevice, NULL
};

#endif /* SDL_VIDEO_DRIVER_PS5 */
