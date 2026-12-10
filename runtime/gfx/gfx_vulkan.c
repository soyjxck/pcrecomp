/*
 * gfx_vulkan.c - the gfx interface on Vulkan 1.3 (Linux, Windows, Android;
 * macOS through MoltenVK).
 *
 * Needs dynamic rendering and the dynamic primitive topology (core in 1.3)
 * and VK_KHR_push_descriptor, which every desktop driver, Mesa's lavapipe and
 * MoltenVK have. Shaders come as GLSL 4.50 (caps.lang) and are made SPIR-V
 * here by glslang, a library (Debian's glslang-dev, the Vulkan SDK).
 *
 * Layout of a program's resources, the same for every pipeline (set 0, pushed
 * per draw): binding 0 the vertex constants (u_vc), 1 the pixel constants
 * (u_pc), 2..21 the textures u_t0..u_t19.
 *
 * Frames: two in flight. Each has a command buffer, a fence and rings of
 * mapped memory for what draws bring with them (vertices, indices, constants,
 * pixels on their way into textures); a frame's rings are written again only
 * once its fence says the GPU is done with them. A read-back submits what is
 * recorded and waits, as Direct3D 9's reads did. Pictures are stored top row
 * first and Vulkan's clip-space y points down: shaders negate y (caps.flip_y)
 * and keep z as Direct3D's (0..1).
 *
 * Built with GFX_WITH_VULKAN (and linked with vulkan, glslang and its SPIRV
 * and SPIRV-Tools libraries); without it this file is empty. The commands
 * are looked up (below), so a host with no Vulkan library to link (a games
 * console) builds it with GFX_VULKAN_SDL_LOADER and links glslang only.
 *
 * GFX_VULKAN_WIN32: a Windows host that has a window of its own (the game's,
 * made by the game: gfx_open_desc.window is its HWND) and no SDL. The loader
 * (vulkan-1.dll, which every Vulkan driver installs, 32-bit and 64-bit) is
 * loaded at run time, so nothing is linked for it.
 */
#ifdef GFX_WITH_VULKAN
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define VK_NO_PROTOTYPES
#ifdef GFX_VULKAN_WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#else
#include <vulkan/vulkan.h>
#include <SDL.h>
#include <SDL_vulkan.h>
#endif
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include "gfx.h"

#define FRAMES 2
#define SLOTS GFX_TEX_SLOTS                    /* texture slots (layout 0, Direct3D 9's) */
#define CHECK(call, what) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { snprintf(g_error, sizeof g_error, "%s: VkResult %d", what, (int)r_); return -1; } } while (0)

static char g_error[256];
static gfx_open_desc g_cfg;
#ifdef GFX_VULKAN_WIN32
static HWND g_hwnd;                            /* the host's window */
#define HAVE_WINDOW (g_hwnd != NULL)
#else
static SDL_Window *g_win;
#define HAVE_WINDOW (g_win != NULL)
#endif
static VkInstance g_inst;
static VkPhysicalDevice g_phys;
static VkDevice g_dev;
static VkQueue g_queue;
static uint32_t g_qfamily;
static VkSurfaceKHR g_surface;
static VkPhysicalDeviceProperties g_props;
static VkPhysicalDeviceMemoryProperties g_mem;
static PFN_vkCmdPushDescriptorSetKHR p_vkCmdPushDescriptorSetKHR;
static VkDescriptorSetLayout g_set_layout;
static VkPipelineLayout g_pipe_layout;
static VkCommandPool g_cmd_pool;
static VkFormat g_depth24;                     /* D24S8, or what the device has instead */
static int g_rgba4, g_aniso, g_independent_blend, g_max_targets = 1;
static int g_wireframe, g_depth_clamp, g_depth_bias_clamp, g_cube_arrays;
static int g_scaled = 1;                       /* USCALED/SSCALED vertex formats (Direct3D 9's UBYTE4, SHORT2, SHORT4) */
static int g_queries, g_query_precise;         /* occlusion queries (host query reset), and exact counts */
static int g_geometry;                         /* geometry shaders */
static uint32_t g_max_push = 32;               /* descriptors a push set may hold */
static uint64_t g_sampled, g_targets;          /* the formats the device samples and draws into, a bit each */
static int g_open;

/* ---- the Vulkan commands ----
 * Looked up, not linked: every command is called through a pointer of this
 * file's (p_vkCmdDraw for vkCmdDraw), filled when the backend opens: the
 * device's from vkGetDeviceProcAddr, so they go to the driver with no loader
 * in between. vkGetInstanceProcAddr is the loader's export, or, where the
 * driver is linked into the program and there is no loader (a games console:
 * GFX_VULKAN_SDL_LOADER), the driver's own, which SDL's video driver for that
 * console hands out. A command missing from these lists does not compile
 * (VK_NO_PROTOTYPES). */
#define VK_GLOBAL_COMMANDS(X) X(vkCreateInstance)
#define VK_INSTANCE_COMMANDS(X) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceFeatures2) \
    X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define VK_DEVICE_COMMANDS(X) X(vkAllocateCommandBuffers) X(vkAllocateMemory) \
    X(vkBeginCommandBuffer) X(vkBindBufferMemory) X(vkBindImageMemory) X(vkCmdBeginQuery) \
    X(vkCmdBeginRendering) X(vkCmdBindIndexBuffer) X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers) \
    X(vkCmdBlitImage) X(vkCmdClearAttachments) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdCopyImageToBuffer) X(vkCmdDispatch) \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdEndQuery) X(vkCmdEndRendering) X(vkCmdFillBuffer) \
    X(vkCmdPipelineBarrier) X(vkCmdSetBlendConstants) X(vkCmdSetPrimitiveTopology) X(vkCmdSetScissor) \
    X(vkCmdSetStencilReference) X(vkCmdSetViewport) X(vkCreateBuffer) X(vkCreateBufferView) \
    X(vkCreateCommandPool) X(vkCreateComputePipelines) X(vkCreateDescriptorSetLayout) X(vkCreateFence) \
    X(vkCreateGraphicsPipelines) X(vkCreateImage) X(vkCreateImageView) X(vkCreatePipelineLayout) \
    X(vkCreateQueryPool) X(vkCreateSampler) X(vkCreateSemaphore) X(vkCreateShaderModule) \
    X(vkDestroyBuffer) X(vkDestroyBufferView) X(vkDestroyImage) X(vkDestroyImageView) \
    X(vkDestroyPipeline) X(vkDestroyShaderModule) X(vkDeviceWaitIdle) \
    X(vkEndCommandBuffer) X(vkFreeMemory) X(vkGetBufferMemoryRequirements) X(vkGetDeviceQueue) \
    X(vkGetImageMemoryRequirements) X(vkGetQueryPoolResults) X(vkMapMemory) \
    X(vkQueueSubmit) X(vkResetCommandBuffer) X(vkResetFences) X(vkResetQueryPool) \
    X(vkWaitForFences)
/* Only with a window: the surface's (VK_KHR_surface) and the swapchain's
 * (VK_KHR_swapchain), which a headless instance and device do not have. */
#define VK_SURFACE_COMMANDS(X) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR)
#define VK_SWAPCHAIN_COMMANDS(X) X(vkAcquireNextImageKHR) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) X(vkQueuePresentKHR)
#define VK_POINTER(f) static PFN_##f p_##f;
VK_GLOBAL_COMMANDS(VK_POINTER)
VK_INSTANCE_COMMANDS(VK_POINTER)
VK_DEVICE_COMMANDS(VK_POINTER)
VK_SURFACE_COMMANDS(VK_POINTER)
VK_SWAPCHAIN_COMMANDS(VK_POINTER)
#undef VK_POINTER
#if !defined(GFX_VULKAN_SDL_LOADER) && !defined(GFX_VULKAN_WIN32)
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *name);
#endif
static PFN_vkGetInstanceProcAddr g_gipa;
/* Fills one list's pointers; 0, or -1 with the first that is missing in g_error. */
#define VK_LOOKUP(f) if (!(p_##f = (PFN_##f)get(owner, #f)) && !missing) missing = #f;
static int vk_commands_global(void) {
#ifdef GFX_VULKAN_SDL_LOADER
    /* (headless there is no window, and SDL's video may not be up yet) */
    if (!SDL_WasInit(SDL_INIT_VIDEO) && SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        snprintf(g_error, sizeof g_error, "SDL: %s", SDL_GetError());
        return -1;
    }
    if (SDL_Vulkan_LoadLibrary(NULL) != 0) { snprintf(g_error, sizeof g_error, "no Vulkan: %s", SDL_GetError()); return -1; }
    g_gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
#elif defined(GFX_VULKAN_WIN32)
    /* from the system folder only: never a vulkan-1.dll beside a game */
    HMODULE lib = LoadLibraryExA("vulkan-1.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) { snprintf(g_error, sizeof g_error, "no Vulkan here (no vulkan-1.dll: the graphics driver installs it)"); return -1; }
    g_gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(lib, "vkGetInstanceProcAddr");
#else
    g_gipa = vkGetInstanceProcAddr;
#endif
    if (!g_gipa) { snprintf(g_error, sizeof g_error, "no vkGetInstanceProcAddr"); return -1; }
    const char *missing = NULL;
    VkInstance owner = VK_NULL_HANDLE;
    PFN_vkGetInstanceProcAddr get = g_gipa;
    VK_GLOBAL_COMMANDS(VK_LOOKUP)
    if (missing) { snprintf(g_error, sizeof g_error, "the Vulkan library has no %s", missing); return -1; }
    return 0;
}
static int vk_commands_instance(VkInstance owner) {
    const char *missing = NULL;
    PFN_vkGetInstanceProcAddr get = g_gipa;
    VK_INSTANCE_COMMANDS(VK_LOOKUP)
    if (HAVE_WINDOW) { VK_SURFACE_COMMANDS(VK_LOOKUP) }
    if (missing) { snprintf(g_error, sizeof g_error, "the Vulkan instance has no %s", missing); return -1; }
    return 0;
}
static int vk_commands_device(VkDevice owner) {
    const char *missing = NULL;
    PFN_vkGetDeviceProcAddr get = p_vkGetDeviceProcAddr;
    VK_DEVICE_COMMANDS(VK_LOOKUP)
    if (g_surface) { VK_SWAPCHAIN_COMMANDS(VK_LOOKUP) }
    if (missing) { snprintf(g_error, sizeof g_error, "the Vulkan device has no %s", missing); return -1; }
    return 0;
}
#undef VK_LOOKUP


/* ---- the swapchain ---- */
static VkSwapchainKHR g_swap;
static VkFormat g_swap_fmt;
static VkExtent2D g_swap_ext;
static VkImage g_swap_img[8];
static uint32_t g_nswap;
static int g_swap_vsync = -1, g_swap_stale;

/* ---- memory ---- */
static int memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_mem.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}
static VkDeviceMemory allocate(VkMemoryRequirements req, VkMemoryPropertyFlags want) {
    int t = memory_type(req.memoryTypeBits, want);
    if (t < 0 && (want & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) t = memory_type(req.memoryTypeBits, 0);
    if (t < 0) return VK_NULL_HANDLE;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, req.size, (uint32_t)t };
    VkDeviceMemory m = VK_NULL_HANDLE;
    if (p_vkAllocateMemory(g_dev, &ai, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    return m;
}
static int make_buffer(VkDeviceSize size, VkBufferUsageFlags use, VkMemoryPropertyFlags want, VkBuffer *b, VkDeviceMemory *m, void **map) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, use, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    if (p_vkCreateBuffer(g_dev, &bi, NULL, b) != VK_SUCCESS) return -1;
    VkMemoryRequirements req;
    p_vkGetBufferMemoryRequirements(g_dev, *b, &req);
    if ((*m = allocate(req, want)) == VK_NULL_HANDLE) { p_vkDestroyBuffer(g_dev, *b, NULL); return -1; }
    p_vkBindBufferMemory(g_dev, *b, *m, 0);
    if (map && p_vkMapMemory(g_dev, *m, 0, size, 0, map) != VK_SUCCESS) return -1;
    return 0;
}

/* ---- frames ---- */
enum { R_VERTEX, R_INDEX, R_UNIFORM, R_UPLOAD, R_KINDS };
static const VkDeviceSize g_ring_size[R_KINDS] = { 16u << 20, 4u << 20, 8u << 20, 32u << 20 };
/* A ring is a chain of buffers: a frame that fills one goes on in the next
 * (made the first time, kept after), so nothing is ever submitted half way
 * through a frame for want of room. */
#define CHUNKS 16
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; gfx_buffer h; } chunk_t;
typedef struct { chunk_t chunk[CHUNKS]; int nchunk, cur; VkDeviceSize at; } ring_t;
typedef enum { DEAD_IMAGE, DEAD_BUFFER, DEAD_PIPELINE, DEAD_SHADER, DEAD_VIEW, DEAD_BUFVIEW } dead_kind;
typedef struct { dead_kind kind; uint64_t a, b, c; } dead_t;
typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired, rendered;
    ring_t ring[R_KINDS];
    dead_t *dead;
    int ndead, capdead;
    int recording, submitted;
} frame_t;
static frame_t g_frame[FRAMES];
static int g_fi;                               /* the frame being recorded */
#define F (&g_frame[g_fi])

/* An object a command may still use is destroyed once that command is done:
 * with the frame being recorded, when it is next begun (after its fence).
 * Between a frame's submission and the next one's first command, the frame
 * that may use it is the one just submitted, which may still be running:
 * the next frame's list is emptied as that frame begins, before the one
 * just submitted is waited for, so the object goes with the frame before. */
static void bury(dead_kind k, uint64_t a, uint64_t b, uint64_t c) {
    frame_t *f = F->recording ? F : &g_frame[(g_fi + FRAMES - 1) % FRAMES];
    if (f->ndead == f->capdead) {
        int cap = f->capdead ? f->capdead * 2 : 64;
        dead_t *d = realloc(f->dead, (size_t)cap * sizeof *d);
        if (!d) return;
        f->dead = d, f->capdead = cap;
    }
    f->dead[f->ndead++] = (dead_t){ k, a, b, c };
}
static void bury_now(frame_t *f) {
    for (int i = 0; i < f->ndead; i++) {
        dead_t *d = &f->dead[i];
        switch (d->kind) {
        case DEAD_IMAGE:
            if (d->c) p_vkDestroyImageView(g_dev, (VkImageView)(uintptr_t)d->c, NULL);
            p_vkDestroyImage(g_dev, (VkImage)(uintptr_t)d->a, NULL);
            p_vkFreeMemory(g_dev, (VkDeviceMemory)(uintptr_t)d->b, NULL);
            break;
        case DEAD_BUFFER:
            p_vkDestroyBuffer(g_dev, (VkBuffer)(uintptr_t)d->a, NULL);
            p_vkFreeMemory(g_dev, (VkDeviceMemory)(uintptr_t)d->b, NULL);
            break;
        case DEAD_PIPELINE: p_vkDestroyPipeline(g_dev, (VkPipeline)(uintptr_t)d->a, NULL); break;
        case DEAD_SHADER: p_vkDestroyShaderModule(g_dev, (VkShaderModule)(uintptr_t)d->a, NULL); break;
        case DEAD_VIEW: p_vkDestroyImageView(g_dev, (VkImageView)(uintptr_t)d->a, NULL); break;
        case DEAD_BUFVIEW: p_vkDestroyBufferView(g_dev, (VkBufferView)(uintptr_t)d->a, NULL); break;
        }
    }
    f->ndead = 0;
}

/* ---- handles ---- */
typedef struct {
    int used;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageView view_s;                        /* a depth texture's view for sampling: depth alone */
    VkComponentMapping comps;                  /* the swizzle it is sampled through */
    VkFormat fmt;
    VkImageAspectFlags aspect;
    VkImageLayout layout;
    int w, h, levels, layers;                  /* layers: an array's (a cube's six faces each), else 1 */
    int depth;                                 /* a 3D texture's slices */
    int type;                                  /* GFX_TEX_* */
    int general;                               /* kept in GENERAL layout: a target of many levels or layers (one
                                                * part drawn into while another is read), or an image */
    gfx_format gfmt;
    unsigned use;
} tex_t;
typedef struct { int used; VkBuffer buf; VkDeviceMemory mem; VkDeviceSize size; int stream; } buf_t;
/* slot: what each texture slot of a shader is declared as (GFX_TEX_* + 1; 0 unused) */
/* inputs, ints, uints: the vertex stage's input locations, a bit each, and which are integers */
typedef struct { int used; VkShaderModule mod; gfx_stage st; uint8_t slot[SLOTS]; uint32_t inputs, ints, uints; } shd_t;
/* a pipeline: graphics, or compute (then d.vs is its shader); its pipeline layout (Direct3D 9's, or its gfx_layout's) */
/* constants: the binding of the constant inputs (vertex_constants), -1 for none */
typedef struct { int used, compute; gfx_pipeline_desc d; VkPipeline pipe; VkPipelineLayout pl; uint8_t slot[SLOTS]; unsigned streams;
                 int constants; } pipe_t;
#define MAX_TEX 16384
#define MAX_BUF 8192
#define MAX_SHD 2048
#define MAX_PIPE 4096
static tex_t g_tex[MAX_TEX];
static buf_t g_buf[MAX_BUF];
static shd_t g_shd[MAX_SHD];
static pipe_t g_pipe[MAX_PIPE];
static int g_ntex, g_nbuf, g_nshd, g_npipe;
#define SLOT(table, n, h) ((h) && (h) <= (uint32_t)(n) && table[(h) - 1].used ? &table[(h) - 1] : NULL)
static tex_t *T(gfx_texture h) { return SLOT(g_tex, g_ntex, h); }
static buf_t *B(gfx_buffer h) { return SLOT(g_buf, g_nbuf, h); }
static int new_slot(void *table, size_t elem, int *n, int max) {
    uint8_t *t = (uint8_t *)table;
    for (int i = 0; i < *n; i++) if (!*(int *)(t + (size_t)i * elem)) return i;
    if (*n >= max) return -1;
    return (*n)++;
}
/* Each ring buffer of vertices or indices has a handle of its own, so that a
 * draw names the buffer its data went into. */
static gfx_buffer stream_handle(VkBuffer b) {
    int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
    if (i < 0) return 0;
    memset(&g_buf[i], 0, sizeof g_buf[i]);
    g_buf[i].used = 1, g_buf[i].stream = 1, g_buf[i].buf = b;
    return (gfx_buffer)(i + 1);
}

/* ---- samplers, by what they do ---- */
static struct { gfx_sampler s; VkSampler v; } g_samplers[256];
static int g_nsamplers;
static VkSampler sampler_for(const gfx_sampler *s, int levels) {
    gfx_sampler k = *s;
    if (levels <= 1) k.mip = GFX_MIP_NONE;
    for (int i = 0; i < g_nsamplers; i++) if (!memcmp(&g_samplers[i].s, &k, sizeof k)) return g_samplers[i].v;
    static const VkSamplerAddressMode wrap[] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                                 VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER };
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = k.mag == GFX_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = k.min == GFX_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = k.mip == GFX_MIP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = wrap[k.u & 3], si.addressModeV = wrap[k.v & 3], si.addressModeW = wrap[k.w & 3];
    si.anisotropyEnable = g_aniso && k.aniso > 1;
    si.maxAnisotropy = k.aniso > 1 ? (float)k.aniso : 1.0f;
    si.minLod = k.lod_limits && k.min_lod > 0.0f ? k.min_lod : 0.0f;
    si.maxLod = k.mip == GFX_MIP_NONE ? si.minLod + 0.25f : k.lod_limits ? (k.max_lod > si.minLod ? k.max_lod : si.minLod) : VK_LOD_CLAMP_NONE;
    /* (no mips: the one level from min_lod, as GL's MAX_LEVEL) */
    float most = g_props.limits.maxSamplerLodBias;
    si.mipLodBias = k.lod_bias > most ? most : k.lod_bias < -most ? -most : k.lod_bias;
    static const VkBorderColor border[3] = { VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
                                             VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE };
    si.borderColor = border[k.border < 3 ? k.border : 0];
    si.compareEnable = k.compare != 0;
    si.compareOp = (VkCompareOp)(k.compare ? k.compare - 1 : 0);
    VkSampler v = VK_NULL_HANDLE;
    p_vkCreateSampler(g_dev, &si, NULL, &v);
    if (g_nsamplers < 256) g_samplers[g_nsamplers].s = k, g_samplers[g_nsamplers].v = v, g_nsamplers++;
    return v;
}

/* ---- what the device has been asked for ---- */
static struct {
    gfx_texture color[GFX_MAX_TARGETS], depth;
    VkImageView cview[GFX_MAX_TARGETS], dview;     /* targets as views (none: the texture's level 0) */
    int tw, th;                                    /* their size (0: the first target's) */
    int ncolor;
    unsigned stencil_ref;
    int vx, vy, vw, vh;
    float zn, zf;
    int scissor, sx, sy, sw, sh;
    float bcolor[4];
    int pipe;
    struct { gfx_texture t; gfx_sampler s; } tex[SLOTS];
    float consts[GFX_CONST_STAGES][1024][4];
    int nconsts[GFX_CONST_STAGES];
    uint32_t version[GFX_CONST_STAGES];
} g_want;
/* what the command buffer has been told */
static struct {
    int in_pass;
    gfx_texture color[GFX_MAX_TARGETS], depth;
    VkImageView cview[GFX_MAX_TARGETS], dview;
    int ncolor;
    VkPipeline pipe;
    uint32_t sent_version[GFX_CONST_STAGES];         /* + 1: 0 none this frame */
    VkDeviceSize const_at[GFX_CONST_STAGES], const_size[GFX_CONST_STAGES];
    VkBuffer const_buf[GFX_CONST_STAGES];
} g_cur;
/* 1x1 black, a 2D texture, a cube and a volume: what a shader's sampler
 * reads when the draw gives it nothing, or something of another kind. */
static gfx_texture g_dummy[4];                 /* 2D, cube, 3D, and a depth texture (at 1: lit) for a shadow sampler */
static int is_target(gfx_texture h) {
    for (int c = 0; c < g_want.ncolor; c++) if (g_want.color[c] == h) return 1;
    return 0;
}

/* ---- recording ---- */
static VkCommandBuffer cmd(void) {
    frame_t *f = F;
    if (!f->recording) {
        if (f->submitted) {
            p_vkWaitForFences(g_dev, 1, &f->fence, VK_TRUE, UINT64_MAX);
            f->submitted = 0;
        }
        bury_now(f);
        for (int k = 0; k < R_KINDS; k++) f->ring[k].at = 0, f->ring[k].cur = 0;
        p_vkResetFences(g_dev, 1, &f->fence);
        p_vkResetCommandBuffer(f->cmd, 0);
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
        p_vkBeginCommandBuffer(f->cmd, &bi);
        f->recording = 1;
        memset(g_cur.sent_version, 0, sizeof g_cur.sent_version);
        g_cur.pipe = VK_NULL_HANDLE;
    }
    return f->cmd;
}
/* ---- occlusion queries ----
 * A Vulkan query lives within one render pass instance; a Direct3D one may
 * run across a change of targets. So a query counts in segments: one slot
 * of the pool for each pass it is counting in, summed when read. Slots are
 * taken in turn from a ring (reset from the host as they are taken). */
#define QSLOTS 4096
#define QSEGS 8
typedef struct { int used, counting, open, ended, nseg; uint32_t seg[QSEGS]; uint64_t submit; } qry_t;
#define MAX_QRY 1024
static qry_t g_qry[MAX_QRY];
static int g_nqry;
static VkQueryPool g_qpool;
static uint32_t g_qnext;
static gfx_query g_counting;
static uint64_t g_submits;                     /* command buffers submitted so far */
static void query_open(void) {                 /* in a pass: the counting query's next segment begins */
    qry_t *q = g_counting ? &g_qry[g_counting - 1] : NULL;
    if (!q || q->open || q->nseg >= QSEGS) return;
    uint32_t s = g_qnext++ % QSLOTS;
    p_vkResetQueryPool(g_dev, g_qpool, s, 1);
    p_vkCmdBeginQuery(F->cmd, g_qpool, s, g_query_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    q->seg[q->nseg++] = s, q->open = 1;
}
static void query_close(void) {                /* the pass ends: so does the counting query's segment */
    qry_t *q = g_counting ? &g_qry[g_counting - 1] : NULL;
    if (q && q->open) p_vkCmdEndQuery(F->cmd, g_qpool, q->seg[q->nseg - 1]), q->open = 0;
}
static void end_pass(void) {
    if (g_cur.in_pass) query_close(), p_vkCmdEndRendering(F->cmd), g_cur.in_pass = 0;
}
/* A layout change, with the broad stages a game of this age never notices. */
static void to_layout(tex_t *t, VkImageLayout to) {
    if (t->general && to != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) to = VK_IMAGE_LAYOUT_GENERAL;
    if (t->layout == to) return;
    end_pass();
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = t->layout, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->img;
    b.subresourceRange = (VkImageSubresourceRange){ t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    p_vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    t->layout = to;
}
static void buffer_barrier(void) {
    VkMemoryBarrier m = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    p_vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &m, 0, NULL, 0, NULL);
}
/* Room in this frame's ring, in its current buffer or the next. */
static int make_buffer(VkDeviceSize size, VkBufferUsageFlags use, VkMemoryPropertyFlags want, VkBuffer *b, VkDeviceMemory *m, void **map);
static gfx_buffer stream_handle(VkBuffer b);
static const VkBufferUsageFlags g_ring_use[R_KINDS] = {         /* (each may be copied from: a dynamic buffer's contents) */
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_BUFFER_USAGE_TRANSFER_SRC_BIT };
static int chunk_make(int k, chunk_t *c) {
    void *map = NULL;
    if (make_buffer(g_ring_size[k], g_ring_use[k], VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    &c->buf, &c->mem, &map) != 0) return -1;
    c->map = (uint8_t *)map;
    c->h = k == R_VERTEX || k == R_INDEX || k == R_UNIFORM ? stream_handle(c->buf) : 0;
    return 0;
}
static VkDeviceSize ring_put(int k, const void *src, VkDeviceSize n, VkDeviceSize align) {
    cmd();
    ring_t *r = &F->ring[k];
    VkDeviceSize at = (r->at + align - 1) / align * align;
    if (at + n > g_ring_size[k]) {
        if (n > g_ring_size[k] || r->cur + 1 >= CHUNKS) {
            fprintf(stderr, "[vulkan] %llu bytes do not fit a ring\n", (unsigned long long)n);
            return 0;
        }
        if (r->cur + 1 >= r->nchunk) {
            if (chunk_make(k, &r->chunk[r->nchunk]) != 0) { fprintf(stderr, "[vulkan] no memory for a ring\n"); return 0; }
            r->nchunk++;
        }
        r->cur++, at = 0;
    }
    if (src) memcpy(r->chunk[r->cur].map + at, src, (size_t)n);
    r->at = at + n;
    return at;
}
#define RING(k) (&F->ring[k].chunk[F->ring[k].cur])

static void submit(int present_wait) {
    frame_t *f = F;
    if (!f->recording) return;
    end_pass();
    p_vkEndCommandBuffer(f->cmd);
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1, si.pCommandBuffers = &f->cmd;
    if (present_wait) {
        si.waitSemaphoreCount = 1, si.pWaitSemaphores = &f->acquired, si.pWaitDstStageMask = &stage;
        si.signalSemaphoreCount = 1, si.pSignalSemaphores = &f->rendered;
    }
    p_vkQueueSubmit(g_queue, 1, &si, f->fence);
    f->recording = 0, f->submitted = 1, g_submits++;
}
static void submit_and_wait(void) {
    submit(0);
    frame_t *f = F;
    if (f->submitted) p_vkWaitForFences(g_dev, 1, &f->fence, VK_TRUE, UINT64_MAX), f->submitted = 0;
}

/* ---- opening ---- */
static int pick_device(void) {
    uint32_t n = 0;
    p_vkEnumeratePhysicalDevices(g_inst, &n, NULL);
    if (!n) { snprintf(g_error, sizeof g_error, "no Vulkan device"); return -1; }
    VkPhysicalDevice devs[16];
    if (n > 16) n = 16;
    p_vkEnumeratePhysicalDevices(g_inst, &n, devs);
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        p_vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        uint32_t nq = 0;
        p_vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, NULL);
        VkQueueFamilyProperties q[16];
        if (nq > 16) nq = 16;
        p_vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, q);
        for (uint32_t f = 0; f < nq; f++) {
            VkBool32 present = VK_TRUE;
            if (g_surface) p_vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], f, g_surface, &present);
            if (!(q[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
            int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
            if (score > best_score) best = (int)i, best_score = score, g_qfamily = f;
            break;
        }
    }
    if (best < 0) { snprintf(g_error, sizeof g_error, "no Vulkan 1.3 device that can draw%s", g_surface ? " to the window" : ""); return -1; }
    g_phys = devs[best];
    p_vkGetPhysicalDeviceProperties(g_phys, &g_props);
    p_vkGetPhysicalDeviceMemoryProperties(g_phys, &g_mem);
    return 0;
}
static int format_has(VkFormat f, VkFormatFeatureFlags want) {
    VkFormatProperties p;
    p_vkGetPhysicalDeviceFormatProperties(g_phys, f, &p);
    return (p.optimalTilingFeatures & want) == want;
}
static int make_swapchain(int vsync);
static void vk_drawable_size(int *w, int *h);
static VkFormat vk_format(gfx_format f);
static gfx_texture vk_texture_create(const gfx_texture_desc *d);
static void vk_texture_upload(gfx_texture h, int level, int layer, int x, int y, int w, int hh, const void *px, int row_bytes);
static gfx_view vk_view_create(const gfx_view_desc *d);
static gfx_view g_stand_in[5][4];              /* (stand_in below) */
static gfx_buffer g_vertex_constants;          /* (0,0,0,1): vertex inputs a layout leaves out (vk_pipeline_create) */
static gfx_buffer vk_buffer_create(gfx_buffer_kind k, size_t size, const void *data);
static int vk_open(const gfx_open_desc *d) {
    g_cfg = *d;
    const char *exts[16];
    uint32_t next = 0;
    if (!d->headless) {
#ifdef GFX_VULKAN_WIN32
        if (!d->window || !IsWindow((HWND)d->window)) { snprintf(g_error, sizeof g_error, "no window to draw into"); goto fail; }
        g_hwnd = (HWND)d->window;
        exts[0] = VK_KHR_SURFACE_EXTENSION_NAME, exts[1] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
        next = 2;
#else
        if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) { snprintf(g_error, sizeof g_error, "SDL: %s", SDL_GetError()); goto fail; }
        g_win = SDL_CreateWindow(d->title ? d->title : "Direct3D", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, d->w, d->h,
                                 SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
        if (!g_win) { snprintf(g_error, sizeof g_error, "no window: %s", SDL_GetError()); goto fail; }
        unsigned n = 12;
        if (!SDL_Vulkan_GetInstanceExtensions(g_win, &n, exts)) { snprintf(g_error, sizeof g_error, "SDL: %s", SDL_GetError()); goto fail; }
        next = n;
#endif
    }
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, d->title ? d->title : "Direct3D", 1, "pcrecomp", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, next, exts };
    if (vk_commands_global() != 0) goto fail;
    if (p_vkCreateInstance(&ii, NULL, &g_inst) != VK_SUCCESS) { snprintf(g_error, sizeof g_error, "no Vulkan instance"); goto fail; }
    if (vk_commands_instance(g_inst) != 0) goto fail;
#ifdef GFX_VULKAN_WIN32
    if (g_hwnd) {
        PFN_vkCreateWin32SurfaceKHR make = (PFN_vkCreateWin32SurfaceKHR)g_gipa(g_inst, "vkCreateWin32SurfaceKHR");
        VkWin32SurfaceCreateInfoKHR wi = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, NULL, 0,
                                           (HINSTANCE)GetWindowLongPtrW(g_hwnd, GWLP_HINSTANCE), g_hwnd };
        if (!wi.hinstance) wi.hinstance = GetModuleHandleW(NULL);
        if (!make || make(g_inst, &wi, NULL, &g_surface) != VK_SUCCESS) { snprintf(g_error, sizeof g_error, "no surface for the window"); goto fail; }
    }
#else
    if (g_win && !SDL_Vulkan_CreateSurface(g_win, g_inst, &g_surface)) { snprintf(g_error, sizeof g_error, "no surface: %s", SDL_GetError()); goto fail; }
#endif
    if (pick_device() != 0) goto fail;

    VkPhysicalDeviceVulkan12Features have12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceFeatures2 have2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &have12 };
    p_vkGetPhysicalDeviceFeatures2(g_phys, &have2);
    VkPhysicalDeviceFeatures have = have2.features;
    g_aniso = have.samplerAnisotropy;
    g_independent_blend = have.independentBlend;
    g_queries = have12.hostQueryReset, g_query_precise = g_queries && have.occlusionQueryPrecise;
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    f12.hostQueryReset = have12.hostQueryReset;
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12 };
    f13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13 };
    f2.features.occlusionQueryPrecise = have.occlusionQueryPrecise;
    f2.features.textureCompressionBC = have.textureCompressionBC;      /* DXT and its kin, kept as they come */
    f2.features.geometryShader = have.geometryShader, g_geometry = have.geometryShader;
    f2.features.samplerAnisotropy = have.samplerAnisotropy;
    f2.features.fillModeNonSolid = have.fillModeNonSolid;
    f2.features.independentBlend = have.independentBlend;     /* a write mask and a blend for each target */
    f2.features.depthClamp = have.depthClamp, g_depth_clamp = have.depthClamp;
    f2.features.depthBiasClamp = have.depthBiasClamp, g_depth_bias_clamp = have.depthBiasClamp;
    g_wireframe = have.fillModeNonSolid;
    /* what translated Direct3D 10/11 shaders use: clip and cull distances, stores from the
     * pixel stage, images read and written without a format, cube arrays, gathers with
     * offsets, doubles */
    f2.features.shaderClipDistance = have.shaderClipDistance, f2.features.shaderCullDistance = have.shaderCullDistance;
    f2.features.fragmentStoresAndAtomics = have.fragmentStoresAndAtomics;
    f2.features.vertexPipelineStoresAndAtomics = have.vertexPipelineStoresAndAtomics;
    f2.features.shaderStorageImageWriteWithoutFormat = have.shaderStorageImageWriteWithoutFormat;
    f2.features.shaderStorageImageReadWithoutFormat = have.shaderStorageImageReadWithoutFormat;
    f2.features.imageCubeArray = have.imageCubeArray, g_cube_arrays = have.imageCubeArray;
    f2.features.shaderImageGatherExtended = have.shaderImageGatherExtended;
    f2.features.shaderFloat64 = have.shaderFloat64;
    VkFormatProperties fp;
    p_vkGetPhysicalDeviceFormatProperties(g_phys, VK_FORMAT_R8G8B8A8_USCALED, &fp);
    g_scaled = (fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    if (!g_scaled) fprintf(stderr, "[vulkan] no scaled vertex formats here: UBYTE4 and SHORT2/4 attributes are read as integers\n");
    const char *dexts[] = { VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, g_qfamily, 1, &prio };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qi, 0, NULL, g_surface ? 2u : 1u, dexts, NULL };
    if (p_vkCreateDevice(g_phys, &di, NULL, &g_dev) != VK_SUCCESS) { snprintf(g_error, sizeof g_error, "no Vulkan device made (push descriptors?)"); goto fail; }
    if (vk_commands_device(g_dev) != 0) goto fail;
    p_vkGetDeviceQueue(g_dev, g_qfamily, 0, &g_queue);
    p_vkCmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)p_vkGetDeviceProcAddr(g_dev, "vkCmdPushDescriptorSetKHR");
    {
        VkPhysicalDevicePushDescriptorPropertiesKHR pp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR };
        VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &pp };
        p_vkGetPhysicalDeviceProperties2(g_phys, &p2);
        if (pp.maxPushDescriptors) g_max_push = pp.maxPushDescriptors;
    }
    if (!p_vkCmdPushDescriptorSetKHR) { snprintf(g_error, sizeof g_error, "no vkCmdPushDescriptorSetKHR"); goto fail; }

    g_depth24 = format_has(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ? VK_FORMAT_D24_UNORM_S8_UINT
                                                                                                       : VK_FORMAT_D32_SFLOAT_S8_UINT;
    g_rgba4 = format_has(VK_FORMAT_R4G4B4A4_UNORM_PACK16, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT);
    /* what each format does here (the compressed ones need the feature on as well) */
    for (int f = GFX_FMT_RGBA8; f < GFX_FMT_COUNT; f++) {
        VkFormat vf = vk_format((gfx_format)f);
        if (vf == VK_FORMAT_UNDEFINED || (gfx_format_compressed((gfx_format)f) && !have.textureCompressionBC)) continue;
        if (gfx_format_is_depth((gfx_format)f)) {
            if (format_has(vf, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) g_targets |= 1ull << f;
            continue;
        }
        /* integer formats are fetched, not filtered, and never blended */
        int in = gfx_format_integer((gfx_format)f);
        if (format_has(vf, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                           (in ? 0 : VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)))
            g_sampled |= 1ull << f;
        if (format_has(vf, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                           (in ? 0 : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)))
            g_targets |= 1ull << f;
    }
    g_max_targets = (int)(g_props.limits.maxColorAttachments < GFX_MAX_TARGETS ? g_props.limits.maxColorAttachments : GFX_MAX_TARGETS);

    /* the one resource layout */
    VkDescriptorSetLayoutBinding lb[2 + SLOTS];
    lb[0] = (VkDescriptorSetLayoutBinding){ 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    lb[1] = (VkDescriptorSetLayoutBinding){ 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    for (int i = 0; i < SLOTS; i++)
        lb[2 + i] = (VkDescriptorSetLayoutBinding){ (uint32_t)(2 + i), VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                           VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 2 + SLOTS, lb };
    if (p_vkCreateDescriptorSetLayout(g_dev, &li, NULL, &g_set_layout) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &g_set_layout, 0, NULL };
    if (p_vkCreatePipelineLayout(g_dev, &pli, NULL, &g_pipe_layout) != VK_SUCCESS) goto fail;

    VkCommandPoolCreateInfo ci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g_qfamily };
    if (p_vkCreateCommandPool(g_dev, &ci, NULL, &g_cmd_pool) != VK_SUCCESS) goto fail;
    for (int i = 0; i < FRAMES; i++) {
        frame_t *f = &g_frame[i];
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, g_cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
        VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (p_vkAllocateCommandBuffers(g_dev, &ai, &f->cmd) != VK_SUCCESS || p_vkCreateFence(g_dev, &fi, NULL, &f->fence) != VK_SUCCESS ||
            p_vkCreateSemaphore(g_dev, &si, NULL, &f->acquired) != VK_SUCCESS || p_vkCreateSemaphore(g_dev, &si, NULL, &f->rendered) != VK_SUCCESS)
            goto fail;
        for (int k = 0; k < R_KINDS; k++) {
            if (chunk_make(k, &f->ring[k].chunk[0]) != 0) { snprintf(g_error, sizeof g_error, "no memory for the rings"); goto fail; }
            f->ring[k].nchunk = 1;
        }
    }
    glslang_initialize_process();
    if (g_queries) {
        VkQueryPoolCreateInfo qp = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_OCCLUSION, QSLOTS, 0 };
        if (p_vkCreateQueryPool(g_dev, &qp, NULL, &g_qpool) != VK_SUCCESS) g_queries = 0;
    }
    {
        gfx_texture_desc dd = { 1, 1, 1, GFX_FMT_D16, GFX_USE_DEPTH | GFX_USE_SAMPLED };
        g_dummy[3] = vk_texture_create(&dd);
    }
    for (int k = 0; k < 3; k++) {
        static const uint8_t black[4] = { 0, 0, 0, 255 };
        gfx_texture_desc dd = { 1, 1, 1, GFX_FMT_RGBA8, GFX_USE_SAMPLED, k, 1 };
        if ((g_dummy[k] = vk_texture_create(&dd)) != 0)
            for (int l = 0; l < (k == GFX_TEX_CUBE ? 6 : 1); l++) vk_texture_upload(g_dummy[k], 0, l, 0, 0, 1, 1, black, 4);
    }
    /* stand-ins for Direct3D 10/11's empty bindings: every view type, float, depth, int, uint (zeros) */
    for (int vt = 0; vt < 5; vt++)
        for (int cls = 0; cls < 4; cls++) {
            if ((vt == GFX_VIEW_CUBE_ARRAY && !g_cube_arrays) || (vt == GFX_VIEW_3D && cls == 1)) continue;
            static const gfx_format fmt[4] = { GFX_FMT_RGBA8, GFX_FMT_D16, GFX_FMT_RGBA32I, GFX_FMT_RGBA8UI };
            static const uint8_t zeros[16];
            gfx_texture_desc dd = { 1, 1, 1, fmt[cls], cls == 1 ? GFX_USE_DEPTH | GFX_USE_SAMPLED : GFX_USE_SAMPLED };
            dd.type = vt == GFX_VIEW_CUBE || vt == GFX_VIEW_CUBE_ARRAY ? GFX_TEX_CUBE : vt == GFX_VIEW_3D ? GFX_TEX_3D : GFX_TEX_2D;
            dd.depth = 1, dd.layers = vt == GFX_VIEW_CUBE_ARRAY ? 6 : 0;
            gfx_texture tx = vk_texture_create(&dd);
            if (!tx) continue;
            int bytes, block;
            bytes = gfx_format_bytes(fmt[cls], &block);
            if (cls != 1)
                for (int l = 0; l < (dd.type == GFX_TEX_CUBE ? 6 : 1); l++) vk_texture_upload(tx, 0, l, 0, 0, 1, 1, zeros, bytes);
            gfx_view_desc vd = { tx, vt };
            g_stand_in[vt][cls] = vk_view_create(&vd);
        }
    {
        /* what a vertex input the layout leaves out reads (vk_pipeline_create):
         * (0,0,0,1) as floats, then as 32-bit integers */
        static const float k[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        static const int32_t one[4] = { 0, 0, 0, 1 };
        uint8_t data[32];
        memcpy(data, k, 16), memcpy(data + 16, one, 16);
        g_vertex_constants = vk_buffer_create(GFX_BUF_VERTEX, sizeof data, data);
    }
    if (g_surface && make_swapchain(1) != 0) goto fail;
    g_open = 1;
    fprintf(stderr, "[d3d9] Vulkan %u.%u, %s (%s)\n", VK_VERSION_MAJOR(g_props.apiVersion), VK_VERSION_MINOR(g_props.apiVersion),
            g_props.deviceName, d->headless ? "no window" : "window");
    return 0;
fail:
    fprintf(stderr, "[vulkan] %s\n", g_error[0] ? g_error : "could not open");
    return -1;
}

static int make_swapchain(int vsync) {
    VkSurfaceCapabilitiesKHR caps;
    p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, g_surface, &caps);
    uint32_t nf = 0;
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    p_vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &nf, fmts);
    VkSurfaceFormatKHR fmt = fmts[0];
    for (uint32_t i = 0; i < nf; i++)                  /* plain 8-bit, not sRGB: the game's numbers are what it shows */
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM) { fmt = fmts[i]; break; }
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;  /* always there */
    if (!vsync) {
        uint32_t nm = 0;
        VkPresentModeKHR modes[16];
        p_vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &nm, NULL);
        if (nm > 16) nm = 16;
        p_vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &nm, modes);
        for (uint32_t i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
        for (uint32_t i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR && mode != VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
    }
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        int w, h;
        vk_drawable_size(&w, &h);
        ext.width = (uint32_t)w, ext.height = (uint32_t)h;
    }
    if (!ext.width || !ext.height) return 0;           /* minimised: none for now */
    uint32_t n = caps.minImageCount + 1;
    if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;
    VkSwapchainCreateInfoKHR si = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    si.surface = g_surface, si.minImageCount = n, si.imageFormat = fmt.format, si.imageColorSpace = fmt.colorSpace;
    si.imageExtent = ext, si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    si.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, si.preTransform = caps.currentTransform;
    si.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, si.presentMode = mode, si.clipped = VK_TRUE, si.oldSwapchain = g_swap;
    VkSwapchainKHR sc;
    if (p_vkCreateSwapchainKHR(g_dev, &si, NULL, &sc) != VK_SUCCESS) { snprintf(g_error, sizeof g_error, "no swapchain"); return -1; }
    if (g_swap) p_vkDeviceWaitIdle(g_dev), p_vkDestroySwapchainKHR(g_dev, g_swap, NULL);
    g_swap = sc, g_swap_fmt = fmt.format, g_swap_ext = ext, g_swap_vsync = vsync, g_swap_stale = 0;
    g_nswap = 8;
    p_vkGetSwapchainImagesKHR(g_dev, g_swap, &g_nswap, g_swap_img);
    return 0;
}

static void vk_caps(gfx_caps *c) {
    c->name = "Vulkan";
    c->lang = GFX_LANG_GLSL_VK450;
    c->flip_y = 1;                                     /* Vulkan's clip-space y points down: -1 is the first stored row */
    c->z_minus1 = 0;
    c->max_texture = (int)g_props.limits.maxImageDimension2D;
    c->rgba4 = g_rgba4;
    c->max_targets = g_max_targets;
    c->write_mask_each = g_independent_blend;
    c->queries = g_queries, c->query_exact = g_query_precise;
    c->sampled = g_sampled, c->target = g_targets;
    c->geometry = g_geometry, c->compute = c->storage = 1, c->views = 1;
    c->wireframe = g_wireframe, c->depth_clamp = g_depth_clamp, c->blend_each = g_independent_blend;
    c->depth_bias_clamp = g_depth_bias_clamp;
    c->texel_buffers = 1;
    c->uniform_align = (int)g_props.limits.minUniformBufferOffsetAlignment;
    c->lang11 = GFX_LANG_GLSL_VK450;
    /* one set: each stage a range of 64 numbers, its kinds within it */
    static const uint16_t within[GFX_RES_KINDS - 1] = { 0, 16, 56, 48 };          /* uniforms, sampled, storage, images */
    for (int s = 0; s < GFX_STAGES; s++)
        for (int k = 0; k < GFX_RES_KINDS - 1; k++) c->binding_base[s][k] = (uint16_t)(64 * s + within[k]);
}
#ifdef GFX_VULKAN_WIN32
static void *vk_window(void) { return NULL; }          /* the host's own: it has it */
static void vk_drawable_size(int *w, int *h) {
    RECT r;
    *w = *h = 0;
    if (g_hwnd && GetClientRect(g_hwnd, &r)) *w = r.right - r.left, *h = r.bottom - r.top;
}
#else
static void *vk_window(void) { return g_win; }
static void vk_drawable_size(int *w, int *h) {
    *w = *h = 0;
    if (g_win) SDL_Vulkan_GetDrawableSize(g_win, w, h);
}
#endif
static const char *vk_last_error(void) { return g_error; }
static void vk_leave(int waiting) { (void)waiting; }  /* nothing belongs to a thread */

/* ---- textures ---- */
static VkFormat vk_format(gfx_format f) {
    switch (f) {
    case GFX_FMT_RGBA8: return VK_FORMAT_R8G8B8A8_UNORM;
    case GFX_FMT_RGBA4: return g_rgba4 ? VK_FORMAT_R4G4B4A4_UNORM_PACK16 : VK_FORMAT_R8G8B8A8_UNORM;
    case GFX_FMT_D16: return VK_FORMAT_D16_UNORM;
    case GFX_FMT_D24S8: return g_depth24;
    case GFX_FMT_BC1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case GFX_FMT_BC2: return VK_FORMAT_BC2_UNORM_BLOCK;
    case GFX_FMT_BC3: return VK_FORMAT_BC3_UNORM_BLOCK;
    case GFX_FMT_BC4: return VK_FORMAT_BC4_UNORM_BLOCK;
    case GFX_FMT_BC5: return VK_FORMAT_BC5_UNORM_BLOCK;
    case GFX_FMT_RGBA16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case GFX_FMT_RG16F: return VK_FORMAT_R16G16_SFLOAT;
    case GFX_FMT_R16F: return VK_FORMAT_R16_SFLOAT;
    case GFX_FMT_RGBA32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case GFX_FMT_RG32F: return VK_FORMAT_R32G32_SFLOAT;
    case GFX_FMT_R32F: return VK_FORMAT_R32_SFLOAT;
    case GFX_FMT_RGB10A2: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;     /* R in the low bits */
    case GFX_FMT_RGBA16: return VK_FORMAT_R16G16B16A16_UNORM;
    case GFX_FMT_RG16: return VK_FORMAT_R16G16_UNORM;
    case GFX_FMT_R16: return VK_FORMAT_R16_UNORM;
    case GFX_FMT_R8: return VK_FORMAT_R8_UNORM;
    case GFX_FMT_RG8: return VK_FORMAT_R8G8_UNORM;
    case GFX_FMT_D32F: return VK_FORMAT_D32_SFLOAT;
    case GFX_FMT_D32FS8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
    case GFX_FMT_BGRA8: return VK_FORMAT_B8G8R8A8_UNORM;
    case GFX_FMT_RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case GFX_FMT_BGRA8_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case GFX_FMT_BC1_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case GFX_FMT_BC2_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
    case GFX_FMT_BC3_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
    case GFX_FMT_BC6H: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
    case GFX_FMT_BC7: return VK_FORMAT_BC7_UNORM_BLOCK;
    case GFX_FMT_BC7_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
    case GFX_FMT_R11G11B10F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;           /* R in the low bits */
    case GFX_FMT_RGBA8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case GFX_FMT_RG8_SNORM: return VK_FORMAT_R8G8_SNORM;
    case GFX_FMT_R8UI: return VK_FORMAT_R8_UINT;
    case GFX_FMT_RGBA8UI: return VK_FORMAT_R8G8B8A8_UINT;
    case GFX_FMT_R16UI: return VK_FORMAT_R16_UINT;
    case GFX_FMT_RGBA16UI: return VK_FORMAT_R16G16B16A16_UINT;
    case GFX_FMT_R32UI: return VK_FORMAT_R32_UINT;
    case GFX_FMT_RG32UI: return VK_FORMAT_R32G32_UINT;
    case GFX_FMT_RGBA32UI: return VK_FORMAT_R32G32B32A32_UINT;
    case GFX_FMT_R32I: return VK_FORMAT_R32_SINT;
    case GFX_FMT_RGBA32I: return VK_FORMAT_R32G32B32A32_SINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}
static gfx_texture vk_texture_create(const gfx_texture_desc *d) {
    int i = new_slot(g_tex, sizeof g_tex[0], &g_ntex, MAX_TEX);
    if (i < 0) { fprintf(stderr, "[vulkan] out of textures\n"); return 0; }
    tex_t *t = &g_tex[i];
    memset(t, 0, sizeof *t);
    int depth = (d->use & GFX_USE_DEPTH) != 0;
    t->w = d->w, t->h = d->h, t->levels = d->levels > 0 ? d->levels : 1, t->gfmt = d->fmt, t->use = d->use;
    t->type = d->type == GFX_TEX_CUBE || (!depth && d->type == GFX_TEX_3D) ? d->type : GFX_TEX_2D;   /* (a depth cube: a shadow cube's stand-in) */
    t->layers = t->type == GFX_TEX_3D ? 1 : d->layers > 0 ? d->layers : t->type == GFX_TEX_CUBE ? 6 : 1;
    t->depth = t->type == GFX_TEX_3D && d->depth > 0 ? d->depth : 1;
    t->general = ((d->use & GFX_USE_TARGET) && (t->levels > 1 || t->layers > 1)) || (d->use & GFX_USE_STORAGE);
    t->fmt = vk_format(d->fmt);
    t->aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT | (gfx_format_has_stencil(d->fmt) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.flags = (t->type == GFX_TEX_CUBE ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0) | (d->use & GFX_USE_VIEWS ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0);
    ii.imageType = t->type == GFX_TEX_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, ii.format = t->fmt;
    ii.extent = (VkExtent3D){ (uint32_t)d->w, (uint32_t)d->h, (uint32_t)t->depth };
    ii.mipLevels = (uint32_t)t->levels, ii.arrayLayers = (uint32_t)t->layers, ii.samples = VK_SAMPLE_COUNT_1_BIT, ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       ((d->use & GFX_USE_SAMPLED) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0)
                     : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       ((d->use & GFX_USE_TARGET) && t->type != GFX_TEX_3D ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0) |
                       ((d->use & GFX_USE_STORAGE) ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE, ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (p_vkCreateImage(g_dev, &ii, NULL, &t->img) != VK_SUCCESS) { t->used = 0; return 0; }
    VkMemoryRequirements req;
    p_vkGetImageMemoryRequirements(g_dev, t->img, &req);
    if ((t->mem = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) == VK_NULL_HANDLE) {
        p_vkDestroyImage(g_dev, t->img, NULL);
        fprintf(stderr, "[vulkan] out of memory for a %dx%d texture\n", d->w, d->h);
        return 0;
    }
    p_vkBindImageMemory(g_dev, t->img, t->mem, 0);
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t->img, vi.format = t->fmt;
    vi.viewType = t->type == GFX_TEX_CUBE ? (t->layers > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                : t->type == GFX_TEX_3D ? VK_IMAGE_VIEW_TYPE_3D : t->layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
    vi.subresourceRange = (VkImageSubresourceRange){ t->aspect, 0, (uint32_t)t->levels, 0, (uint32_t)t->layers };
    if (!depth && !(d->use & GFX_USE_TARGET)) {          /* the swizzle a sampled texture reads through */
        static const VkComponentSwizzle sw[7] = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                                  VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO,
                                                  VK_COMPONENT_SWIZZLE_ONE };
        vi.components.r = sw[d->swizzle[0] < 7 ? d->swizzle[0] : 0], vi.components.g = sw[d->swizzle[1] < 7 ? d->swizzle[1] : 0];
        vi.components.b = sw[d->swizzle[2] < 7 ? d->swizzle[2] : 0], vi.components.a = sw[d->swizzle[3] < 7 ? d->swizzle[3] : 0];
    }
    t->comps = vi.components;
    p_vkCreateImageView(g_dev, &vi, NULL, &t->view);
    if (depth && (d->use & GFX_USE_SAMPLED)) {         /* sampled: through a view of the depth alone, swizzled as asked */
        static const VkComponentSwizzle sw[7] = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                                  VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO,
                                                  VK_COMPONENT_SWIZZLE_ONE };
        VkImageViewCreateInfo sv = vi;
        sv.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        sv.components.r = sw[d->swizzle[0] < 7 ? d->swizzle[0] : 0], sv.components.g = sw[d->swizzle[1] < 7 ? d->swizzle[1] : 0];
        sv.components.b = sw[d->swizzle[2] < 7 ? d->swizzle[2] : 0], sv.components.a = sw[d->swizzle[3] < 7 ? d->swizzle[3] : 0];
        p_vkCreateImageView(g_dev, &sv, NULL, &t->view_s);
    }
    t->used = 1, t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if ((d->use & (GFX_USE_TARGET | GFX_USE_DEPTH)) && t->type == GFX_TEX_2D) {   /* a target starts opaque black, a depth buffer cleared */
        to_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkImageSubresourceRange r = { t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
        if (depth) {
            VkClearDepthStencilValue z = { 1.0f, 0 };
            p_vkCmdClearDepthStencilImage(cmd(), t->img, t->layout, &z, 1, &r);
        } else {
            VkClearColorValue c = { { 0.0f, 0.0f, 0.0f, 1.0f } };
            p_vkCmdClearColorImage(cmd(), t->img, t->layout, &c, 1, &r);
        }
    }
    return (gfx_texture)(i + 1);
}
static void vk_texture_upload(gfx_texture h, int level, int layer, int x, int y, int w, int hh, const void *px, int row_bytes) {
    tex_t *t = T(h);
    if (!t || !px || level < 0 || level >= t->levels || layer < 0 || layer >= (t->type == GFX_TEX_3D ? t->depth : t->layers)) return;
    int four = t->fmt == VK_FORMAT_R4G4B4A4_UNORM_PACK16, block;
    int bpp = gfx_format_bytes(t->gfmt, &block);
    if (!bpp) return;
    VkDeviceSize n = (VkDeviceSize)row_bytes * (VkDeviceSize)hh;
    VkDeviceSize at;
    if (t->gfmt == GFX_FMT_RGBA4 && !four) {           /* kept at eight bits: widened on the way */
        at = ring_put(R_UPLOAD, NULL, (VkDeviceSize)w * (VkDeviceSize)hh * 4, 4);
        uint8_t *o = RING(R_UPLOAD)->map + at;
        for (int r = 0; r < hh; r++)
            for (int c = 0; c < w; c++) {
                uint16_t v;
                memcpy(&v, (const uint8_t *)px + (size_t)r * (size_t)row_bytes + (size_t)c * 2, 2);
                uint8_t *p = o + ((size_t)r * (size_t)w + (size_t)c) * 4;
                p[0] = (uint8_t)((v >> 12) * 17), p[1] = (uint8_t)((v >> 8 & 15) * 17), p[2] = (uint8_t)((v >> 4 & 15) * 17), p[3] = (uint8_t)((v & 15) * 17);
            }
        bpp = 4, row_bytes = w * 4;
    } else {
        if (block > 1) n = (VkDeviceSize)row_bytes * (VkDeviceSize)((hh + block - 1) / block);    /* rows of blocks */
        at = ring_put(R_UPLOAD, px, n, 16);
    }
    to_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    /* a cube's face is its layer, a volume's slice its depth */
    int face = t->type == GFX_TEX_3D ? 0 : layer, z = t->type == GFX_TEX_3D ? layer : 0;      /* a cube's face, an array's layer */
    VkBufferImageCopy c = { at, (uint32_t)(row_bytes / bpp * block), 0, { t->aspect, (uint32_t)level, (uint32_t)face, 1 }, { x, y, z },
                            { (uint32_t)w, (uint32_t)hh, 1 } };
    p_vkCmdCopyBufferToImage(cmd(), RING(R_UPLOAD)->buf, t->img, t->layout, 1, &c);
}
static int vk_texture_read(gfx_texture h, int x, int y, int w, int hh, uint8_t *rgba) {
    tex_t *t = T(h);
    if (!t || (t->use & GFX_USE_DEPTH) || t->type != GFX_TEX_2D || t->gfmt != GFX_FMT_RGBA8) return -1;
    VkDeviceSize n = (VkDeviceSize)w * (VkDeviceSize)hh * 4;
    VkBuffer b;
    VkDeviceMemory m;
    void *map;
    if (make_buffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b, &m, &map) != 0)
        return -1;
    to_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy c = { 0, (uint32_t)w, 0, { t->aspect, 0, 0, 1 }, { x, y, 0 }, { (uint32_t)w, (uint32_t)hh, 1 } };
    p_vkCmdCopyImageToBuffer(cmd(), t->img, t->layout, b, 1, &c);
    buffer_barrier();
    submit_and_wait();
    memcpy(rgba, map, (size_t)n);
    p_vkDestroyBuffer(g_dev, b, NULL);
    p_vkFreeMemory(g_dev, m, NULL);
    return 0;
}
static void vk_texture_destroy(gfx_texture h) {
    tex_t *t = T(h);
    if (!t) return;
    bury(DEAD_IMAGE, (uint64_t)(uintptr_t)t->img, (uint64_t)(uintptr_t)t->mem, (uint64_t)(uintptr_t)t->view);
    if (t->view_s) bury(DEAD_VIEW, (uint64_t)(uintptr_t)t->view_s, 0, 0);
    for (int u = 0; u < SLOTS; u++) if (g_want.tex[u].t == h) g_want.tex[u].t = 0;
    for (int c = 0; c < g_want.ncolor; c++) if (g_want.color[c] == h) g_want.color[c] = 0;
    if (g_want.depth == h) g_want.depth = 0;
    int in_pass = g_cur.depth == h;
    for (int c = 0; c < g_cur.ncolor; c++) in_pass |= g_cur.color[c] == h;
    if (in_pass) end_pass(), memset(g_cur.color, 0, sizeof g_cur.color), g_cur.ncolor = 0, g_cur.depth = 0;
    memset(t, 0, sizeof *t);
}

/* ---- buffers ---- */
static void copy_into(buf_t *b, VkDeviceSize offset, VkDeviceSize size, const void *data) {
    VkDeviceSize at = ring_put(R_UPLOAD, data, size, 4);
    end_pass();
    buffer_barrier();
    VkBufferCopy c = { at, offset, size };
    p_vkCmdCopyBuffer(cmd(), RING(R_UPLOAD)->buf, b->buf, 1, &c);
    buffer_barrier();
}
static gfx_buffer vk_buffer_create(gfx_buffer_kind k, size_t size, const void *data) {
    int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
    if (i < 0) return 0;
    buf_t *b = &g_buf[i];
    memset(b, 0, sizeof *b);
    VkBufferUsageFlags use = VK_BUFFER_USAGE_TRANSFER_DST_BIT | (k == GFX_BUF_INDEX ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    if (make_buffer(size ? size : 4, use, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &b->buf, &b->mem, NULL) != 0) return 0;
    b->used = 1, b->size = size;
    if (data && size) copy_into(b, 0, size, data);
    return (gfx_buffer)(i + 1);
}
static void vk_buffer_update(gfx_buffer h, size_t offset, size_t size, const void *data) {
    buf_t *b = B(h);
    if (b && !b->stream && data && size && offset + size <= b->size) copy_into(b, offset, size, data);
}
static void vk_buffer_destroy(gfx_buffer h) {
    buf_t *b = B(h);
    if (!b || b->stream) return;
    bury(DEAD_BUFFER, (uint64_t)(uintptr_t)b->buf, (uint64_t)(uintptr_t)b->mem, 0);
    memset(b, 0, sizeof *b);
}
static void vk_stream(gfx_buffer_kind k, const void *data, size_t size, size_t align, gfx_buffer *bh, size_t *offset) {
    int r = k == GFX_BUF_INDEX ? R_INDEX : k == GFX_BUF_UNIFORM ? R_UNIFORM : R_VERTEX;
    *offset = (size_t)ring_put(r, data, size, align ? align : 4);
    *bh = RING(r)->h;
}

/* ---- shaders and pipelines ---- */
static gfx_shader vk_shader_create(gfx_stage stage, const char *src) {
    glslang_input_t in = { 0 };
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = stage == GFX_STAGE_VERTEX ? GLSLANG_STAGE_VERTEX : stage == GFX_STAGE_GEOMETRY ? GLSLANG_STAGE_GEOMETRY :
               stage == GFX_STAGE_COMPUTE ? GLSLANG_STAGE_COMPUTE : GLSLANG_STAGE_FRAGMENT;
    in.client = GLSLANG_CLIENT_VULKAN, in.client_version = GLSLANG_TARGET_VULKAN_1_3;
    in.target_language = GLSLANG_TARGET_SPV, in.target_language_version = GLSLANG_TARGET_SPV_1_6;
    in.code = src, in.default_version = 450, in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT, in.resource = glslang_default_resource();
    glslang_shader_t *sh = glslang_shader_create(&in);
    glslang_program_t *pr = NULL;
    gfx_shader out = 0;
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        fprintf(stderr, "[vulkan] a %s program did not compile:\n%s\n%s\n", stage == GFX_STAGE_VERTEX ? "vertex" : "pixel",
                glslang_shader_get_info_log(sh), src);
        goto done;
    }
    pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        fprintf(stderr, "[vulkan] a program did not link: %s\n", glslang_program_get_info_log(pr));
        goto done;
    }
    glslang_program_SPIRV_generate(pr, in.stage);
    size_t words = glslang_program_SPIRV_get_size(pr);
    uint32_t *spv = malloc(words * 4);
    if (!spv) goto done;
    glslang_program_SPIRV_get(pr, spv);
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, words * 4, spv };
    int i = new_slot(g_shd, sizeof g_shd[0], &g_nshd, MAX_SHD);
    if (i >= 0 && p_vkCreateShaderModule(g_dev, &mi, NULL, &g_shd[i].mod) == VK_SUCCESS) {
        g_shd[i].used = 1, g_shd[i].st = stage;
        memset(g_shd[i].slot, 0, sizeof g_shd[i].slot);
        /* What each texture slot is declared as ("uniform samplerCube u_t3"):
         * a draw puts a picture of that kind behind every one. */
        static const char *const kind[4] = { "sampler2D u_t", "samplerCube u_t", "sampler3D u_t", "sampler2DShadow u_t" };
        for (int k = 0; k < 4; k++)
            for (const char *s = src; (s = strstr(s, kind[k])) != NULL; s += strlen(kind[k])) {
                const char *d = s + strlen(kind[k]);
                int n = -1;
                if (*d >= '0' && *d <= '9') n = (int)strtol(d, NULL, 10);         /* (u_t10..u_t19: two digits) */
                if (n >= 0 && n < SLOTS) g_shd[i].slot[n] = (uint8_t)(k + 1);
            }
        /* The vertex stage's inputs ("layout(location = 1) in vec3 a_normal"):
         * one the vertex layout does not give is read from vertex_constants. */
        g_shd[i].inputs = g_shd[i].ints = g_shd[i].uints = 0;
        for (const char *s = src; stage == GFX_STAGE_VERTEX && (s = strstr(s, "layout(location = ")) != NULL; ) {
            s += 18;
            int loc = (int)strtol(s, NULL, 10);
            const char *q = strchr(s, ')');
            if (!q) break;
            for (q++; *q == ' '; q++) {}
            if (strncmp(q, "in ", 3) || loc < 0 || loc >= 32) continue;
            g_shd[i].inputs |= 1u << loc;
            if (q[3] == 'i') g_shd[i].ints |= 1u << loc;
            if (q[3] == 'u') g_shd[i].uints |= 1u << loc;
        }
        out = (gfx_shader)(i + 1);
    }
    free(spv);
done:
    if (pr) glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return out;
}
static void vk_shader_destroy(gfx_shader h) {
    shd_t *s = SLOT(g_shd, g_nshd, h);
    if (!s) return;
    bury(DEAD_SHADER, (uint64_t)(uintptr_t)s->mod, 0, 0);
    memset(s, 0, sizeof *s);
}
/* ---- Direct3D 10/11's resource model: layouts, views, bindings ---- */
typedef struct { gfx_layout_desc *d; VkDescriptorSetLayout set; VkPipelineLayout pl; } layout_t;
#define MAX_LAYOUTS 512
static layout_t g_layouts[MAX_LAYOUTS];
static int g_nlayouts;
static gfx_layout vk_layout_create(const gfx_layout_desc *d) {
    size_t n = offsetof(gfx_layout_desc, r) + (size_t)d->n * sizeof d->r[0];
    for (int i = 0; i < g_nlayouts; i++) if (!memcmp(g_layouts[i].d, d, n)) return (gfx_layout)(i + 1);
    if (g_nlayouts >= MAX_LAYOUTS || d->n > GFX_MAX_RESOURCES) return 0;
    if ((uint32_t)d->n > g_max_push) {
        fprintf(stderr, "[vulkan] a program names %d resources, more than the %u a push set holds\n", d->n, g_max_push);
        return 0;
    }
    static const VkDescriptorType ty[GFX_RES_KINDS] = { VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                                        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE };
    static const VkShaderStageFlags sf[GFX_STAGES] = { VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                       VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_COMPUTE_BIT };
    VkDescriptorSetLayoutBinding b[GFX_MAX_RESOURCES];
    for (int i = 0; i < d->n; i++) {
        VkShaderStageFlags st = 0;
        for (int s = 0; s < GFX_STAGES; s++) if (d->r[i].stages >> s & 1) st |= sf[s];
        b[i] = (VkDescriptorSetLayoutBinding){ d->r[i].binding, ty[d->r[i].kind < GFX_RES_KINDS ? d->r[i].kind : 0], 1, st, NULL };
        if (d->r[i].dim == GFX_VIEW_BUFFER && d->r[i].kind == GFX_RES_SAMPLED) b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
        if (d->r[i].dim == GFX_VIEW_BUFFER && d->r[i].kind == GFX_RES_IMAGE) b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
    }
    layout_t *l = &g_layouts[g_nlayouts];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                           VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, (uint32_t)d->n, b };
    if (p_vkCreateDescriptorSetLayout(g_dev, &li, NULL, &l->set) != VK_SUCCESS) return 0;
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &l->set, 0, NULL };
    if (p_vkCreatePipelineLayout(g_dev, &pli, NULL, &l->pl) != VK_SUCCESS) return 0;
    if (!(l->d = malloc(sizeof *l->d))) return 0;
    memcpy(l->d, d, n);
    return (gfx_layout)++g_nlayouts;
}
static VkPipelineLayout layout_pl(gfx_layout l) {
    if (!l) return g_pipe_layout;
    return l <= (gfx_layout)g_nlayouts ? g_layouts[l - 1].pl : VK_NULL_HANDLE;
}
typedef struct { int used; gfx_texture t; VkImageView view, att; int level, layer, w, h; int vtype, integer; VkBufferView bview;
                 int nlevels, nlayers; } view_t;
#define MAX_VIEWS 8192
static view_t g_views[MAX_VIEWS];
static int g_nviews;
static gfx_view vk_view_create(const gfx_view_desc *d) {
    if (d->type == GFX_VIEW_BUFFER) {          /* a buffer's texels */
        buf_t *b = B(d->buffer);
        if (!b || !d->fmt) return 0;
        int i = new_slot(g_views, sizeof g_views[0], &g_nviews, MAX_VIEWS);
        if (i < 0) return 0;
        VkDeviceSize align = g_props.limits.minTexelBufferOffsetAlignment ? g_props.limits.minTexelBufferOffsetAlignment : 1;
        VkDeviceSize off = d->offset, size = d->size ? d->size : (d->offset < b->size ? b->size - d->offset : 0);
        if (off % align) {
            static int said;
            if (!said++) fprintf(stderr, "[vulkan] a texel view's start is off this device's alignment: it starts before\n");
            size += off % align, off -= off % align;
        }
        VkBufferViewCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0, b->buf, vk_format(d->fmt), off, size };
        memset(&g_views[i], 0, sizeof g_views[i]);
        if (!size || p_vkCreateBufferView(g_dev, &bi, NULL, &g_views[i].bview) != VK_SUCCESS) return 0;
        g_views[i].used = 1, g_views[i].vtype = GFX_VIEW_BUFFER, g_views[i].integer = gfx_format_integer(d->fmt);
        return (gfx_view)(i + 1);
    }
    tex_t *t = T(d->texture);
    if (!t) return 0;
    int i = new_slot(g_views, sizeof g_views[0], &g_nviews, MAX_VIEWS);
    if (i < 0) return 0;
    static const VkImageViewType vt[5] = { VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_CUBE,
                                           VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, VK_IMAGE_VIEW_TYPE_3D };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t->img, vi.format = d->fmt ? vk_format(d->fmt) : t->fmt, vi.components = t->comps;
    vi.viewType = vt[d->type >= 0 && d->type < 5 ? d->type : 0];
    if (t->type == GFX_TEX_3D) vi.viewType = VK_IMAGE_VIEW_TYPE_3D;
    /* a cube's view of what is not a cube does not exist (and a 2D view of a cube's face is fine) */
    if ((vi.viewType == VK_IMAGE_VIEW_TYPE_CUBE || vi.viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) && t->type != GFX_TEX_CUBE) return 0;
    int first = d->first_level < t->levels ? d->first_level : t->levels - 1;
    int n = d->levels > 0 && first + d->levels <= t->levels ? d->levels : t->levels - first;
    int fl = d->first_layer < t->layers ? d->first_layer : t->layers - 1;
    int nl = d->layers > 0 && fl + d->layers <= t->layers ? d->layers : t->layers - fl;
    if (vi.viewType == VK_IMAGE_VIEW_TYPE_2D || vi.viewType == VK_IMAGE_VIEW_TYPE_3D) nl = 1;
    if (vi.viewType == VK_IMAGE_VIEW_TYPE_CUBE) nl = 6;
    /* a depth texture read: its depth alone (as a target it is seen whole: view_att) */
    VkImageAspectFlags asp = t->view_s ? VK_IMAGE_ASPECT_DEPTH_BIT : t->aspect;
    vi.subresourceRange = (VkImageSubresourceRange){ asp, (uint32_t)first, (uint32_t)n, (uint32_t)fl, (uint32_t)nl };
    if (p_vkCreateImageView(g_dev, &vi, NULL, &g_views[i].view) != VK_SUCCESS) return 0;
    g_views[i].used = 1, g_views[i].t = d->texture, g_views[i].level = first, g_views[i].layer = fl;
    g_views[i].nlevels = n, g_views[i].nlayers = nl;
    static const int back[] = { [VK_IMAGE_VIEW_TYPE_2D] = GFX_VIEW_2D, [VK_IMAGE_VIEW_TYPE_2D_ARRAY] = GFX_VIEW_2D_ARRAY,
                                [VK_IMAGE_VIEW_TYPE_CUBE] = GFX_VIEW_CUBE, [VK_IMAGE_VIEW_TYPE_CUBE_ARRAY] = GFX_VIEW_CUBE_ARRAY,
                                [VK_IMAGE_VIEW_TYPE_3D] = GFX_VIEW_3D };
    g_views[i].vtype = vi.viewType < (int)(sizeof back / sizeof back[0]) ? back[vi.viewType] : GFX_VIEW_2D;
    g_views[i].integer = gfx_format_integer(d->fmt ? d->fmt : t->gfmt);
    g_views[i].w = t->w >> first ? t->w >> first : 1, g_views[i].h = t->h >> first ? t->h >> first : 1;
    return (gfx_view)(i + 1);
}
static void vk_view_destroy(gfx_view h) {
    view_t *v = SLOT(g_views, g_nviews, h);
    if (!v) return;
    if (v->bview) bury(DEAD_BUFVIEW, (uint64_t)(uintptr_t)v->bview, 0, 0);
    else bury(DEAD_VIEW, (uint64_t)(uintptr_t)v->view, 0, 0);
    if (v->att) bury(DEAD_VIEW, (uint64_t)(uintptr_t)v->att, 0, 0);
    memset(v, 0, sizeof *v);
}
#define BINDINGS 256
static struct { gfx_buffer b; VkDeviceSize off, size; gfx_view v; gfx_sampler s; } g_bind[GFX_RES_KINDS][BINDINGS];
static void vk_bind_uniform(int i, gfx_buffer b, size_t off, size_t size) {
    if (i >= 0 && i < BINDINGS) g_bind[GFX_RES_UNIFORM][i].b = b, g_bind[GFX_RES_UNIFORM][i].off = off, g_bind[GFX_RES_UNIFORM][i].size = size;
}
static void vk_bind_storage(int i, gfx_buffer b, size_t off, size_t size) {
    if (i >= 0 && i < BINDINGS) g_bind[GFX_RES_STORAGE][i].b = b, g_bind[GFX_RES_STORAGE][i].off = off, g_bind[GFX_RES_STORAGE][i].size = size;
}
static void vk_bind_sampled(int i, gfx_view v, const gfx_sampler *s) {
    if (i < 0 || i >= BINDINGS) return;
    g_bind[GFX_RES_SAMPLED][i].v = v;
    if (s) g_bind[GFX_RES_SAMPLED][i].s = *s;
}
static void vk_bind_image(int i, gfx_view v) { if (i >= 0 && i < BINDINGS) g_bind[GFX_RES_IMAGE][i].v = v; }
static gfx_buffer vk_buffer_create_use(unsigned use, size_t size, const void *data);
static gfx_buffer g_null_buf;                  /* 64 KB of zeros: behind a buffer a program names and the draw leaves empty */
/* The texture behind a sampled or image binding (NULL: none, or not of the type
 * and class the shader declares: a comparison needs a depth texture, an
 * isampler an int format, a usampler a uint one). */
static tex_t *bound_texture(const gfx_resource *r) {
    view_t *v = SLOT(g_views, g_nviews, g_bind[r->kind][r->binding < BINDINGS ? r->binding : 0].v);
    tex_t *t = v ? T(v->t) : NULL;
    if (t && r->kind == GFX_RES_SAMPLED && (v->vtype != r->dim || (r->shadow && !t->view_s) || v->integer != r->integer)) t = NULL;
    return t;
}
/* What stands in for an empty sampled binding: zeros, of the shader's type
 * and class (made at open: float, depth, int, uint for each view type). */
static view_t *stand_in(const gfx_resource *r) {
    int vt = r->dim < 5 ? r->dim : 0, cls = r->shadow ? 1 : r->integer == 1 ? 2 : r->integer == 2 ? 3 : 0;
    view_t *v = SLOT(g_views, g_nviews, g_stand_in[vt][cls]);
    return v ? v : SLOT(g_views, g_nviews, g_stand_in[0][0]);
}
/* Before a pass or a dispatch: what is read sampled, what is written as an image. */
static void prepare_resources(gfx_layout l) {
    if (!l || l > (gfx_layout)g_nlayouts) return;
    const gfx_layout_desc *d = g_layouts[l - 1].d;
    for (int i = 0; i < d->n; i++) {
        const gfx_resource *r = &d->r[i];
        if ((r->kind != GFX_RES_SAMPLED && r->kind != GFX_RES_IMAGE) || r->dim == GFX_VIEW_BUFFER) continue;
        tex_t *t = bound_texture(r);
        view_t *s = !t && r->kind == GFX_RES_SAMPLED ? stand_in(r) : NULL;
        if (s) t = T(s->t);
        if (!t) continue;
        VkImageLayout want = r->kind == GFX_RES_IMAGE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (t->layout != want) to_layout(t, want);
    }
}
/* What stands in for an empty texel binding: zeros of the null buffer, float, int or uint. */
static VkBufferView null_texels(const gfx_resource *r) {
    static gfx_view v[3];
    int k = r->integer == 1 ? 1 : r->integer == 2 ? 2 : 0;
    if (!v[k] && g_null_buf) {
        static const gfx_format f[3] = { GFX_FMT_RGBA32F, GFX_FMT_RGBA32I, GFX_FMT_RGBA32UI };
        gfx_view_desc d = { .type = GFX_VIEW_BUFFER, .fmt = f[k], .buffer = g_null_buf, .size = 65536 };
        v[k] = vk_view_create(&d);
    }
    view_t *x = SLOT(g_views, g_nviews, v[k]);
    return x ? x->bview : VK_NULL_HANDLE;
}
static void push_resources(VkCommandBuffer cb, VkPipelineBindPoint at, gfx_layout l) {
    if (!l || l > (gfx_layout)g_nlayouts) return;
    const layout_t *lay = &g_layouts[l - 1];
    const gfx_layout_desc *d = lay->d;
    if (!g_null_buf) g_null_buf = vk_buffer_create_use(GFX_BUFUSE_UNIFORM | GFX_BUFUSE_STORAGE | GFX_BUFUSE_TEXELS, 65536, NULL);
    static VkWriteDescriptorSet w[GFX_MAX_RESOURCES];
    static VkBufferView tv[GFX_MAX_RESOURCES];
    static VkDescriptorBufferInfo bi[GFX_MAX_RESOURCES];
    static VkDescriptorImageInfo ii[GFX_MAX_RESOURCES];
    uint32_t nw = 0;
    for (int i = 0; i < d->n; i++) {
        const gfx_resource *r = &d->r[i];
        int n = r->binding < BINDINGS ? r->binding : 0;
        VkWriteDescriptorSet *x = &w[nw];
        memset(x, 0, sizeof *x);
        x->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, x->dstBinding = r->binding, x->descriptorCount = 1;
        if ((r->kind == GFX_RES_SAMPLED || r->kind == GFX_RES_IMAGE) && r->dim == GFX_VIEW_BUFFER) {     /* texels */
            view_t *v = SLOT(g_views, g_nviews, g_bind[r->kind][n].v);
            tv[i] = v && v->bview ? v->bview : null_texels(r);
            if (!tv[i]) continue;
            x->descriptorType = r->kind == GFX_RES_SAMPLED ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
            x->pTexelBufferView = &tv[i];
            nw++;
            continue;
        }
        if (r->kind == GFX_RES_UNIFORM || r->kind == GFX_RES_STORAGE) {
            buf_t *b = B(g_bind[r->kind][n].b);
            if (b && g_bind[r->kind][n].size) bi[i] = (VkDescriptorBufferInfo){ b->buf, g_bind[r->kind][n].off, g_bind[r->kind][n].size };
            else if (B(g_null_buf)) bi[i] = (VkDescriptorBufferInfo){ B(g_null_buf)->buf, 0, VK_WHOLE_SIZE };
            else continue;
            x->descriptorType = r->kind == GFX_RES_UNIFORM ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            x->pBufferInfo = &bi[i];
        } else if (r->kind == GFX_RES_SAMPLED) {
            tex_t *t = bound_texture(r);
            VkImageView v = VK_NULL_HANDLE;
            view_t *s;
            if (t) v = SLOT(g_views, g_nviews, g_bind[r->kind][n].v)->view;
            else if ((s = stand_in(r)) != NULL) t = T(s->t), v = s->view;
            if (!t || !v) continue;
            ii[i] = (VkDescriptorImageInfo){ sampler_for(&g_bind[r->kind][n].s, t->levels), v, t->layout };
            x->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, x->pImageInfo = &ii[i];
        } else if (r->kind == GFX_RES_IMAGE) {
            tex_t *t = bound_texture(r);
            if (!t) continue;                      /* (a program writing an image the draw left empty: left unwritten) */
            ii[i] = (VkDescriptorImageInfo){ VK_NULL_HANDLE, SLOT(g_views, g_nviews, g_bind[r->kind][n].v)->view, VK_IMAGE_LAYOUT_GENERAL };
            x->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, x->pImageInfo = &ii[i];
        } else continue;
        nw++;
    }
    if (nw) p_vkCmdPushDescriptorSetKHR(cb, at, lay->pl, 0, nw, w);
}
static gfx_buffer vk_buffer_create_use(unsigned use, size_t size, const void *data) {
    int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
    if (i < 0) return 0;
    buf_t *b = &g_buf[i];
    memset(b, 0, sizeof *b);
    VkBufferUsageFlags u = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (use & GFX_BUFUSE_VERTEX) u |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if (use & GFX_BUFUSE_INDEX) u |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if (use & GFX_BUFUSE_UNIFORM) u |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (use & GFX_BUFUSE_STORAGE) u |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if (use & GFX_BUFUSE_TEXELS) u |= VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
    if (make_buffer(size ? size : 4, u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &b->buf, &b->mem, NULL) != 0) return 0;
    b->used = 1, b->size = size;
    if (data && size) copy_into(b, 0, size, data);
    else if (size) { end_pass(); p_vkCmdFillBuffer(cmd(), b->buf, 0, VK_WHOLE_SIZE, 0); buffer_barrier(); }   /* zeros, as Direct3D's */
    return (gfx_buffer)(i + 1);
}
static gfx_pipeline vk_compute_create(gfx_shader cs, gfx_layout layout) {
    shd_t *s = SLOT(g_shd, g_nshd, cs);
    VkPipelineLayout pl = layout_pl(layout);
    if (!s || !pl || !layout) return 0;
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage = (VkPipelineShaderStageCreateInfo){ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                                                  s->mod, "main", NULL };
    ci.layout = pl, ci.basePipelineIndex = -1;
    int i = new_slot(g_pipe, sizeof g_pipe[0], &g_npipe, MAX_PIPE);
    if (i < 0) return 0;
    memset(&g_pipe[i], 0, sizeof g_pipe[i]);
    if (p_vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &ci, NULL, &g_pipe[i].pipe) != VK_SUCCESS) {
        fprintf(stderr, "[vulkan] a compute pipeline was refused\n");
        return 0;
    }
    g_pipe[i].used = 1, g_pipe[i].compute = 1, g_pipe[i].pl = pl, g_pipe[i].d.vs = cs, g_pipe[i].d.layout = layout;
    return (gfx_pipeline)(i + 1);
}
static void vk_dispatch(gfx_pipeline h, uint32_t x, uint32_t y, uint32_t z) {
    pipe_t *p = SLOT(g_pipe, g_npipe, h);
    if (!p || !p->compute) return;
    VkCommandBuffer cb = cmd();
    end_pass();                                /* (a dispatch is outside any pass) */
    prepare_resources(p->d.layout);
    p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    push_resources(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->d.layout);
    p_vkCmdDispatch(cb, x, y, z);
    buffer_barrier();                          /* what it wrote, seen by all that follows */
}

static VkFormat attrib_format(int f) {
    static const VkFormat v[GFX_VF_COUNT] = {
        VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT,
        VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_USCALED, VK_FORMAT_R16G16_SSCALED, VK_FORMAT_R16G16B16A16_SSCALED,
        VK_FORMAT_R16G16_SNORM, VK_FORMAT_R16G16B16A16_SNORM, VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16A16_UNORM,
        VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_SNORM, VK_FORMAT_R8G8_UNORM,
        VK_FORMAT_A2B10G10R10_UNORM_PACK32,
        VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT, VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT,
        VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT, VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT,
        VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16A16_UINT,
        VK_FORMAT_R16G16_SINT, VK_FORMAT_R16G16B16A16_SINT,
    };
    if (!g_scaled && (f == GFX_VF_UBYTE4 || f == GFX_VF_SHORT2 || f == GFX_VF_SHORT4))
        return f == GFX_VF_UBYTE4 ? VK_FORMAT_R8G8B8A8_UINT : f == GFX_VF_SHORT2 ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16B16A16_SINT;
    return f >= 0 && f < GFX_VF_COUNT ? v[f] : VK_FORMAT_UNDEFINED;
}
static VkBlendFactor blend_factor(int f) {
    static const VkBlendFactor v[] = { VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
                                       VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                                       VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
                                       VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR };
    return f >= 0 && f < (int)(sizeof v / sizeof v[0]) ? v[f] : VK_BLEND_FACTOR_ONE;
}
static gfx_pipeline vk_pipeline_create(const gfx_pipeline_desc *d) {
    for (int i = 0; i < g_npipe; i++) if (g_pipe[i].used && !memcmp(&g_pipe[i].d, d, sizeof *d)) return (gfx_pipeline)(i + 1);
    shd_t *vs = SLOT(g_shd, g_nshd, d->vs), *fs = SLOT(g_shd, g_nshd, d->fs), *gs = SLOT(g_shd, g_nshd, d->gs);
    if (!vs || !fs || (d->gs && !gs)) return 0;
    VkPipelineLayout pl = layout_pl(d->layout);
    if (!pl) return 0;
    VkPipelineShaderStageCreateInfo st[3] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs->mod, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs->mod, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_GEOMETRY_BIT, gs ? gs->mod : VK_NULL_HANDLE, "main", NULL } };
    /* a binding for each stream the attributes read, at its rate */
    VkVertexInputBindingDescription bind[GFX_MAX_STREAMS + 1];
    VkVertexInputAttributeDescription at[GFX_MAX_ATTRIBS + 32];
    unsigned streams = 0;
    uint32_t nbind = 0;
    for (int a = 0; a < d->nattribs; a++) {
        unsigned s = d->attrib[a].stream & 15;
        at[a] = (VkVertexInputAttributeDescription){ d->attrib[a].location, s, attrib_format(d->attrib[a].format), d->attrib[a].offset };
        if (!(streams >> s & 1))
            bind[nbind++] = (VkVertexInputBindingDescription){ s, d->stride[s],
                                                               (d->per_instance >> s & 1) ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX };
        streams |= 1u << s;
    }
    /* An input the shader declares and the layout does not give reads
     * (0,0,0,1), as a disabled attribute array does in OpenGL (Direct3D 9's
     * fixed function declares a normal and two colours whatever the vertex
     * holds); in Vulkan such an input is undefined, and a driver may read
     * through nothing. A binding of stride 0 serves them all. */
    uint32_t nat = (uint32_t)d->nattribs, given = 0;
    for (int a = 0; a < d->nattribs; a++) if (d->attrib[a].location < 32) given |= 1u << d->attrib[a].location;
    uint32_t missing = vs->inputs & ~given;
    int constants = -1;
    if (missing) {
        uint32_t most = g_props.limits.maxVertexInputBindings;
        constants = most > GFX_MAX_STREAMS ? GFX_MAX_STREAMS : -1;
        for (int b = GFX_MAX_STREAMS - 1; constants < 0 && b >= 0; b--) if (!(streams >> b & 1)) constants = b;
        if (constants >= 0) {
            bind[nbind++] = (VkVertexInputBindingDescription){ (uint32_t)constants, 0, VK_VERTEX_INPUT_RATE_VERTEX };
            for (uint32_t loc = 0; loc < 32; loc++) {
                if (!(missing >> loc & 1)) continue;
                VkFormat f = vs->ints >> loc & 1 ? VK_FORMAT_R32G32B32A32_SINT : vs->uints >> loc & 1 ? VK_FORMAT_R32G32B32A32_UINT
                                                                                    : VK_FORMAT_R32G32B32A32_SFLOAT;
                at[nat++] = (VkVertexInputAttributeDescription){ loc, (uint32_t)constants, f, f == VK_FORMAT_R32G32B32A32_SFLOAT ? 0u : 16u };
            }
        }
    }
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, NULL, 0, nbind, bind, nat, at };
    static const VkPrimitiveTopology topo[] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, NULL, 0, topo[d->topology < 3 ? d->topology : 2], VK_FALSE };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = d->fill == 1 && g_wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL, rs.lineWidth = 1.0f;
    rs.depthClampEnable = d->depth_clamp && g_depth_clamp;
    rs.depthBiasEnable = d->depth_bias != 0.0f || d->depth_bias_slope != 0.0f;
    rs.depthBiasConstantFactor = d->depth_bias, rs.depthBiasSlopeFactor = d->depth_bias_slope;
    rs.depthBiasClamp = g_depth_bias_clamp ? d->depth_bias_clamp : 0.0f;
    /* Clip-space y is negated, so the guest's clockwise is clockwise here too
     * (Vulkan's front face is counter-clockwise unless told). */
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.cullMode = d->cull == GFX_CULL_CW ? VK_CULL_MODE_FRONT_BIT : d->cull == GFX_CULL_CCW ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = d->depth_test, ds.depthWriteEnable = d->depth_test && d->depth_write;
    ds.depthCompareOp = (VkCompareOp)(d->depth_func <= GFX_CMP_ALWAYS ? d->depth_func : GFX_CMP_ALWAYS);   /* the same order as Vulkan's */
    /* The stencil test: its operations and comparisons are in Vulkan's order;
     * front is the guest's clockwise, as frontFace says. The reference is dynamic. */
    ds.stencilTestEnable = d->stencil && gfx_format_has_stencil((gfx_format)d->depth_fmt);
    const gfx_stencil_face *sf[2] = { &d->front, &d->back };
    VkStencilOpState *so[2] = { &ds.front, &ds.back };
    for (int s = 0; s < 2; s++) {
        so[s]->failOp = (VkStencilOp)(sf[s]->fail & 7), so[s]->depthFailOp = (VkStencilOp)(sf[s]->zfail & 7);
        so[s]->passOp = (VkStencilOp)(sf[s]->pass & 7);
        so[s]->compareOp = (VkCompareOp)(sf[s]->func <= GFX_CMP_ALWAYS ? sf[s]->func : GFX_CMP_ALWAYS);
        so[s]->compareMask = d->stencil_read, so[s]->writeMask = d->stencil_write, so[s]->reference = 0;
    }
    static const VkBlendOp ops[] = { VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX };
    int nt = d->ntargets > g_max_targets ? g_max_targets : d->ntargets;           /* (0: depth alone) */
    VkPipelineColorBlendAttachmentState cb[GFX_MAX_TARGETS];
    VkFormat cf[GFX_MAX_TARGETS];
    for (int c = 0; c < nt; c++) {
        memset(&cb[c], 0, sizeof cb[c]);
        /* target 0's blend, or (blend_each, where every target may have its own) the target's */
        int own = c && d->blend_each && g_independent_blend;
        uint8_t on = own ? d->more[c - 1].blend : d->blend, src = own ? d->more[c - 1].src : d->src, dst = own ? d->more[c - 1].dst : d->dst;
        uint8_t op = own ? d->more[c - 1].op : d->op, src_a = own ? d->more[c - 1].src_a : d->src_a;
        uint8_t dst_a = own ? d->more[c - 1].dst_a : d->dst_a, op_a = own ? d->more[c - 1].op_a : d->op_a;
        cb[c].blendEnable = on;
        cb[c].srcColorBlendFactor = blend_factor(src), cb[c].dstColorBlendFactor = blend_factor(dst), cb[c].colorBlendOp = ops[op < 5 ? op : 0];
        cb[c].srcAlphaBlendFactor = blend_factor(src_a), cb[c].dstAlphaBlendFactor = blend_factor(dst_a);
        cb[c].alphaBlendOp = ops[op_a < 5 ? op_a : 0];
        /* R 1, G 2, B 4, A 8: Vulkan's bits; one mask for all without independentBlend */
        cb[c].colorWriteMask = d->write_mask[g_independent_blend ? c : 0] & 15;
        cf[c] = vk_format((gfx_format)(d->color_fmt[c] ? d->color_fmt[c] : GFX_FMT_RGBA8));
    }
    VkPipelineColorBlendStateCreateInfo cbs = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY,
                                                (uint32_t)nt, cb };
    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                             VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 5, dyn };
    VkFormat df = d->depth_fmt ? vk_format((gfx_format)d->depth_fmt) : VK_FORMAT_UNDEFINED;
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, (uint32_t)nt, cf, df,
                                         gfx_format_has_stencil((gfx_format)d->depth_fmt) ? df : VK_FORMAT_UNDEFINED };
    VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri, 0, gs ? 3u : 2u, st, &vi, &ia, NULL, &vp, &rs, &ms,
                                        &ds, &cbs, &dy, pl, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1 };
    int i = new_slot(g_pipe, sizeof g_pipe[0], &g_npipe, MAX_PIPE);
    if (i < 0) return 0;
    if (p_vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pi, NULL, &g_pipe[i].pipe) != VK_SUCCESS) {
        fprintf(stderr, "[vulkan] a pipeline was refused\n");
        return 0;
    }
    g_pipe[i].used = 1, g_pipe[i].compute = 0, g_pipe[i].d = *d, g_pipe[i].streams = streams, g_pipe[i].pl = pl;
    g_pipe[i].constants = constants;
    for (int s = 0; s < SLOTS; s++) g_pipe[i].slot[s] = fs->slot[s] ? fs->slot[s] : vs->slot[s];
    return (gfx_pipeline)(i + 1);
}
static void vk_pipeline_destroy(gfx_pipeline h) {
    pipe_t *p = SLOT(g_pipe, g_npipe, h);
    if (!p) return;
    bury(DEAD_PIPELINE, (uint64_t)(uintptr_t)p->pipe, 0, 0);
    memset(p, 0, sizeof *p);
}

/* ---- state ---- */
static void vk_set_targets(const gfx_texture *color, int n, gfx_texture depth) {
    if (n < 0) n = 0;
    if (n > g_max_targets) n = g_max_targets;
    memset(g_want.color, 0, sizeof g_want.color), memset(g_want.cview, 0, sizeof g_want.cview);
    if (n) memcpy(g_want.color, color, (size_t)n * sizeof *color);
    g_want.ncolor = n, g_want.depth = depth, g_want.dview = VK_NULL_HANDLE, g_want.tw = g_want.th = 0;
}
/* Targets as views: a level and a layer each; a depth one through a view
 * of both its aspects (made the first time). */
static void vk_set_target_views(const gfx_view *color, int n, gfx_view depth) {
    if (n < 0) n = 0;
    if (n > g_max_targets) n = g_max_targets;
    memset(g_want.color, 0, sizeof g_want.color), memset(g_want.cview, 0, sizeof g_want.cview);
    g_want.tw = g_want.th = 0;
    for (int i = 0; i < n; i++) {
        view_t *v = SLOT(g_views, g_nviews, color[i]);
        if (!v) continue;
        g_want.color[i] = v->t, g_want.cview[i] = v->view;
        if (!g_want.tw) g_want.tw = v->w, g_want.th = v->h;
    }
    g_want.ncolor = n, g_want.depth = 0, g_want.dview = VK_NULL_HANDLE;
    view_t *z = SLOT(g_views, g_nviews, depth);
    tex_t *zt = z ? T(z->t) : NULL;
    if (zt) {
        if (!z->att) {
            VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            vi.image = zt->img, vi.format = zt->fmt, vi.viewType = zt->layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
            vi.subresourceRange = (VkImageSubresourceRange){ zt->aspect, (uint32_t)z->level, 1, (uint32_t)z->layer, 1 };
            p_vkCreateImageView(g_dev, &vi, NULL, &z->att);
        }
        g_want.depth = z->t, g_want.dview = z->att;
        if (!g_want.tw) g_want.tw = z->w, g_want.th = z->h;
    }
}
/* The size drawn into: the views', else the first target's, else the depth buffer's. */
static void target_size(const tex_t *c, int *w, int *h) {
    tex_t *z = c ? NULL : T(g_want.depth);
    if (g_want.tw) *w = g_want.tw, *h = g_want.th;
    else if (c) *w = c->w, *h = c->h;
    else *w = z ? z->w : 1, *h = z ? z->h : 1;
}
static void vk_set_stencil_ref(unsigned ref) { g_want.stencil_ref = ref & 255; }
static void vk_set_viewport(int x, int y, int w, int h, float zn, float zf) {
    g_want.vx = x, g_want.vy = y, g_want.vw = w, g_want.vh = h, g_want.zn = zn, g_want.zf = zf;
}
static void vk_set_scissor(int on, int x, int y, int w, int h) { g_want.scissor = on, g_want.sx = x, g_want.sy = y, g_want.sw = w, g_want.sh = h; }
static void vk_set_blend_color(const float rgba[4]) { memcpy(g_want.bcolor, rgba, 16); }
static void vk_set_pipeline(gfx_pipeline p) { g_want.pipe = p && p <= (uint32_t)g_npipe && g_pipe[p - 1].used ? (int)p : 0; }
static void vk_set_constants(gfx_stage st, const float *v, int n, uint32_t version) {
    if (n > 1024) n = 1024;
    if (g_want.version[st] == version && g_want.nconsts[st] == n) return;
    memcpy(g_want.consts[st], v, (size_t)n * 16);
    g_want.nconsts[st] = n, g_want.version[st] = version;
}
static void vk_set_texture(int slot, gfx_texture t, const gfx_sampler *s) {
    if (slot < 0 || slot >= SLOTS) return;
    g_want.tex[slot].t = t;
    if (s) g_want.tex[slot].s = *s;
}

/* Rendering into the targets asked for: begun when it is not already. */
static void begin_pass(void) {
    tex_t *c = g_want.ncolor ? T(g_want.color[0]) : NULL, *z = T(g_want.depth);
    if (g_cur.in_pass && g_cur.ncolor == g_want.ncolor && g_cur.depth == g_want.depth && g_cur.dview == g_want.dview &&
        !memcmp(g_cur.color, g_want.color, sizeof g_cur.color) && !memcmp(g_cur.cview, g_want.cview, sizeof g_cur.cview))
        return;
    end_pass();
    if (!c && !z) return;
    int pw, ph;
    target_size(c, &pw, &ph);
    /* Every target the draw writes: a missing one (Direct3D's NULL past the
     * first) is an attachment with no view, which Vulkan lets be. */
    VkRenderingAttachmentInfo ca[GFX_MAX_TARGETS];
    for (int i = 0; i < g_want.ncolor; i++) {
        tex_t *ci = T(g_want.color[i]);
        if (ci && !g_want.cview[i] && (ci->w != pw || ci->h != ph || ci->type != GFX_TEX_2D)) ci = NULL;   /* all one size, as Direct3D 9 asks */
        if (ci) to_layout(ci, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        memset(&ca[i], 0, sizeof ca[i]);
        ca[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[i].imageView = ci ? (g_want.cview[i] ? g_want.cview[i] : ci->view) : VK_NULL_HANDLE;
        ca[i].imageLayout = ci ? ci->layout : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (z) to_layout(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo za = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    if (z) za.imageView = g_want.dview ? g_want.dview : z->view, za.imageLayout = z->layout;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea = (VkRect2D){ { 0, 0 }, { (uint32_t)pw, (uint32_t)ph } };
    ri.layerCount = 1, ri.colorAttachmentCount = (uint32_t)g_want.ncolor, ri.pColorAttachments = ca;
    ri.pDepthAttachment = z ? &za : NULL;
    ri.pStencilAttachment = z && (z->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &za : NULL;
    p_vkCmdBeginRendering(cmd(), &ri);
    query_open();
    g_cur.in_pass = 1, g_cur.ncolor = g_want.ncolor, g_cur.depth = g_want.depth, g_cur.dview = g_want.dview;
    memcpy(g_cur.color, g_want.color, sizeof g_cur.color), memcpy(g_cur.cview, g_want.cview, sizeof g_cur.cview);
    g_cur.pipe = VK_NULL_HANDLE;
}
static void dynamic_state(const tex_t *c) {
    VkCommandBuffer cb = F->cmd;
    VkViewport v = { (float)g_want.vx, (float)g_want.vy, (float)g_want.vw, (float)g_want.vh, g_want.zn, g_want.zf };
    p_vkCmdSetViewport(cb, 0, 1, &v);
    int pw, ph;
    target_size(c, &pw, &ph);
    VkRect2D s = { { 0, 0 }, { (uint32_t)pw, (uint32_t)ph } };
    if (g_want.scissor) {
        int x = g_want.sx < 0 ? 0 : g_want.sx, y = g_want.sy < 0 ? 0 : g_want.sy;
        int w = g_want.sx + g_want.sw - x, h = g_want.sy + g_want.sh - y;
        s = (VkRect2D){ { x, y }, { (uint32_t)(w > 0 ? w : 0), (uint32_t)(h > 0 ? h : 0) } };
    }
    p_vkCmdSetScissor(cb, 0, 1, &s);
    p_vkCmdSetBlendConstants(cb, g_want.bcolor);
    p_vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, g_want.stencil_ref);
}

static void vk_draw(const gfx_draw_desc *dd) {
    static const VkPrimitiveTopology prim[] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,
                                                VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN };
    pipe_t *p = g_want.pipe ? &g_pipe[g_want.pipe - 1] : NULL;
    tex_t *c = g_want.ncolor ? T(g_want.color[0]) : NULL;
    if (!p || !p->used || (!c && !T(g_want.depth)) || dd->prim > GFX_PRIM_TRIANGLE_FAN || !dd->count) return;     /* (depth alone: a shadow map) */
    for (int s = 0; s < GFX_MAX_STREAMS; s++) if ((p->streams >> s & 1) && !B(dd->vb[s])) return;
    cmd();
    /* Textures to be read, before rendering begins: every slot the program
     * declares has a picture of its kind behind it, the draw's or a black
     * one (a slot with nothing, with another kind, or with a target being
     * drawn into). */
    tex_t *bound[SLOTS] = { 0 };
    if (p->d.layout) prepare_resources(p->d.layout);
    for (int u = 0; !p->d.layout && u < SLOTS; u++) {
        if (!p->slot[u]) continue;
        int kind = p->slot[u] - 1;                 /* 3: a shadow sampler, which wants a depth texture */
        tex_t *t = g_want.tex[u].t ? T(g_want.tex[u].t) : NULL;
        if (!t || is_target(g_want.tex[u].t) || (kind == 3 ? !t->view_s : t->type != kind)) t = T(g_dummy[kind]);
        if (!t) continue;
        to_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        bound[u] = t;
    }
    /* constants: into the ring when the frame does not have this version */
    for (int st = 0; st < GFX_CONST_STAGES; st++)
        if (g_cur.sent_version[st] != g_want.version[st] + 1) {
            VkDeviceSize n = (VkDeviceSize)(g_want.nconsts[st] ? g_want.nconsts[st] : 1) * 16;
            g_cur.const_at[st] = ring_put(R_UNIFORM, g_want.consts[st], n, g_props.limits.minUniformBufferOffsetAlignment);
            g_cur.const_buf[st] = RING(R_UNIFORM)->buf;     /* the ring may have moved on to another buffer */
            g_cur.const_size[st] = n;
            g_cur.sent_version[st] = g_want.version[st] + 1;
        }
    begin_pass();
    VkCommandBuffer cb = F->cmd;
    if (g_cur.pipe != p->pipe) p_vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe), g_cur.pipe = p->pipe;
    dynamic_state(c);
    p_vkCmdSetPrimitiveTopology(cb, prim[dd->prim]);
    if (p->d.layout) {
        push_resources(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->d.layout);
        goto vertices;
    }
    VkDescriptorBufferInfo ub[2] = { { g_cur.const_buf[0], g_cur.const_at[0], g_cur.const_size[0] },
                                     { g_cur.const_buf[1], g_cur.const_at[1], g_cur.const_size[1] } };
    VkDescriptorImageInfo im[SLOTS];
    VkWriteDescriptorSet w[2 + SLOTS];
    int nw = 0;
    for (int i = 0; i < 2; i++)
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, VK_NULL_HANDLE, (uint32_t)i, 0, 1,
                                          VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, NULL, &ub[i], NULL };
    for (int u = 0; u < SLOTS; u++) {
        if (!bound[u]) continue;
        im[u] = (VkDescriptorImageInfo){ sampler_for(&g_want.tex[u].s, bound[u]->levels), bound[u]->view_s ? bound[u]->view_s : bound[u]->view,
                                         bound[u]->layout };
        w[nw++] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, VK_NULL_HANDLE, (uint32_t)(2 + u), 0, 1,
                                          VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &im[u], NULL, NULL };
    }
    p_vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe_layout, 0, (uint32_t)nw, w);
vertices:
    for (int s = 0; s < GFX_MAX_STREAMS; s++) {
        if (!(p->streams >> s & 1)) continue;
        VkBuffer vbuf = B(dd->vb[s])->buf;
        VkDeviceSize voff = dd->vb_offset[s];
        p_vkCmdBindVertexBuffers(cb, (uint32_t)s, 1, &vbuf, &voff);
    }
    if (p->constants >= 0) {
        buf_t *b = B(g_vertex_constants);
        if (b) {
            VkDeviceSize zero = 0;
            p_vkCmdBindVertexBuffers(cb, (uint32_t)p->constants, 1, &b->buf, &zero);
        }
    }
    uint32_t inst = dd->instances > 1 ? (uint32_t)dd->instances : 1;
    if (!dd->index_size) {
        p_vkCmdDraw(cb, (uint32_t)dd->count, inst, (uint32_t)dd->first, 0);
    } else {
        buf_t *ib = B(dd->ib);
        if (!ib) return;
        p_vkCmdBindIndexBuffer(cb, ib->buf, dd->ib_offset, dd->index_size == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
        p_vkCmdDrawIndexed(cb, (uint32_t)dd->count, inst, 0, 0, 0);
    }
}

static void vk_clear(unsigned flags, const float rgba[4], float z, unsigned stencil, int x, int y, int w, int h) {
    tex_t *c = g_want.ncolor ? T(g_want.color[0]) : NULL, *d = T(g_want.depth);
    if (!c && !d) return;
    begin_pass();
    VkClearAttachment a[GFX_MAX_TARGETS + 1];
    uint32_t n = 0;
    if (flags & GFX_CLEAR_COLOR)                       /* Direct3D 9 clears every target */
        for (int i = 0; i < g_want.ncolor; i++) {
            if (!T(g_want.color[i])) continue;
            a[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, a[n].colorAttachment = (uint32_t)i;
            memcpy(a[n].clearValue.color.float32, rgba, 16);
            n++;
        }
    VkImageAspectFlags za = 0;
    if (d && (flags & GFX_CLEAR_DEPTH)) za |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (d && (flags & GFX_CLEAR_STENCIL) && (d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) za |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (za) {
        a[n].aspectMask = za, a[n].colorAttachment = 0;
        a[n].clearValue.depthStencil = (VkClearDepthStencilValue){ z, stencil };
        n++;
    }
    if (x < 0) w += x, x = 0;
    if (y < 0) h += y, y = 0;
    int pw, ph;
    target_size(c, &pw, &ph);
    if (x + w > pw) w = pw - x;
    if (y + h > ph) h = ph - y;
    if (!n || w <= 0 || h <= 0) return;
    VkClearRect r = { { { x, y }, { (uint32_t)w, (uint32_t)h } }, 0, 1 };
    p_vkCmdClearAttachments(F->cmd, n, a, 1, &r);
}

static void vk_blit(gfx_texture fh, const int *fr, gfx_texture th, const int *tr, int linear) {
    tex_t *from = T(fh), *to = T(th);
    if (!from || !to || from == to || from->type != GFX_TEX_2D || to->type != GFX_TEX_2D) return;
    to_layout(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageBlit b = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { fr[0], fr[1], 0 }, { fr[2], fr[3], 1 } },
                      { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { tr[0], tr[1], 0 }, { tr[2], tr[3], 1 } } };
    p_vkCmdBlitImage(cmd(), from->img, from->layout, to->img, to->layout, 1, &b,
                   linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

static void vk_texture_copy(gfx_texture fh, int level, int layer, int x, int y, gfx_texture th, int tlevel, int tlayer,
                            int tx, int ty, int w, int h) {
    tex_t *from = T(fh), *to = T(th);
    if (!from || !to || from == to) return;
    to_layout(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    int fz = from->type == GFX_TEX_3D ? layer : 0, tz = to->type == GFX_TEX_3D ? tlayer : 0;
    VkImageCopy c = { { from->aspect, (uint32_t)level, (uint32_t)(from->type == GFX_TEX_3D ? 0 : layer), 1 }, { x, y, fz },
                      { to->aspect, (uint32_t)tlevel, (uint32_t)(to->type == GFX_TEX_3D ? 0 : tlayer), 1 }, { tx, ty, tz },
                      { (uint32_t)w, (uint32_t)h, 1 } };
    p_vkCmdCopyImage(cmd(), from->img, from->layout, to->img, to->layout, 1, &c);
}

static void vk_buffer_copy(gfx_buffer fh, size_t fo, gfx_buffer th, size_t to, size_t size) {
    buf_t *f = B(fh), *t = B(th);
    if (!f || !t || f == t || !size || (f->size && fo + size > f->size) || to + size > t->size) return;
    end_pass();
    buffer_barrier();
    VkBufferCopy c = { fo, to, size };
    p_vkCmdCopyBuffer(cmd(), f->buf, t->buf, 1, &c);
    buffer_barrier();
}
/* Each level blitted from the one before, the whole image in GENERAL layout. */
static void vk_generate_mips(gfx_texture h) {
    tex_t *t = T(h);
    if (!t || t->levels < 2 || (t->use & GFX_USE_DEPTH) || gfx_format_compressed(t->gfmt)) return;
    to_layout(t, VK_IMAGE_LAYOUT_GENERAL);
    uint32_t layers = t->type == GFX_TEX_3D ? 1 : (uint32_t)t->layers;
    VkFilter filter = gfx_format_integer(t->gfmt) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT };
    for (int l = 1; l < t->levels; l++) {
        int sw = t->w >> (l - 1), sh = t->h >> (l - 1), sd = t->depth >> (l - 1), dw = t->w >> l, dh = t->h >> l, dd = t->depth >> l;
        VkImageBlit b = { { t->aspect, (uint32_t)l - 1, 0, layers }, { { 0, 0, 0 }, { sw ? sw : 1, sh ? sh : 1, sd ? sd : 1 } },
                          { t->aspect, (uint32_t)l, 0, layers }, { { 0, 0, 0 }, { dw ? dw : 1, dh ? dh : 1, dd ? dd : 1 } } };
        p_vkCmdBlitImage(cmd(), t->img, VK_IMAGE_LAYOUT_GENERAL, t->img, VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
        p_vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
    }
    buffer_barrier();                          /* (then read by shaders, in whatever layout it is kept) */
}
static int vk_texture_read_raw(gfx_texture h, int level, int layer, int x, int y, int w, int hh, void *out, int row_bytes) {
    tex_t *t = T(h);
    int block, bytes = t ? gfx_format_bytes(t->gfmt, &block) : 0;
    if (!t || !bytes || level < 0 || level >= t->levels || w <= 0 || hh <= 0 || t->gfmt == GFX_FMT_D32FS8) return -1;
    if (t->gfmt == GFX_FMT_D16) bytes = 2;
    int rows = (hh + block - 1) / block, tight = (w + block - 1) / block * bytes;
    VkDeviceSize n = (VkDeviceSize)tight * (VkDeviceSize)rows;
    VkBuffer b;
    VkDeviceMemory m;
    void *map;
    if (make_buffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b, &m, &map) != 0)
        return -1;
    to_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    int z = t->type == GFX_TEX_3D ? layer : 0, a = t->type == GFX_TEX_3D ? 0 : layer;
    VkBufferImageCopy c = { 0, 0, 0, { t->view_s ? VK_IMAGE_ASPECT_DEPTH_BIT : t->aspect, (uint32_t)level, (uint32_t)a, 1 }, { x, y, z },
                            { (uint32_t)w, (uint32_t)hh, 1 } };
    p_vkCmdCopyImageToBuffer(cmd(), t->img, t->layout, b, 1, &c);
    buffer_barrier();
    submit_and_wait();
    for (int r = 0; r < rows; r++) memcpy((uint8_t *)out + (size_t)r * (size_t)row_bytes, (const uint8_t *)map + (size_t)r * (size_t)tight,
                                          (size_t)(tight < row_bytes ? tight : row_bytes));
    p_vkDestroyBuffer(g_dev, b, NULL);
    p_vkFreeMemory(g_dev, m, NULL);
    return 0;
}
static int vk_buffer_read(gfx_buffer h, size_t off, size_t size, void *out) {
    buf_t *s = B(h);
    if (!s || !size || (s->size && off + size > s->size)) return -1;
    VkBuffer b;
    VkDeviceMemory m;
    void *map;
    if (make_buffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &b, &m, &map) != 0)
        return -1;
    end_pass();
    buffer_barrier();
    VkBufferCopy c = { off, 0, size };
    p_vkCmdCopyBuffer(cmd(), s->buf, b, 1, &c);
    buffer_barrier();
    submit_and_wait();
    memcpy(out, map, size);
    p_vkDestroyBuffer(g_dev, b, NULL);
    p_vkFreeMemory(g_dev, m, NULL);
    return 0;
}

static void vk_clear_image(gfx_view h, const uint32_t bits[4]) {
    view_t *v = SLOT(g_views, g_nviews, h);
    tex_t *t = v ? T(v->t) : NULL;
    if (!t || (t->use & GFX_USE_DEPTH)) return;
    end_pass();                                /* (outside any pass, even when the layout is already right) */
    to_layout(t, VK_IMAGE_LAYOUT_GENERAL);
    VkClearColorValue c;
    memcpy(c.uint32, bits, 16);                /* (the words as they are: the format says what they are) */
    VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)v->level, (uint32_t)(v->nlevels ? v->nlevels : 1),
                                  (uint32_t)(t->type == GFX_TEX_3D ? 0 : v->layer), t->type == GFX_TEX_3D ? 1 : (uint32_t)(v->nlayers ? v->nlayers : 1) };
    p_vkCmdClearColorImage(cmd(), t->img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &r);
    buffer_barrier();
}
static void vk_fill_buffer(gfx_buffer h, size_t off, size_t size, uint32_t word) {
    buf_t *b = B(h);
    if (!b || b->stream || !size || off + size > b->size) return;
    end_pass();
    buffer_barrier();
    p_vkCmdFillBuffer(cmd(), b->buf, off & ~(size_t)3, (size + 3) & ~(size_t)3, word);
    buffer_barrier();
}

/* A swapchain image's layout change (they are not textures of ours). */
static void swap_layout(VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from, b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img, b.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    p_vkCmdPipelineBarrier(F->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
}
static void vk_present(gfx_texture h, int w, int hh, int vsync) {
    tex_t *t = T(h);
#ifdef GFX_VULKAN_WIN32
    /* A window the host sizes (full screen, borderless, dragged): not every driver says the
     * swapchain is out of date when it changes, so it is asked here (a minimised one is 0 by 0). */
    if (g_surface) {
        int cw, ch;
        vk_drawable_size(&cw, &ch);
        if (cw > 0 && ch > 0 && (!g_swap || (uint32_t)cw != g_swap_ext.width || (uint32_t)ch != g_swap_ext.height)) g_swap_stale = 1;
        if (!g_swap && g_swap_stale) {
            submit_and_wait();
            if (make_swapchain(vsync > 0) != 0) g_swap = VK_NULL_HANDLE;
        }
    }
#endif
    if (!g_swap || !t) { submit(0); g_fi = (g_fi + 1) % FRAMES; return; }   /* no window: the frame is done all the same */
    if ((vsync > 0) != (g_swap_vsync > 0) || g_swap_stale) {
        submit_and_wait();
        if (make_swapchain(vsync > 0) != 0 || !g_swap) return;
    }
    cmd();
    uint32_t idx;
    VkResult r = p_vkAcquireNextImageKHR(g_dev, g_swap, UINT64_MAX, F->acquired, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { g_swap_stale = 1; submit(0); g_fi = (g_fi + 1) % FRAMES; return; }
    end_pass();
    VkImage img = g_swap_img[idx];
    to_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    swap_layout(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black = { { 0.0f, 0.0f, 0.0f, 1.0f } };
    VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    p_vkCmdClearColorImage(F->cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
    int ww = (int)g_swap_ext.width, wh = (int)g_swap_ext.height;
    int pw = ww, ph = w ? ww * hh / w : wh;            /* as large as fits, its shape kept */
    if (ph > wh) ph = wh, pw = hh ? wh * w / hh : ww;
    int x = (ww - pw) / 2, y = (wh - ph) / 2;
    VkImageBlit b = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { 0, 0, 0 }, { w, hh, 1 } },
                      { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { x, y, 0 }, { x + pw, y + ph, 1 } } };
    p_vkCmdBlitImage(F->cmd, t->img, t->layout, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
    swap_layout(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    frame_t *f = F;
    submit(1);
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, NULL, 1, &f->rendered, 1, &g_swap, &idx, NULL };
    r = p_vkQueuePresentKHR(g_queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) g_swap_stale = 1;
    g_fi = (g_fi + 1) % FRAMES;
}

static gfx_query vk_query_create(void) {
    if (!g_queries) return 0;
    int i = new_slot(g_qry, sizeof g_qry[0], &g_nqry, MAX_QRY);
    if (i < 0) return 0;
    memset(&g_qry[i], 0, sizeof g_qry[i]);
    g_qry[i].used = 1;
    return (gfx_query)(i + 1);
}
static void vk_query_end(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q || !q->counting) return;
    if (q->open) p_vkCmdEndQuery(F->cmd, g_qpool, q->seg[q->nseg - 1]), q->open = 0;
    q->counting = 0, q->ended = 1, q->submit = g_submits + 1;      /* in the command buffer submitted next */
    if (g_counting == h) g_counting = 0;
}
static void vk_query_begin(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q) return;
    if (g_counting) vk_query_end(g_counting);  /* one counts at a time */
    cmd();
    q->counting = 1, q->ended = 0, q->open = 0, q->nseg = 0, g_counting = h;
    if (g_cur.in_pass) query_open();           /* else when the next pass begins */
}
static int vk_query_result(gfx_query h, uint64_t *samples, int flush) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    *samples = 0;
    if (!q || !q->ended) return 1;             /* never counted: nothing passed */
    if (q->submit > g_submits) {               /* still being recorded */
        if (!flush) return 0;
        submit_and_wait();
    }
    for (int i = 0; i < q->nseg; i++) {
        uint64_t n = 0;
        VkResult r = p_vkGetQueryPoolResults(g_dev, g_qpool, q->seg[i], 1, sizeof n, &n, sizeof n,
                                           VK_QUERY_RESULT_64_BIT | (flush ? VK_QUERY_RESULT_WAIT_BIT : 0));
        if (r == VK_NOT_READY) return 0;
        if (r == VK_SUCCESS) *samples += n;
    }
    return 1;
}
static void vk_query_destroy(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q) return;
    if (q->counting) vk_query_end(h);
    memset(q, 0, sizeof *q);                   /* its slots come round again in the ring */
}

const gfx_backend gfx_vulkan = {
    vk_open, vk_caps, vk_window, vk_drawable_size,
    vk_texture_create, vk_texture_upload, vk_texture_read, vk_texture_destroy,
    vk_buffer_create, vk_buffer_update, vk_buffer_destroy, vk_stream,
    vk_shader_create, vk_shader_destroy, vk_pipeline_create, vk_pipeline_destroy,
    vk_set_targets, vk_set_stencil_ref, vk_set_viewport, vk_set_scissor, vk_set_blend_color, vk_set_pipeline, vk_set_constants,
    vk_set_texture,
    vk_draw, vk_clear, vk_blit, vk_present,
    vk_query_create, vk_query_begin, vk_query_end, vk_query_result, vk_query_destroy,
    vk_leave, vk_last_error,
    vk_buffer_create_use, vk_layout_create, vk_view_create, vk_view_destroy, vk_bind_uniform, vk_bind_sampled, vk_bind_storage,
    vk_bind_image, vk_compute_create, vk_dispatch, vk_set_target_views, vk_texture_copy, vk_buffer_copy, vk_generate_mips,
    vk_texture_read_raw, vk_buffer_read, vk_clear_image, vk_fill_buffer,
};
#endif /* GFX_WITH_VULKAN */
