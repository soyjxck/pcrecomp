/*
 * gfx_gles.c - the gfx interface on OpenGL ES 3 (Linux, the Switch, any
 * EGL or SDL GL ES context).
 *
 * Pictures are stored top row first (gfx.h), which GL calls the bottom:
 * everything is drawn upside down as GL sees it, so that row 0 of a
 * framebuffer is the top row and a target reads back, and samples, exactly
 * like a texture filled from memory. Shaders end with the y flip and the
 * depth range change (caps.flip_y, caps.z_minus1); only the copy to the
 * window turns the picture over.
 *
 * Pipelines are emulated: one is a linked program, a vertex layout and the
 * fixed state, and setting one tells GL only what differs from what it was
 * last told (each GL call is a trip into the driver, and most of a frame's
 * draws differ from the one before in a texture and a matrix). Whatever else
 * moves GL's state (a clear, a copy, a present) forgets it all, and the next
 * draw says everything again.
 *
 * The context belongs to one thread at a time. A game may draw from more
 * than one thread, one at a time: the thread that has the context lets it go
 * when it stops to wait and when another thread has asked for it (leave),
 * and whoever draws next takes it (enter).
 */
#ifdef GFX_NO_GLES
/* A build with no OpenGL ES (GFX_NO_GLES: a games console whose drawing
 * interface is Vulkan alone): the backend is there and does not open. */
#include "gfx.h"
static int no_open(const gfx_open_desc *d) { (void)d; return -1; }
static const char *no_error(void) { return "this build has no OpenGL ES"; }
void (*gfx_yield)(void);
const gfx_backend gfx_gles = { .open = no_open, .last_error = no_error };
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <GLES3/gl3.h>
#include <SDL.h>
#if defined(__linux__)
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GLES_HAVE_EGL_HEADLESS 1
#endif
#include "gfx.h"

#ifndef GL_TEXTURE_MAX_ANISOTROPY_EXT
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#endif
/* OpenGL ES 3.1 and 3.2, which an ES 3.0 header may lack: the names, and the
 * three functions (loaded when the context has them, so that a build against
 * an ES 3.0 library links). */
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_COMPUTE_SHADER 0x91B9
#define GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS 0x90DD
#define GL_MAX_IMAGE_UNITS 0x8F38
#define GL_ALL_BARRIER_BITS 0xFFFFFFFFu
#endif
#ifndef GL_GEOMETRY_SHADER
#define GL_GEOMETRY_SHADER 0x8DD9
#endif
#ifndef GL_READ_WRITE
#define GL_READ_WRITE 0x88BA
#endif
static void (*p_glDispatchCompute)(GLuint, GLuint, GLuint);
/* each target's blend and write mask (ES 3.2, or OES/EXT_draw_buffers_indexed) */
static void (*p_glEnablei)(GLenum, GLuint), (*p_glDisablei)(GLenum, GLuint);
static void (*p_glBlendFuncSeparatei)(GLuint, GLenum, GLenum, GLenum, GLenum), (*p_glBlendEquationSeparatei)(GLuint, GLenum, GLenum);
static void (*p_glColorMaski)(GLuint, GLboolean, GLboolean, GLboolean, GLboolean);
static void (*p_glPolygonOffsetClampEXT)(GLfloat, GLfloat, GLfloat);     /* EXT_polygon_offset_clamp */
static void (*p_glPolygonModeNV)(GLenum, GLenum);                         /* NV_polygon_mode: wireframe */
static void (*p_glTexBufferRange)(GLenum, GLenum, GLuint, GLintptr, GLsizeiptr);   /* ES 3.2, *_texture_buffer */
static int g_have_depth_clamp, g_have_border;                            /* EXT_depth_clamp; CLAMP_TO_BORDER (ES 3.2, *_texture_border_clamp) */
#define GL_DEPTH_CLAMP_EXT_ 0x864F
#define GL_CLAMP_TO_BORDER_ 0x812D
#define GL_TEXTURE_BORDER_COLOR_ 0x1004
#define GL_LINE_NV_ 0x1B01
#define GL_FILL_NV_ 0x1B02
static void (*p_glMemoryBarrier)(GLbitfield);
static void (*p_glBindImageTexture)(GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum);
static int g_es_minor;                         /* the context's OpenGL ES 3.x */

/* How GL keeps each format: the internal format, and for uploads the format
 * and type (a compressed one: none). Compressed and 16-bit normalised ones
 * are extensions (caps say which are there). */
static const struct { GLenum inner, fmt, type; } g_glfmt[GFX_FMT_COUNT] = {
    [GFX_FMT_RGBA8] = { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE },
    [GFX_FMT_RGBA4] = { GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4 },
    [GFX_FMT_D16] = { GL_DEPTH_COMPONENT16, 0, 0 },
    [GFX_FMT_D24S8] = { GL_DEPTH24_STENCIL8, 0, 0 },
    [GFX_FMT_BC1] = { 0x83F1, 0, 0 },          /* COMPRESSED_RGBA_S3TC_DXT1 */
    [GFX_FMT_BC2] = { 0x83F2, 0, 0 },          /* DXT3 */
    [GFX_FMT_BC3] = { 0x83F3, 0, 0 },          /* DXT5 */
    [GFX_FMT_BC4] = { 0x8DBB, 0, 0 },          /* COMPRESSED_RED_RGTC1 */
    [GFX_FMT_BC5] = { 0x8DBD, 0, 0 },          /* COMPRESSED_RG_RGTC2 */
    [GFX_FMT_RGBA16F] = { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT },
    [GFX_FMT_RG16F] = { GL_RG16F, GL_RG, GL_HALF_FLOAT },
    [GFX_FMT_R16F] = { GL_R16F, GL_RED, GL_HALF_FLOAT },
    [GFX_FMT_RGBA32F] = { GL_RGBA32F, GL_RGBA, GL_FLOAT },
    [GFX_FMT_RG32F] = { GL_RG32F, GL_RG, GL_FLOAT },
    [GFX_FMT_R32F] = { GL_R32F, GL_RED, GL_FLOAT },
    [GFX_FMT_RGB10A2] = { GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV },
    [GFX_FMT_RGBA16] = { 0x805B, GL_RGBA, GL_UNSIGNED_SHORT },   /* EXT_texture_norm16 */
    [GFX_FMT_RG16] = { 0x822C, GL_RG, GL_UNSIGNED_SHORT },
    [GFX_FMT_R16] = { 0x822A, GL_RED, GL_UNSIGNED_SHORT },
    [GFX_FMT_R8] = { GL_R8, GL_RED, GL_UNSIGNED_BYTE },
    [GFX_FMT_RG8] = { GL_RG8, GL_RG, GL_UNSIGNED_BYTE },
    [GFX_FMT_D32F] = { GL_DEPTH_COMPONENT32F, 0, 0 },
    [GFX_FMT_D32FS8] = { GL_DEPTH32F_STENCIL8, 0, 0 },
    [GFX_FMT_BGRA8] = { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE },           /* (kept as RGBA: sampled through B, G, R, A) */
    [GFX_FMT_RGBA8_SRGB] = { GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE },
    [GFX_FMT_BGRA8_SRGB] = { GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE },
    [GFX_FMT_BC1_SRGB] = { 0x8C4D, 0, 0 }, [GFX_FMT_BC2_SRGB] = { 0x8C4E, 0, 0 }, [GFX_FMT_BC3_SRGB] = { 0x8C4F, 0, 0 },
    [GFX_FMT_BC6H] = { 0x8E8F, 0, 0 }, [GFX_FMT_BC7] = { 0x8E8C, 0, 0 }, [GFX_FMT_BC7_SRGB] = { 0x8E8D, 0, 0 },     /* BPTC */
    [GFX_FMT_R11G11B10F] = { GL_R11F_G11F_B10F, GL_RGB, GL_UNSIGNED_INT_10F_11F_11F_REV },
    [GFX_FMT_RGBA8_SNORM] = { GL_RGBA8_SNORM, GL_RGBA, GL_BYTE },
    [GFX_FMT_RG8_SNORM] = { GL_RG8_SNORM, GL_RG, GL_BYTE },
    [GFX_FMT_R8UI] = { GL_R8UI, GL_RED_INTEGER, GL_UNSIGNED_BYTE },
    [GFX_FMT_RGBA8UI] = { GL_RGBA8UI, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE },
    [GFX_FMT_R16UI] = { GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT },
    [GFX_FMT_RGBA16UI] = { GL_RGBA16UI, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT },
    [GFX_FMT_R32UI] = { GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT },
    [GFX_FMT_RG32UI] = { GL_RG32UI, GL_RG_INTEGER, GL_UNSIGNED_INT },
    [GFX_FMT_RGBA32UI] = { GL_RGBA32UI, GL_RGBA_INTEGER, GL_UNSIGNED_INT },
    [GFX_FMT_R32I] = { GL_R32I, GL_RED_INTEGER, GL_INT },
    [GFX_FMT_RGBA32I] = { GL_RGBA32I, GL_RGBA_INTEGER, GL_INT },
};
#define FBIT(f) (1ull << (f))
static uint64_t g_sampled, g_targets;          /* the formats GL here samples and draws into */
static int compressed(gfx_format f) { return gfx_format_compressed(f); }
static int g_texture_views;                     /* OES/EXT_texture_view: views of another format or type */
static void (*p_glTextureView)(GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint);
static void (*p_glCopyImageSubData)(GLuint, GLenum, GLint, GLint, GLint, GLint, GLuint, GLenum, GLint, GLint, GLint, GLint, GLsizei, GLsizei, GLsizei);

void (*gfx_yield)(void);

static gfx_open_desc g_cfg;
static SDL_Window *g_win;
static SDL_GLContext g_ctx;
#ifdef GLES_HAVE_EGL_HEADLESS
static EGLDisplay g_egl_dpy;
static EGLContext g_egl_ctx;
#endif
static int g_open;
static pthread_t g_owner;
static int g_owned;                            /* the context is some thread's: g_owner's */
static volatile int g_wanted;                  /* another thread is waiting for it */
static int g_have_aniso, g_max_tex = 4096, g_max_targets = 1, g_trace, g_swap_interval = -1;
static GLint g_uniform_align = 256, g_max_ssbo, g_max_images;
static char g_error[256];

/* ---- handles: an index into a table, plus one ---- */
typedef struct {
    int used;
    GLuint name;                               /* the texture, or for depth the renderbuffer */
    int w, h, levels;
    gfx_format fmt;
    unsigned use;
    int type;                                  /* GFX_TEX_* */
    int kind;                                  /* GL's: 0 2D, 1 cube, 2 3D, 3 2D array, 4 cube array, 5 a buffer's texels */
    int vbase, vtop;                           /* the levels a view last told it (BASE_LEVEL, MAX_LEVEL; 0, 0: not told) */
    int layers;                                /* an array's (a cube array's: six a cube) */
    gfx_texture of;                            /* a texture view's texture (its storage is that one's) */
    GLenum target;                             /* GL_TEXTURE_2D, _CUBE_MAP, _3D, _2D_ARRAY, _CUBE_MAP_ARRAY */
    unsigned defined;                          /* levels GL has storage for, a bit each (2D; cube and 3D have it all from the start) */
    int rb;                                    /* a depth buffer that is a renderbuffer (one never sampled) */
    struct { int min, mag, u, v, w, aniso, cmp, border; float lmin, lmax; } samp;  /* what GL was last told */
} tex_t;
typedef struct { int used; GLuint name; GLenum target; size_t size; } buf_t;
typedef struct { int used; GLuint name; gfx_stage st; } shd_t;
typedef struct {
    int used;
    GLuint vs, gs, fs, id;
    GLint loc[GFX_CONST_STAGES];                     /* u_vc, u_pc */
    uint32_t sent[GFX_CONST_STAGES];                 /* the constant versions it has, + 1 */
} prog_t;
typedef struct {
    int used;
    gfx_pipeline_desc d;
    int prog;                                  /* index into g_prog */
    unsigned want;                             /* the arrays it reads, a bit each */
    unsigned streams;                          /* the streams they come from, a bit each */
    uint64_t sig;                              /* of its layout: the same arrays by another name are the same */
} pipe_t;

#define MAX_TEX 16384
#define MAX_BUF 8192
#define MAX_SHD 2048
#define MAX_PROG 1024
#define MAX_PIPE 4096
static tex_t g_tex[MAX_TEX];
static buf_t g_buf[MAX_BUF];
static shd_t g_shd[MAX_SHD];
static prog_t g_prog[MAX_PROG];
static pipe_t g_pipe[MAX_PIPE];
static int g_ntex, g_nbuf, g_nshd, g_nprog, g_npipe;  /* high-water marks */

#define SLOT(table, n, h) ((h) && (h) <= (uint32_t)(n) && table[(h) - 1].used ? &table[(h) - 1] : NULL)
static tex_t *T(gfx_texture h) { return SLOT(g_tex, g_ntex, h); }
static buf_t *B(gfx_buffer h) { return SLOT(g_buf, g_nbuf, h); }

/* ---- names to delete, on the thread that owns the context ---- */
static struct { GLuint tex, rb, fbo, buf, prog, shd; } g_retired[2048];
static int g_nretired;
static void retire(GLuint tex, GLuint rb, GLuint fbo, GLuint buf, GLuint prog, GLuint shd) {
    if (!(tex | rb | fbo | buf | prog | shd)) return;
    if (g_nretired >= 2048) { fprintf(stderr, "[gles] too many names waiting to be deleted: one leaks\n"); return; }
    g_retired[g_nretired].tex = tex, g_retired[g_nretired].rb = rb, g_retired[g_nretired].fbo = fbo;
    g_retired[g_nretired].buf = buf, g_retired[g_nretired].prog = prog, g_retired[g_nretired].shd = shd;
    g_nretired++;
}

/* ---- occlusion queries: GL ES 3.0 says only whether any sample passed ---- */
typedef struct { int used; GLuint name; int counting, ended; } qry_t;
#define MAX_QRY 1024
static qry_t g_qry[MAX_QRY];
static int g_nqry;
static gfx_query g_counting;                   /* the query counting now, or 0 */
static GLuint g_retired_q[256];
static int g_nretired_q;

/* ---- framebuffers: up to four colour targets with a depth target or none ---- */
typedef struct {
    gfx_texture color[GFX_MAX_TARGETS]; int n; gfx_texture depth;
    int part[GFX_MAX_TARGETS + 1];             /* each target's level and layer (level + 256 layer); the last the depth's */
    GLuint fbo; int dead;
} fb_t;
static fb_t g_fb[128];
static int g_nfb;
static void forget_fbs(gfx_texture t) {
    for (int i = 0; i < g_nfb; i++) {
        if (g_fb[i].depth == t) g_fb[i].dead = 1;
        for (int c = 0; c < g_fb[i].n; c++) if (g_fb[i].color[c] == t) g_fb[i].dead = 1;
    }
}

/* ---- what GL was last told ---- */
#define UNITS 96                               /* texture units this keeps track of */
#define KINDS 6
#ifndef GL_TEXTURE_BUFFER
#define GL_TEXTURE_BUFFER 0x8C2A
#endif
static GLuint g_cur_fbo = ~0u, g_cur_prog, g_cur_tex[UNITS][KINDS];   /* per unit and kind: the name + 1, 0 unknown */
static int g_active_unit;
static GLuint g_cur_vb, g_cur_ib;              /* the buffers bound for vertices and for indices */
/* What the vertex arrays were last pointed at: a buffer, where its first
 * vertex is, how far apart the vertices are and what they are made of. A
 * draw that reads the same says nothing about arrays at all. */
static struct { GLuint buf; size_t base; } g_arr[GFX_MAX_STREAMS];
static uint64_t g_arr_sig;                     /* the layout they were set for (pipe_t.sig) */
static unsigned g_divisor;                     /* arrays that advance per instance, a bit each */
static void arrays_forget(GLuint buf) { for (int s = 0; s < GFX_MAX_STREAMS; s++) if (!buf || g_arr[s].buf == buf) g_arr[s].buf = 0; }
static unsigned g_enabled;                     /* vertex arrays switched on, a bit each */
static struct {
    int known;
    GLint vx, vy;
    GLsizei vw, vh;
    float zn, zf;
    int scissor, sx, sy, sw, sh;
    int depth, zwrite;
    GLenum zfunc;
    int blend;
    GLenum sf, df, saf, daf, eq, eqa;
    float bcolor[4];
    int cull;
    GLenum face;
    int mask;
    int each;                                  /* targets were told their own blend and mask */
    int poff;                                  /* polygon offset on */
    float pfactor, punits, pclamp;
    int dclamp, wire;
    int stencil;
    GLenum sfunc[2], sfail[2], szfail[2], spass[2];   /* front, back */
    unsigned sref, sread, swrite;
} g_gl;
static void state_forget(void) { g_gl.known = 0; }

/* what the device has been asked for: applied at the next draw or clear */
static struct {
    gfx_texture color[GFX_MAX_TARGETS], depth;
    int part[GFX_MAX_TARGETS + 1];             /* target views: each one's level + 256 layer; the last the depth's */
    int ncolor;
    unsigned stencil_ref;
    int vx, vy, vw, vh;
    float zn, zf;
    int scissor, sx, sy, sw, sh;
    float bcolor[4];
    int pipe;                                  /* index + 1 */
    struct { gfx_texture t; gfx_sampler s; } tex[GFX_TEX_SLOTS];
    float consts[GFX_CONST_STAGES][1024][4];
    int nconsts[GFX_CONST_STAGES];
    uint32_t version[GFX_CONST_STAGES];
} g_want;

static void bind_fbo(GLuint f) { if (g_cur_fbo != f) glBindFramebuffer(GL_FRAMEBUFFER, f), g_cur_fbo = f; }
#ifndef GL_TEXTURE_CUBE_MAP_ARRAY
#define GL_TEXTURE_CUBE_MAP_ARRAY 0x9009
#endif
static const GLenum g_gl_target[KINDS] = { GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_3D, GL_TEXTURE_2D_ARRAY, GL_TEXTURE_CUBE_MAP_ARRAY,
                                           GL_TEXTURE_BUFFER };
static void bind_tex_as(int unit, int type, GLuint t) {
    if (g_cur_tex[unit][type] == t + 1) return;
    if (g_active_unit != unit) glActiveTexture(GL_TEXTURE0 + (GLenum)unit), g_active_unit = unit;
    glBindTexture(g_gl_target[type], t), g_cur_tex[unit][type] = t + 1;
}
static void bind_tex(int unit, GLuint t) { bind_tex_as(unit, GFX_TEX_2D, t); }

/* ---- the context, between threads ---- */
static void make_current(int on) {
    int failed = 0;
    unsigned me = (unsigned)((uintptr_t)pthread_self() >> 4) & 0xFFFFu;
    if (g_trace) fprintf(stderr, "[gles] thread %04X %s the context...\n", me, on ? "takes" : "lets go of");
    if (g_win) failed = SDL_GL_MakeCurrent(on ? g_win : NULL, on ? g_ctx : NULL) != 0;
#ifdef GLES_HAVE_EGL_HEADLESS
    else failed = !eglMakeCurrent(g_egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, on ? g_egl_ctx : EGL_NO_CONTEXT);
#endif
    if (g_trace || failed) fprintf(stderr, "[gles] thread %04X: %s%s\n", me, failed ? "FAILED " : "done", failed && g_win ? SDL_GetError() : "");
}
static void gl_leave(int waiting) {
    if (!g_owned || !pthread_equal(pthread_self(), g_owner) || (!waiting && !g_wanted)) return;
    glFlush();
    make_current(0);
    g_owned = 0;
}
static int enter(void) {
    if (!g_open) return 0;
    if (!g_owned || !pthread_equal(pthread_self(), g_owner)) {
        /* Whoever has it is waiting for the machine this thread holds, and
         * gives the context up as it gets its turn. */
        g_wanted = 1;
        for (int i = 0; g_owned && i < 10000; i++) if (gfx_yield) gfx_yield();
        g_wanted = 0;
        if (g_owned) {
            static int said;
            if (!said++) fprintf(stderr, "[gles] the thread that draws did not let go: drawing skipped\n");
            return 0;
        }
        make_current(1);
        g_owner = pthread_self(), g_owned = 1;
    }
    for (int i = 0; i < g_nfb; i++)
        if (g_fb[i].dead) {
            glDeleteFramebuffers(1, &g_fb[i].fbo);
            if (g_cur_fbo == g_fb[i].fbo) g_cur_fbo = ~0u;
            g_fb[i--] = g_fb[--g_nfb];
        }
    for (int i = 0; i < g_nretired; i++) {
        if (g_retired[i].tex) {
            glDeleteTextures(1, &g_retired[i].tex);
            for (int u = 0; u < UNITS; u++) for (int k = 0; k < KINDS; k++) if (g_cur_tex[u][k] == g_retired[i].tex + 1) g_cur_tex[u][k] = 0;
        }
        if (g_retired[i].rb) glDeleteRenderbuffers(1, &g_retired[i].rb);
        if (g_retired[i].fbo) { glDeleteFramebuffers(1, &g_retired[i].fbo); if (g_cur_fbo == g_retired[i].fbo) g_cur_fbo = ~0u; }
        if (g_retired[i].buf) {
            glDeleteBuffers(1, &g_retired[i].buf);          /* and its name may be given out again */
            if (g_cur_vb == g_retired[i].buf) g_cur_vb = 0;
            if (g_cur_ib == g_retired[i].buf) g_cur_ib = 0;
            arrays_forget(g_retired[i].buf);
        }
        if (g_retired[i].prog) { glDeleteProgram(g_retired[i].prog); if (g_cur_prog == g_retired[i].prog) g_cur_prog = 0; }
        if (g_retired[i].shd) glDeleteShader(g_retired[i].shd);
    }
    g_nretired = 0;
    if (g_nretired_q) glDeleteQueries(g_nretired_q, g_retired_q), g_nretired_q = 0;
    return 1;
}

/* ---- opening ---- */
#ifdef GLES_HAVE_EGL_HEADLESS
static int open_headless(void) {
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    EGLint major, minor, n = 0;
    EGLConfig cfg;
    static const EGLint want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE };
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) return -1;
    eglBindAPI(EGL_OPENGL_ES_API);
    if (!eglChooseConfig(dpy, want, &cfg, 1, &n) || n < 1) return -1;
    EGLContext ctx = EGL_NO_CONTEXT;
    for (int m = 2; m >= 0 && ctx == EGL_NO_CONTEXT; m--) {       /* the highest OpenGL ES 3 there is */
        const EGLint version[] = { EGL_CONTEXT_MAJOR_VERSION, 3, 0x30FB /* EGL_CONTEXT_MINOR_VERSION */, m, EGL_NONE };
        ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, version);
    }
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) return -1;
    g_egl_dpy = dpy, g_egl_ctx = ctx;
    return 0;
}
#endif
static int open_window(int w, int h) {
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) { snprintf(g_error, sizeof g_error, "SDL: %s", SDL_GetError()); return -1; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    g_win = SDL_CreateWindow(g_cfg.title ? g_cfg.title : "Direct3D", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, w, h,
                             SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
    if (!g_win) { snprintf(g_error, sizeof g_error, "no window: %s", SDL_GetError()); return -1; }
    for (int m = 2; m >= 0 && !g_ctx; m--) {         /* the highest OpenGL ES 3 there is */
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, m);
        g_ctx = SDL_GL_CreateContext(g_win);
    }
    if (!g_ctx) { snprintf(g_error, sizeof g_error, "no OpenGL ES 3 context: %s", SDL_GetError()); return -1; }
    return 0;
}
static int gl_open(const gfx_open_desc *d) {
    int rc = -1;
    g_cfg = *d;
#ifdef GLES_HAVE_EGL_HEADLESS
    if (d->headless) rc = open_headless();
#endif
    if (rc != 0 && !d->headless) rc = open_window(d->w, d->h);
    if (rc != 0) {
        fprintf(stderr, "[gles] no OpenGL ES 3 context to draw with%s%s\n", g_error[0] ? ": " : "", g_error);
        return -1;
    }
    g_owner = pthread_self(), g_owned = 1, g_open = 1;
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    g_have_aniso = ext && strstr(ext, "texture_filter_anisotropic");
    /* the formats: ES 3.0's own, and what the extensions add */
    g_sampled = FBIT(GFX_FMT_RGBA8) | FBIT(GFX_FMT_RGBA4) | FBIT(GFX_FMT_R8) | FBIT(GFX_FMT_RG8) | FBIT(GFX_FMT_RGB10A2) |
                FBIT(GFX_FMT_RGBA16F) | FBIT(GFX_FMT_RG16F) | FBIT(GFX_FMT_R16F);
    g_targets = FBIT(GFX_FMT_RGBA8) | FBIT(GFX_FMT_RGBA4) | FBIT(GFX_FMT_R8) | FBIT(GFX_FMT_RG8) | FBIT(GFX_FMT_RGB10A2) |
                FBIT(GFX_FMT_D16) | FBIT(GFX_FMT_D24S8) | FBIT(GFX_FMT_D32F) | FBIT(GFX_FMT_D32FS8);
    if (ext && strstr(ext, "texture_float_linear"))          /* sampled linearly: else they would read black */
        g_sampled |= FBIT(GFX_FMT_RGBA32F) | FBIT(GFX_FMT_RG32F) | FBIT(GFX_FMT_R32F);
    if (ext && strstr(ext, "texture_compression_s3tc")) g_sampled |= FBIT(GFX_FMT_BC1) | FBIT(GFX_FMT_BC2) | FBIT(GFX_FMT_BC3);
    if (ext && strstr(ext, "texture_compression_rgtc")) g_sampled |= FBIT(GFX_FMT_BC4) | FBIT(GFX_FMT_BC5);
    if (ext && strstr(ext, "texture_compression_s3tc_srgb")) g_sampled |= FBIT(GFX_FMT_BC1_SRGB) | FBIT(GFX_FMT_BC2_SRGB) | FBIT(GFX_FMT_BC3_SRGB);
    if (ext && strstr(ext, "texture_compression_bptc")) g_sampled |= FBIT(GFX_FMT_BC6H) | FBIT(GFX_FMT_BC7) | FBIT(GFX_FMT_BC7_SRGB);
    /* ES 3.0's own: sRGB, BGRA as RGBA, packed float, signed, the integer formats (drawn into too, but signed and packed float) */
    g_sampled |= FBIT(GFX_FMT_BGRA8) | FBIT(GFX_FMT_RGBA8_SRGB) | FBIT(GFX_FMT_BGRA8_SRGB) | FBIT(GFX_FMT_R11G11B10F) |
                 FBIT(GFX_FMT_RGBA8_SNORM) | FBIT(GFX_FMT_RG8_SNORM);
    g_targets |= FBIT(GFX_FMT_BGRA8) | FBIT(GFX_FMT_RGBA8_SRGB) | FBIT(GFX_FMT_BGRA8_SRGB);
    for (int f = GFX_FMT_R8UI; f <= GFX_FMT_RGBA32I; f++) g_sampled |= FBIT(f), g_targets |= FBIT(f);
    if (ext && strstr(ext, "EXT_color_buffer_float")) g_targets |= FBIT(GFX_FMT_R11G11B10F);
    g_texture_views = ext && (strstr(ext, "OES_texture_view") || strstr(ext, "EXT_texture_view"));
    if (ext && strstr(ext, "EXT_texture_norm16")) {
        g_sampled |= FBIT(GFX_FMT_RGBA16) | FBIT(GFX_FMT_RG16) | FBIT(GFX_FMT_R16);
        g_targets |= FBIT(GFX_FMT_RGBA16) | FBIT(GFX_FMT_RG16) | FBIT(GFX_FMT_R16);
    }
    if (ext && strstr(ext, "EXT_color_buffer_float"))
        g_targets |= FBIT(GFX_FMT_RGBA16F) | FBIT(GFX_FMT_RG16F) | FBIT(GFX_FMT_R16F) | FBIT(GFX_FMT_RGBA32F) |
                     FBIT(GFX_FMT_RG32F) | FBIT(GFX_FMT_R32F);
    else if (ext && strstr(ext, "EXT_color_buffer_half_float"))
        g_targets |= FBIT(GFX_FMT_RGBA16F) | FBIT(GFX_FMT_RG16F) | FBIT(GFX_FMT_R16F);
    g_trace = getenv("HLE_D3D9_TRACE") != NULL;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &g_max_tex);
    glGetIntegerv(GL_MAX_DRAW_BUFFERS, &g_max_targets);
    glGetIntegerv(GL_MINOR_VERSION, &g_es_minor);
    if (g_es_minor >= 1) {
#ifdef GLES_HAVE_EGL_HEADLESS
        void *(*get)(const char *) = g_win ? SDL_GL_GetProcAddress : (void *(*)(const char *))eglGetProcAddress;
#else
        void *(*get)(const char *) = SDL_GL_GetProcAddress;
#endif
        *(void **)&p_glDispatchCompute = get("glDispatchCompute");
        *(void **)&p_glMemoryBarrier = get("glMemoryBarrier");
        *(void **)&p_glBindImageTexture = get("glBindImageTexture");
        *(void **)&p_glCopyImageSubData = get("glCopyImageSubData");
        if (!p_glCopyImageSubData) *(void **)&p_glCopyImageSubData = get("glCopyImageSubDataEXT");
        *(void **)&p_glTextureView = get("glTextureViewOES");
        if (!p_glTextureView) *(void **)&p_glTextureView = get("glTextureViewEXT");
        static const char *const sfx[3] = { "", "OES", "EXT" };
        for (int k = 0; k < 3 && !p_glColorMaski; k++) {
            if (k == 0 && g_es_minor < 2) continue;
            if (k && !(ext && strstr(ext, k == 1 ? "OES_draw_buffers_indexed" : "EXT_draw_buffers_indexed"))) continue;
            char nm[48];
            snprintf(nm, sizeof nm, "glEnablei%s", sfx[k]), *(void **)&p_glEnablei = get(nm);
            snprintf(nm, sizeof nm, "glDisablei%s", sfx[k]), *(void **)&p_glDisablei = get(nm);
            snprintf(nm, sizeof nm, "glBlendFuncSeparatei%s", sfx[k]), *(void **)&p_glBlendFuncSeparatei = get(nm);
            snprintf(nm, sizeof nm, "glBlendEquationSeparatei%s", sfx[k]), *(void **)&p_glBlendEquationSeparatei = get(nm);
            snprintf(nm, sizeof nm, "glColorMaski%s", sfx[k]), *(void **)&p_glColorMaski = get(nm);
            if (!p_glEnablei || !p_glDisablei || !p_glBlendFuncSeparatei || !p_glBlendEquationSeparatei || !p_glColorMaski)
                p_glEnablei = NULL, p_glDisablei = NULL, p_glBlendFuncSeparatei = NULL, p_glBlendEquationSeparatei = NULL, p_glColorMaski = NULL;
        }
        if (ext && strstr(ext, "EXT_polygon_offset_clamp")) *(void **)&p_glPolygonOffsetClampEXT = get("glPolygonOffsetClampEXT");
        if (ext && strstr(ext, "NV_polygon_mode")) *(void **)&p_glPolygonModeNV = get("glPolygonModeNV");
        if (g_es_minor >= 2) *(void **)&p_glTexBufferRange = get("glTexBufferRange");
        if (!p_glTexBufferRange && ext && strstr(ext, "OES_texture_buffer")) *(void **)&p_glTexBufferRange = get("glTexBufferRangeOES");
        if (!p_glTexBufferRange && ext && strstr(ext, "EXT_texture_buffer")) *(void **)&p_glTexBufferRange = get("glTexBufferRangeEXT");
    }
    g_have_depth_clamp = ext && strstr(ext, "EXT_depth_clamp");
    g_have_border = g_es_minor >= 2 || (ext && strstr(ext, "texture_border_clamp"));
    glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &g_uniform_align);
    if (g_es_minor >= 1) glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &g_max_ssbo), glGetIntegerv(GL_MAX_IMAGE_UNITS, &g_max_images);
    if (g_max_targets > GFX_MAX_TARGETS) g_max_targets = GFX_MAX_TARGETS;
    if (g_max_targets < 1) g_max_targets = 1;
    fprintf(stderr, "[d3d9] %s, %s (%s)\n", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER),
            d->headless ? "no window" : "window");
    GLuint vao;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glDisable(GL_DITHER);
    return 0;
}
static void gl_caps(gfx_caps *c) {
    c->name = "OpenGL ES 3";
    c->lang = GFX_LANG_GLSL_ES300;
    c->flip_y = 1;
    c->z_minus1 = 1;
    c->max_texture = g_max_tex;
    c->rgba4 = 1;
    c->max_targets = g_max_targets;
    c->write_mask_each = c->blend_each = p_glColorMaski != NULL;     /* ES 3.2 or *_draw_buffers_indexed */
    c->wireframe = p_glPolygonModeNV != NULL, c->depth_clamp = g_have_depth_clamp, c->depth_bias_clamp = p_glPolygonOffsetClampEXT != NULL;
    c->texel_buffers = p_glTexBufferRange != NULL;
    c->queries = 1, c->query_exact = 0;        /* GL_ANY_SAMPLES_PASSED_CONSERVATIVE: whether, not how many */
    c->sampled = g_sampled, c->target = g_targets, c->views = g_texture_views && p_glTextureView;
    c->geometry = g_es_minor >= 2, c->compute = c->storage = g_es_minor >= 1 && p_glDispatchCompute && p_glMemoryBarrier;
    c->uniform_align = g_uniform_align > 0 ? g_uniform_align : 256;
    c->lang11 = g_es_minor >= 2 ? GFX_LANG_GLSL_ES320 : 0;
    /* Each kind has numbers of its own in GL: uniform buffers 14 a stage, texture
     * units 16 a stage; storage buffers and images 8 a stage where there are
     * enough, else every stage from 0 */
    for (int s = 0; s < GFX_STAGES; s++) {
        c->binding_base[s][GFX_RES_UNIFORM - 1] = (uint16_t)(14 * s);
        c->binding_base[s][GFX_RES_SAMPLED - 1] = (uint16_t)(16 * s);
        c->binding_base[s][GFX_RES_STORAGE - 1] = (uint16_t)(g_max_ssbo >= 32 ? 8 * s : 0);
        c->binding_base[s][GFX_RES_IMAGE - 1] = (uint16_t)(g_max_images >= 32 ? 8 * s : 0);
    }
}
static void *gl_window(void) { return g_win; }
static void gl_drawable_size(int *w, int *h) {
    *w = *h = 0;
    if (g_win) SDL_GL_GetDrawableSize(g_win, w, h);
}
static const char *gl_last_error(void) { return g_error; }

/* ---- textures ---- */
static int new_slot(void *table, size_t elem, int *n, int max) {
    uint8_t *t = (uint8_t *)table;
    for (int i = 0; i < *n; i++) if (!*(int *)(t + (size_t)i * elem)) return i;
    if (*n >= max) return -1;
    return (*n)++;
}
/* A target's storage made now: cleared opaque black (a format without alpha
 * keeps its alpha at 1, and nothing writes it: see the pipeline's mask). */
static void samp_unknown(tex_t *t);
static void target_storage(tex_t *t) {
    state_forget();                            /* the clear below has a mask and a scissor of its own */
    glGenTextures(1, &t->name);
    bind_tex(0, t->name);
    gfx_format tf = g_glfmt[t->fmt].fmt ? t->fmt : GFX_FMT_RGBA8;
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)g_glfmt[tf].inner, t->w, t->h, 0, g_glfmt[tf].fmt, g_glfmt[tf].type, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    samp_unknown(t);
    t->defined = 1;
    GLuint f;
    glGenFramebuffers(1, &f);
    bind_fbo(f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->name, 0);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    bind_fbo(0);
    glDeleteFramebuffers(1, &f);
}
static gfx_texture gl_texture_create(const gfx_texture_desc *d) {
    if (!enter()) return 0;
    int i = new_slot(g_tex, sizeof g_tex[0], &g_ntex, MAX_TEX);
    if (i < 0) { fprintf(stderr, "[gles] out of textures\n"); return 0; }
    tex_t *t = &g_tex[i];
    memset(t, 0, sizeof *t);
    t->used = 1, t->w = d->w, t->h = d->h, t->levels = d->levels > 0 ? d->levels : 1, t->fmt = d->fmt, t->use = d->use;
    t->type = d->type == GFX_TEX_CUBE || d->type == GFX_TEX_3D ? d->type : GFX_TEX_2D;
    t->layers = t->type == GFX_TEX_3D ? 1 : d->layers > 0 ? d->layers : t->type == GFX_TEX_CUBE ? 6 : 1;
    t->kind = t->type == GFX_TEX_CUBE ? (t->layers > 6 ? 4 : 1) : t->type == GFX_TEX_3D ? 2 : t->layers > 1 ? 3 : 0;
    t->target = g_gl_target[t->kind];
    samp_unknown(t);
    int fixed = t->kind != 0 || (d->use & GFX_USE_VIEWS) || ((d->use & GFX_USE_TARGET) && t->levels > 1);
    if (fixed && !(d->use & GFX_USE_DEPTH)) {
        /* All its storage from the start, every level, face, layer or slice
         * (a cube, a volume, an array, a texture views are made of, a target
         * of many levels): filled a part at a time. */
        GLenum inner = g_glfmt[t->fmt].inner ? g_glfmt[t->fmt].inner : GL_RGBA8;
        glGenTextures(1, &t->name);
        bind_tex_as(0, t->kind, t->name);
        if (t->kind == 0 || t->kind == 1) glTexStorage2D(t->target, t->levels, inner, d->w, d->h);
        else glTexStorage3D(t->target, t->levels, inner, d->w, d->h, t->kind == 2 ? (d->depth > 0 ? d->depth : 1) : t->layers);
        t->defined = ~0u;
    } else if ((d->use & GFX_USE_DEPTH) && (d->use & GFX_USE_SAMPLED)) {     /* a depth texture */
        glGenTextures(1, &t->name);
        bind_tex(0, t->name);
        glTexStorage2D(GL_TEXTURE_2D, 1, gfx_format_is_depth(d->fmt) ? g_glfmt[d->fmt].inner : GL_DEPTH24_STENCIL8, d->w, d->h);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST), t->samp.min = GL_NEAREST;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST), t->samp.mag = GL_NEAREST;
        t->defined = ~0u;
    } else if (d->use & GFX_USE_DEPTH) {
        t->rb = 1;
        glGenRenderbuffers(1, &t->name);
        glBindRenderbuffer(GL_RENDERBUFFER, t->name);
        glRenderbufferStorage(GL_RENDERBUFFER, gfx_format_is_depth(d->fmt) ? g_glfmt[d->fmt].inner : GL_DEPTH24_STENCIL8, d->w, d->h);
    } else if (d->use & GFX_USE_TARGET) {
        target_storage(t);
    } else {
        glGenTextures(1, &t->name);
        bind_tex(0, t->name);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, t->levels - 1);
        if (t->fmt != GFX_FMT_RGBA8 && t->fmt != GFX_FMT_RGBA4 && g_glfmt[t->fmt].inner) {
            /* the formats past the first two: all their storage now (theirs fill in place) */
            glTexStorage2D(GL_TEXTURE_2D, t->levels, g_glfmt[t->fmt].inner, d->w, d->h);
            t->defined = ~0u;
        }
    }
    uint8_t swz[4];
    memcpy(swz, d->swizzle, 4);
    if ((t->fmt == GFX_FMT_BGRA8 || t->fmt == GFX_FMT_BGRA8_SRGB) && !(swz[0] | swz[1] | swz[2] | swz[3]))
        swz[0] = GFX_SWZ_B, swz[1] = GFX_SWZ_G, swz[2] = GFX_SWZ_R, swz[3] = GFX_SWZ_A;      /* its bytes, as RGBA's */
    if (!(d->use & GFX_USE_TARGET) && !t->rb && (swz[0] | swz[1] | swz[2] | swz[3])) {
        static const GLint sw[7] = { 0, GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA, GL_ZERO, GL_ONE };
        static const GLint self[4] = { GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA };
        for (int k = 0; k < 4; k++)
            glTexParameteri(t->target, GL_TEXTURE_SWIZZLE_R + (GLenum)k, swz[k] && swz[k] < 7 ? sw[swz[k]] : self[k]);
    }
    return (gfx_texture)(i + 1);
}
static void gl_texture_upload(gfx_texture h, int level, int layer, int x, int y, int w, int h_, const void *px, int row_bytes) {
    tex_t *t = T(h);
    if (!t || !enter() || level < 0 || level >= 32) return;
    int four = t->fmt == GFX_FMT_RGBA4;
    GLenum inner = four ? GL_RGBA4 : GL_RGBA8, type = four ? GL_UNSIGNED_SHORT_4_4_4_4 : GL_UNSIGNED_BYTE;
    if (t->kind != 0 || t->defined == ~0u || (t->fmt != GFX_FMT_RGBA8 && t->fmt != GFX_FMT_RGBA4)) {
        /* storage made at the start: filled in place, in the texture's own format */
        if (!px || layer < 0 || (t->kind == 1 && layer > 5)) return;
        bind_tex_as(0, t->kind, t->name);
        GLenum tgt = t->kind == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)layer : GL_TEXTURE_2D;
        int by_slice = t->kind >= 2;           /* 3D, arrays: a slice or a layer of a 3D storage */
        if (compressed(t->fmt)) {
            int block;
            gfx_format_bytes(t->fmt, &block);
            GLsizei size = (GLsizei)(row_bytes * ((h_ + block - 1) / block));
            if (by_slice) glCompressedTexSubImage3D(t->target, level, x, y, layer, w, h_, 1, g_glfmt[t->fmt].inner, size, px);
            else glCompressedTexSubImage2D(tgt, level, x, y, w, h_, g_glfmt[t->fmt].inner, size, px);
        } else {
            GLenum f = g_glfmt[t->fmt].fmt ? g_glfmt[t->fmt].fmt : GL_RGBA, ty = g_glfmt[t->fmt].fmt ? g_glfmt[t->fmt].type : GL_UNSIGNED_BYTE;
            if (by_slice) glTexSubImage3D(t->target, level, x, y, layer, w, h_, 1, f, ty, px);
            else glTexSubImage2D(tgt, level, x, y, w, h_, f, ty, px);
        }
        if (t->use & GFX_USE_TARGET) state_forget();
        return;
    }
    int bpp = four ? 2 : 4;
    int lw = t->w >> level, lh = t->h >> level;
    if (lw < 1) lw = 1;
    if (lh < 1) lh = 1;
    (void)row_bytes;                           /* rows are packed: w * bytes a pixel */
    (void)bpp;
    bind_tex(0, t->name);
    int whole = x == 0 && y == 0 && w == lw && h_ == lh;
    /* A level GL has no storage for yet is made by its first fill, which is a
     * whole one: the texture's own first fill, at the size and format it keeps. */
    if (whole && !(t->defined & (1u << level))) {
        glTexImage2D(GL_TEXTURE_2D, level, (GLint)inner, lw, lh, 0, GL_RGBA, type, px);
        t->defined |= 1u << level;
    } else if (whole && !px) {
        glTexImage2D(GL_TEXTURE_2D, level, (GLint)inner, lw, lh, 0, GL_RGBA, type, NULL);
    } else if (px) {
        glTexSubImage2D(GL_TEXTURE_2D, level, x, y, w, h_, GL_RGBA, type, px);
    }
    if (t->use & GFX_USE_TARGET) state_forget();
}
static GLuint fbo_for(const gfx_texture *color, int n, gfx_texture depth);
/* glReadPixels, or with read_quarter the same from as many reads as it takes
 * when only the first quarter of each row read comes back: each asks for
 * four times the columns still missing and keeps a quarter. */
static void read_rgba(int x, int y, int w, int h, uint8_t *rgba) {
    if (!g_cfg.read_quarter) { glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba); return; }
    uint8_t *part = malloc((size_t)(w > 4 ? w : 4) * (size_t)h * 4);
    if (!part) return;
    for (int done = 0; done < w;) {
        int ask = w - done < 4 ? 4 : w - done, good = ask / 4;      /* the last columns: asked past the edge */
        glReadPixels(x + done, y, ask, h, GL_RGBA, GL_UNSIGNED_BYTE, part);
        for (int r = 0; r < h; r++) memcpy(rgba + ((size_t)r * (size_t)w + (size_t)done) * 4, part + (size_t)r * (size_t)ask * 4, (size_t)good * 4);
        done += good;
    }
    free(part);
}
static int gl_texture_read(gfx_texture h, int x, int y, int w, int h_, uint8_t *rgba) {
    tex_t *t = T(h);
    if (!t || !(t->use & GFX_USE_TARGET) || t->fmt != GFX_FMT_RGBA8 || !enter()) return -1;
    bind_fbo(fbo_for(&h, 1, 0));
    read_rgba(x, y, w, h_, rgba);
    return 0;
}
static void gl_texture_destroy(gfx_texture h) {
    tex_t *t = T(h);
    if (!t) return;
    forget_fbs(h);
    if (t->rb) retire(0, t->name, 0, 0, 0, 0); else retire(t->name, 0, 0, 0, 0, 0);       /* (a texture view's: its own name) */
    for (int u = 0; u < GFX_TEX_SLOTS; u++) if (g_want.tex[u].t == h) g_want.tex[u].t = 0;
    for (int c = 0; c < g_want.ncolor; c++) if (g_want.color[c] == h) g_want.color[c] = 0;
    if (g_want.depth == h) g_want.depth = 0;
    memset(t, 0, sizeof *t);
}

/* The framebuffer of n colour targets (each drawn into by the pixel stage's
 * output of its number) and a depth target, made the first time. */
/* A level and a layer of a texture, attached where it goes. */
static void attach(GLenum at, const tex_t *t, int part) {
    int level = part & 255, layer = part >> 8;
    if (t->rb) glFramebufferRenderbuffer(GL_FRAMEBUFFER, at, GL_RENDERBUFFER, t->name);
    else if (t->kind == 0) glFramebufferTexture2D(GL_FRAMEBUFFER, at, GL_TEXTURE_2D, t->name, level);
    else if (t->kind == 1) glFramebufferTexture2D(GL_FRAMEBUFFER, at, GL_TEXTURE_CUBE_MAP_POSITIVE_X + (GLenum)layer, t->name, level);
    else glFramebufferTextureLayer(GL_FRAMEBUFFER, at, t->name, level, layer);
}
static GLuint fbo_parts(const gfx_texture *color, int n, gfx_texture depth, const int *part);
static GLuint fbo_for(const gfx_texture *color, int n, gfx_texture depth) {
    static const int none[GFX_MAX_TARGETS + 1];
    return fbo_parts(color, n, depth, none);
}
static GLuint fbo_parts(const gfx_texture *color, int n, gfx_texture depth, const int *part) {
    if (n > GFX_MAX_TARGETS) n = GFX_MAX_TARGETS;
    for (int i = 0; i < g_nfb; i++)
        if (!g_fb[i].dead && g_fb[i].n == n && g_fb[i].depth == depth && !memcmp(g_fb[i].color, color, (size_t)n * sizeof *color) &&
            !memcmp(g_fb[i].part, part, (size_t)n * sizeof *part) && g_fb[i].part[GFX_MAX_TARGETS] == part[GFX_MAX_TARGETS])
            return g_fb[i].fbo;
    tex_t *c = n ? T(color[0]) : NULL, *d = T(depth);
    GLuint f;
    glGenFramebuffers(1, &f);
    bind_fbo(f);
    GLenum bufs[GFX_MAX_TARGETS];
    for (int i = 0; i < n; i++) {
        tex_t *ci = T(color[i]);
        bufs[i] = ci && ci->kind != 2 ? GL_COLOR_ATTACHMENT0 + (GLenum)i : GL_NONE;
        if (bufs[i] != GL_NONE) attach(GL_COLOR_ATTACHMENT0 + (GLenum)i, ci, part[i]);
    }
    if (n > 1) glDrawBuffers(n, bufs);
    if (d) {
        int stencil = gfx_format_has_stencil(d->fmt);
        GLenum at = stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
        attach(at, d, part[GFX_MAX_TARGETS]);
    }
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE)
        fprintf(stderr, "[gles] framebuffer %dx%d (depth %s) is not complete: 0x%X\n", c ? c->w : 0, c ? c->h : 0, d ? "yes" : "no", st);
    if (g_nfb < 128) {
        memset(&g_fb[g_nfb], 0, sizeof g_fb[g_nfb]);
        memcpy(g_fb[g_nfb].color, color, (size_t)n * sizeof *color);
        memcpy(g_fb[g_nfb].part, part, (size_t)n * sizeof *part), g_fb[g_nfb].part[GFX_MAX_TARGETS] = part[GFX_MAX_TARGETS];
        g_fb[g_nfb].n = n, g_fb[g_nfb].depth = depth, g_fb[g_nfb].fbo = f, g_nfb++;
    } else {
        static int said;
        if (!said++) fprintf(stderr, "[gles] more than 128 framebuffers at once: some are made again each time\n");
        retire(0, 0, f, 0, 0, 0);
    }
    return f;
}

/* ---- buffers ---- */
static gfx_buffer gl_buffer_create(gfx_buffer_kind k, size_t size, const void *data) {
    if (!enter()) return 0;
    int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
    if (i < 0) return 0;
    buf_t *b = &g_buf[i];
    b->used = 1, b->target = k == GFX_BUF_INDEX ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER, b->size = size;
    glGenBuffers(1, &b->name);
    if (b->target == GL_ARRAY_BUFFER) glBindBuffer(GL_ARRAY_BUFFER, b->name), g_cur_vb = b->name;
    else glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b->name), g_cur_ib = b->name;
    glBufferData(b->target, (GLsizeiptr)size, data, GL_STATIC_DRAW);
    return (gfx_buffer)(i + 1);
}
static void bind_buffer(const buf_t *b) {
    if (b->target == GL_ARRAY_BUFFER) { if (g_cur_vb != b->name) glBindBuffer(GL_ARRAY_BUFFER, b->name), g_cur_vb = b->name; }
    else if (b->target == GL_ELEMENT_ARRAY_BUFFER) { if (g_cur_ib != b->name) glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, b->name), g_cur_ib = b->name; }
    else glBindBuffer(b->target, b->name);    /* uniforms, storage: a binding of their own, nothing else moved */
}
static void gl_buffer_update(gfx_buffer h, size_t offset, size_t size, const void *data) {
    buf_t *b = B(h);
    if (!b || !enter()) return;
    bind_buffer(b);
    if (offset == 0 && size == b->size) glBufferData(b->target, (GLsizeiptr)size, data, GL_STATIC_DRAW);
    else glBufferSubData(b->target, (GLintptr)offset, (GLsizeiptr)size, data);
}
static void gl_buffer_destroy(gfx_buffer h) {
    buf_t *b = B(h);
    if (!b) return;
    retire(0, 0, 0, b->name, 0, 0);
    memset(b, 0, sizeof *b);
}

/* Vertices and indices that are sent with their draw go one after another
 * into a buffer that is thrown away for a fresh one only when it is full: a
 * buffer a draw, allocated and filled, was most of the driver's work for
 * small draws. A range is written through a mapping that asks for no
 * waiting (nothing still being drawn is overwritten). */
typedef struct { GLenum target; size_t room, cap, at; GLuint name; } stream_t;
static stream_t g_stream[GFX_BUF_KINDS] = { { GL_ARRAY_BUFFER, 4u << 20, 0, 0, 0 }, { GL_ELEMENT_ARRAY_BUFFER, 1u << 20, 0, 0, 0 },
                                            { GL_UNIFORM_BUFFER, 2u << 20, 0, 0, 0 } };
static gfx_buffer g_stream_h[GFX_BUF_KINDS];
static void gl_stream(gfx_buffer_kind k, const void *src, size_t n, size_t align, gfx_buffer *bh, size_t *offset) {
    *bh = 0, *offset = 0;
    if (!enter()) return;
    stream_t *st = &g_stream[k];
    if (!g_stream_h[k]) {                      /* a buffer slot of its own, so draws can name it */
        int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
        if (i < 0) return;
        glGenBuffers(1, &st->name);
        g_buf[i].used = 1, g_buf[i].name = st->name, g_buf[i].target = st->target, g_buf[i].size = 0;
        g_stream_h[k] = (gfx_buffer)(i + 1);
    }
    bind_buffer(&g_buf[g_stream_h[k] - 1]);
    *bh = g_stream_h[k];
    if (!g_cfg.stream) {                       /* a buffer of its own for every draw, and its arrays said again */
        glBufferData(st->target, (GLsizeiptr)n, src, GL_STREAM_DRAW);
        st->cap = st->at = 0;
        if (st->target == GL_ARRAY_BUFFER) arrays_forget(0);
        return;
    }
    size_t at = (st->at + align - 1) / align * align;
    if (!st->cap || at + n > st->cap) {
        st->cap = n > st->room ? n : st->room;
        glBufferData(st->target, (GLsizeiptr)st->cap, NULL, GL_STREAM_DRAW);
        at = 0;
    }
    void *to = glMapBufferRange(st->target, (GLintptr)at, (GLsizeiptr)n, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
    if (to) memcpy(to, src, n), glUnmapBuffer(st->target);
    else glBufferSubData(st->target, (GLintptr)at, (GLsizeiptr)n, src);
    st->at = at + n;
    *offset = at;
}

/* ---- shaders and pipelines ---- */
static gfx_shader gl_shader_create(gfx_stage stage, const char *src) {
    if (!enter()) return 0;
    GLenum kind = stage == GFX_STAGE_VERTEX ? GL_VERTEX_SHADER : stage == GFX_STAGE_GEOMETRY ? GL_GEOMETRY_SHADER :
                  stage == GFX_STAGE_COMPUTE ? GL_COMPUTE_SHADER : GL_FRAGMENT_SHADER;
    GLuint s = glCreateShader(kind);
    GLint ok = 0;
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "[gles] a %s program did not compile:\n%s\n%s\n", kind == GL_VERTEX_SHADER ? "vertex" : "pixel", log, src);
        glDeleteShader(s);
        return 0;
    }
    int i = new_slot(g_shd, sizeof g_shd[0], &g_nshd, MAX_SHD);
    if (i < 0) { glDeleteShader(s); return 0; }
    g_shd[i].used = 1, g_shd[i].name = s, g_shd[i].st = stage;
    return (gfx_shader)(i + 1);
}
static void gl_shader_destroy(gfx_shader h) {
    shd_t *s = SLOT(g_shd, g_nshd, h);
    if (!s) return;
    retire(0, 0, 0, 0, 0, s->name);
    memset(s, 0, sizeof *s);
}
static int program_for(GLuint vs, GLuint gs, GLuint fs) {      /* (a compute program: vs alone) */
    for (int i = 0; i < g_nprog; i++) if (g_prog[i].used && g_prog[i].vs == vs && g_prog[i].gs == gs && g_prog[i].fs == fs) return i;
    int i = new_slot(g_prog, sizeof g_prog[0], &g_nprog, MAX_PROG);
    if (i < 0) return -1;
    prog_t *p = &g_prog[i];
    memset(p, 0, sizeof *p);
    GLint ok = 0;
    p->id = glCreateProgram();
    glAttachShader(p->id, vs);
    if (gs) glAttachShader(p->id, gs);
    if (fs) glAttachShader(p->id, fs);
    glLinkProgram(p->id);
    glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(p->id, sizeof log, NULL, log);
        fprintf(stderr, "[gles] a program did not link: %s\n", log);
        glDeleteProgram(p->id);
        return -1;
    }
    p->used = 1, p->vs = vs, p->gs = gs, p->fs = fs;
    glUseProgram(p->id), g_cur_prog = p->id;
    char name[8];
    for (int u = 0; u < GFX_TEX_SLOTS; u++) {
        snprintf(name, sizeof name, "u_t%d", u);
        GLint loc = glGetUniformLocation(p->id, name);
        if (loc >= 0) glUniform1i(loc, u);
    }
    p->loc[GFX_STAGE_VERTEX] = glGetUniformLocation(p->id, "u_vc");
    p->loc[GFX_STAGE_FRAGMENT] = glGetUniformLocation(p->id, "u_pc");
    return i;
}
static uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }
static gfx_pipeline gl_pipeline_create(const gfx_pipeline_desc *d) {
    for (int i = 0; i < g_npipe; i++) if (g_pipe[i].used && !memcmp(&g_pipe[i].d, d, sizeof *d)) return (gfx_pipeline)(i + 1);
    shd_t *vs = SLOT(g_shd, g_nshd, d->vs), *fs = SLOT(g_shd, g_nshd, d->fs), *gs = SLOT(g_shd, g_nshd, d->gs);
    if (!vs || !fs || (d->gs && !gs) || !enter()) return 0;
    int pr = program_for(vs->name, gs ? gs->name : 0, fs->name);
    if (pr < 0) return 0;
    int i = new_slot(g_pipe, sizeof g_pipe[0], &g_npipe, MAX_PIPE);
    if (i < 0) { fprintf(stderr, "[gles] out of pipelines\n"); return 0; }
    pipe_t *p = &g_pipe[i];
    memset(p, 0, sizeof *p);
    p->used = 1, p->d = *d, p->prog = pr;
    p->sig = 1469598103934665603ull;
    for (int a = 0; a < d->nattribs; a++) {
        const gfx_attrib *at = &d->attrib[a];
        p->want |= 1u << at->location, p->streams |= 1u << (at->stream & 15);
        p->sig = mix(p->sig, (uint64_t)at->location << 24 | (uint64_t)at->offset << 8 | at->format);
        p->sig = mix(p->sig, (uint64_t)at->stream << 32 | (uint64_t)d->stride[at->stream & 15] << 8 | (d->per_instance >> (at->stream & 15) & 1));
    }
    return (gfx_pipeline)(i + 1);
}
static void gl_pipeline_destroy(gfx_pipeline h) {
    pipe_t *p = SLOT(g_pipe, g_npipe, h);
    if (p) memset(p, 0, sizeof *p);             /* its program stays: others may share it */
}

/* ---- state ---- */
static void gl_set_targets(const gfx_texture *color, int n, gfx_texture depth) {
    if (n < 0) n = 0;
    if (n > GFX_MAX_TARGETS) n = GFX_MAX_TARGETS;
    memset(g_want.color, 0, sizeof g_want.color), memset(g_want.part, 0, sizeof g_want.part);
    if (n) memcpy(g_want.color, color, (size_t)n * sizeof *color);
    g_want.ncolor = n, g_want.depth = depth;
}
static void gl_set_stencil_ref(unsigned ref) { g_want.stencil_ref = ref & 255; }
static void gl_set_viewport(int x, int y, int w, int h, float zn, float zf) {
    g_want.vx = x, g_want.vy = y, g_want.vw = w, g_want.vh = h, g_want.zn = zn, g_want.zf = zf;
}
static void gl_set_scissor(int on, int x, int y, int w, int h) {
    g_want.scissor = on, g_want.sx = x, g_want.sy = y, g_want.sw = w, g_want.sh = h;
}
static void gl_set_blend_color(const float rgba[4]) { memcpy(g_want.bcolor, rgba, 16); }
static void gl_set_pipeline(gfx_pipeline p) { g_want.pipe = p && p <= (uint32_t)g_npipe && g_pipe[p - 1].used ? (int)p : 0; }
static void gl_set_constants(gfx_stage st, const float *v, int n, uint32_t version) {
    if (n > 1024) n = 1024;
    if (g_want.version[st] == version && g_want.nconsts[st] == n) return;
    memcpy(g_want.consts[st], v, (size_t)n * 16);
    g_want.nconsts[st] = n, g_want.version[st] = version;
}
static void gl_set_texture(int slot, gfx_texture t, const gfx_sampler *s) {
    if (slot < 0 || slot >= GFX_TEX_SLOTS) return;
    g_want.tex[slot].t = t;
    if (s) g_want.tex[slot].s = *s;
}

static GLenum blend_factor(int f) {
    static const GLenum gl[] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                 GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA_SATURATE,
                                 GL_CONSTANT_COLOR, GL_ONE_MINUS_CONSTANT_COLOR };
    return f >= 0 && f < (int)(sizeof gl / sizeof gl[0]) ? gl[f] : GL_ONE;
}
static const GLenum g_eq[] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };

/* Each target's own blend and write mask (blend_each, or masks that differ),
 * where GL has the indexed calls; else, if the last draw told each its own,
 * the shared state is told again in full. */
static void each_target(const gfx_pipeline_desc *d, int all) {
    int nt = d->ntargets < g_max_targets ? d->ntargets : g_max_targets, differ = 0;
    for (int c = 1; c < nt; c++) differ |= (d->write_mask[c] ^ d->write_mask[0]) & 15;
    if (!p_glColorMaski || (!(d->blend_each && nt > 1) && !differ)) {
        if (g_gl.each) {                       /* back to one state for all: told again */
            g_gl.each = 0, g_gl.mask = -1;
            if (d->blend) {
                glEnable(GL_BLEND);
                glBlendFuncSeparate(g_gl.sf, g_gl.df, g_gl.saf, g_gl.daf), glBlendEquationSeparate(g_gl.eq, g_gl.eqa);
            } else glDisable(GL_BLEND);
        }
        return;
    }
    int any = 0;
    for (int c = 0; c < nt; c++) {
        int own = c && d->blend_each;
        uint8_t on = own ? d->more[c - 1].blend : d->blend;
        any |= on;
        if (on) {
            p_glEnablei(GL_BLEND, (GLuint)c);
            uint8_t src = own ? d->more[c - 1].src : d->src, dst = own ? d->more[c - 1].dst : d->dst, op = own ? d->more[c - 1].op : d->op;
            uint8_t src_a = own ? d->more[c - 1].src_a : d->src_a, dst_a = own ? d->more[c - 1].dst_a : d->dst_a;
            uint8_t op_a = own ? d->more[c - 1].op_a : d->op_a;
            p_glBlendFuncSeparatei((GLuint)c, blend_factor(src), blend_factor(dst), blend_factor(src_a), blend_factor(dst_a));
            p_glBlendEquationSeparatei((GLuint)c, g_eq[op < 5 ? op : 0], g_eq[op_a < 5 ? op_a : 0]);
        } else p_glDisablei(GL_BLEND, (GLuint)c);
        int m = d->write_mask[c] & 15;
        p_glColorMaski((GLuint)c, (m & 1) != 0, (m & 2) != 0, (m & 4) != 0, (m & 8) != 0);
    }
    if (any && (all || memcmp(g_want.bcolor, g_gl.bcolor, 16))) {
        glBlendColor(g_want.bcolor[0], g_want.bcolor[1], g_want.bcolor[2], g_want.bcolor[3]);
        memcpy(g_gl.bcolor, g_want.bcolor, 16);
    }
    /* the shared state is no longer what g_gl says: the next draw that uses it tells it again */
    g_gl.each = 1, g_gl.blend = -1, g_gl.mask = -1;
    g_gl.sf = g_gl.df = g_gl.saf = g_gl.daf = g_gl.eq = g_gl.eqa = 0;
}

/* The targets, viewport, scissor and the pipeline's fixed state, given to
 * GL: only what is not as GL was last told. */
static const GLenum g_sop[8] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
static void apply_state(const pipe_t *p) {
    bind_fbo(fbo_parts(g_want.color, g_want.ncolor, g_want.depth, g_want.part));
    int all = !g_gl.known;
    GLint vx = g_want.vx, vy = g_want.vy;
    GLsizei vw = g_want.vw, vh = g_want.vh;
    if (all || vx != g_gl.vx || vy != g_gl.vy || vw != g_gl.vw || vh != g_gl.vh)
        glViewport(vx, vy, vw, vh), g_gl.vx = vx, g_gl.vy = vy, g_gl.vw = vw, g_gl.vh = vh;
    if (all || g_want.zn != g_gl.zn || g_want.zf != g_gl.zf)
        glDepthRangef(g_want.zn, g_want.zf), g_gl.zn = g_want.zn, g_gl.zf = g_want.zf;
    int scissor = g_want.scissor;
    if (scissor) {
        int sx = g_want.sx, sy = g_want.sy, sw = g_want.sw, sh = g_want.sh;
        if (all || !g_gl.scissor) glEnable(GL_SCISSOR_TEST);
        if (all || !g_gl.scissor || sx != g_gl.sx || sy != g_gl.sy || sw != g_gl.sw || sh != g_gl.sh)
            glScissor(sx, sy, sw, sh), g_gl.sx = sx, g_gl.sy = sy, g_gl.sw = sw, g_gl.sh = sh;
    } else if (all || g_gl.scissor) glDisable(GL_SCISSOR_TEST);
    g_gl.scissor = scissor;
    const gfx_pipeline_desc *d = &p->d;
    int depth = d->depth_test && g_want.depth;
    if (depth) {
        GLenum zfunc = GL_NEVER + (d->depth_func <= GFX_CMP_ALWAYS ? d->depth_func : GFX_CMP_ALWAYS);
        int zwrite = d->depth_write != 0;
        if (all || !g_gl.depth) glEnable(GL_DEPTH_TEST);
        if (all || !g_gl.depth || zfunc != g_gl.zfunc) glDepthFunc(zfunc), g_gl.zfunc = zfunc;
        if (all || !g_gl.depth || zwrite != g_gl.zwrite) glDepthMask((GLboolean)zwrite), g_gl.zwrite = zwrite;
    } else if (all || g_gl.depth) glDisable(GL_DEPTH_TEST);
    g_gl.depth = depth;
    /* The stencil test: front is what the guest calls clockwise, which is
     * GL's front here (see the culling below). */
    tex_t *zt = T(g_want.depth);
    int stencil = d->stencil && zt && gfx_format_has_stencil(zt->fmt);
    if (stencil) {
        int again = all || !g_gl.stencil;
        if (again) glEnable(GL_STENCIL_TEST);
        const gfx_stencil_face *fc[2] = { &d->front, &d->back };
        static const GLenum side[2] = { GL_FRONT, GL_BACK };
        unsigned ref = g_want.stencil_ref, rd = d->stencil_read, wr = d->stencil_write;
        for (int s = 0; s < 2; s++) {
            GLenum fn = GL_NEVER + (fc[s]->func <= GFX_CMP_ALWAYS ? fc[s]->func : GFX_CMP_ALWAYS);
            GLenum sf = g_sop[fc[s]->fail & 7], zf = g_sop[fc[s]->zfail & 7], ps = g_sop[fc[s]->pass & 7];
            if (again || fn != g_gl.sfunc[s] || ref != g_gl.sref || rd != g_gl.sread)
                glStencilFuncSeparate(side[s], fn, (GLint)ref, rd), g_gl.sfunc[s] = fn;
            if (again || sf != g_gl.sfail[s] || zf != g_gl.szfail[s] || ps != g_gl.spass[s])
                glStencilOpSeparate(side[s], sf, zf, ps), g_gl.sfail[s] = sf, g_gl.szfail[s] = zf, g_gl.spass[s] = ps;
        }
        if (again || wr != g_gl.swrite) glStencilMask(wr), g_gl.swrite = wr;
        g_gl.sref = ref, g_gl.sread = rd;
    } else if (all || g_gl.stencil) glDisable(GL_STENCIL_TEST);
    g_gl.stencil = stencil;
    if (d->blend) {
        GLenum sf = blend_factor(d->src), df = blend_factor(d->dst), saf = blend_factor(d->src_a), daf = blend_factor(d->dst_a);
        GLenum e = g_eq[d->op < 5 ? d->op : 0], ea = g_eq[d->op_a < 5 ? d->op_a : 0];
        int again = all || !g_gl.blend;
        if (again) glEnable(GL_BLEND);
        if (again || sf != g_gl.sf || df != g_gl.df || saf != g_gl.saf || daf != g_gl.daf)
            glBlendFuncSeparate(sf, df, saf, daf), g_gl.sf = sf, g_gl.df = df, g_gl.saf = saf, g_gl.daf = daf;
        if (again || e != g_gl.eq || ea != g_gl.eqa) glBlendEquationSeparate(e, ea), g_gl.eq = e, g_gl.eqa = ea;
        if (again || memcmp(g_want.bcolor, g_gl.bcolor, 16)) {
            glBlendColor(g_want.bcolor[0], g_want.bcolor[1], g_want.bcolor[2], g_want.bcolor[3]);
            memcpy(g_gl.bcolor, g_want.bcolor, 16);
        }
    } else if (all || g_gl.blend) glDisable(GL_BLEND);
    g_gl.blend = d->blend != 0;
    each_target(d, all);
    /* Clockwise on the guest's screen is counter-clockwise on this one, drawn
     * upside down: GL's front faces are the ones the guest calls clockwise. */
    int cull = d->cull == GFX_CULL_CW || d->cull == GFX_CULL_CCW;
    if (cull) {
        GLenum face = d->cull == GFX_CULL_CCW ? GL_BACK : GL_FRONT;
        if (all || !g_gl.cull) glEnable(GL_CULL_FACE);
        if (all || !g_gl.cull || face != g_gl.face) glCullFace(face), g_gl.face = face;
    } else if (all || g_gl.cull) glDisable(GL_CULL_FACE);
    g_gl.cull = cull;
    int mask = d->write_mask[0] & 15;          /* one mask for all targets (OpenGL ES 3.0), unless each_target told each */
    if (!g_gl.each && (all || mask != g_gl.mask))
        glColorMask((mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0, (mask & 8) != 0), g_gl.mask = mask;
    /* depth bias (GL's factor is the slope's, its units the steps), clamping, edges */
    int poff = d->depth_bias != 0.0f || d->depth_bias_slope != 0.0f;
    if (poff) {
        if (all || !g_gl.poff) glEnable(GL_POLYGON_OFFSET_FILL);
        if (all || !g_gl.poff || d->depth_bias != g_gl.punits || d->depth_bias_slope != g_gl.pfactor || d->depth_bias_clamp != g_gl.pclamp) {
            if (p_glPolygonOffsetClampEXT) p_glPolygonOffsetClampEXT(d->depth_bias_slope, d->depth_bias, d->depth_bias_clamp);
            else glPolygonOffset(d->depth_bias_slope, d->depth_bias);
            g_gl.punits = d->depth_bias, g_gl.pfactor = d->depth_bias_slope, g_gl.pclamp = d->depth_bias_clamp;
        }
    } else if (all || g_gl.poff) glDisable(GL_POLYGON_OFFSET_FILL);
    g_gl.poff = poff;
    int dclamp = d->depth_clamp && g_have_depth_clamp;
    if (g_have_depth_clamp && (all || dclamp != g_gl.dclamp)) {
        if (dclamp) glEnable(GL_DEPTH_CLAMP_EXT_);
        else glDisable(GL_DEPTH_CLAMP_EXT_);
    }
    g_gl.dclamp = dclamp;
    int wire = d->fill == 1 && p_glPolygonModeNV;
    if (p_glPolygonModeNV && (all || wire != g_gl.wire)) p_glPolygonModeNV(GL_FRONT_AND_BACK, wire ? GL_LINE_NV_ : GL_FILL_NV_);
    g_gl.wire = wire;
    g_gl.known = 1;
}

/* A texture's sampling, as GL keeps it with the texture: told only what
 * changed, on its unit (which must be the active one when it is told). */
static void samp_unknown(tex_t *t) {          /* a new GL texture: its sampling GL's defaults, or unknown */
    t->samp.min = t->samp.mag = t->samp.u = t->samp.v = t->samp.w = -1, t->samp.aniso = 1;
    t->samp.border = 0, t->samp.lmin = -1000.0f, t->samp.lmax = 1000.0f;
}
static void apply_sampler(int unit, tex_t *t, const gfx_sampler *s) {
    GLenum tg = t->target;
    float lmin = s->lod_limits ? s->min_lod : -1000.0f, lmax = s->lod_limits ? s->max_lod : 1000.0f;   /* (GL's own: all) */
    int border = s->border < 3 ? s->border : 0;
    if ((t->samp.lmin != lmin || t->samp.lmax != lmax) && g_active_unit != unit) glActiveTexture(GL_TEXTURE0 + (GLenum)unit), g_active_unit = unit;
    if (t->samp.lmin != lmin) glTexParameterf(tg, GL_TEXTURE_MIN_LOD, lmin), t->samp.lmin = lmin;
    if (t->samp.lmax != lmax) glTexParameterf(tg, GL_TEXTURE_MAX_LOD, lmax), t->samp.lmax = lmax;
    if (g_have_border && t->samp.border != border && (s->u == GFX_WRAP_BORDER || s->v == GFX_WRAP_BORDER || s->w == GFX_WRAP_BORDER)) {
        static const float col[3][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 1 }, { 1, 1, 1, 1 } };
        if (g_active_unit != unit) glActiveTexture(GL_TEXTURE0 + (GLenum)unit), g_active_unit = unit;
        glTexParameterfv(tg, GL_TEXTURE_BORDER_COLOR_, col[border]), t->samp.border = border;
    }
    int mips = t->levels > 1 && s->mip != GFX_MIP_NONE;
    int lin = s->min == GFX_FILTER_LINEAR;
    int min = !mips ? (lin ? GL_LINEAR : GL_NEAREST)
            : s->mip == GFX_MIP_LINEAR ? (lin ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR)
            : (lin ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
    int mag = s->mag == GFX_FILTER_LINEAR ? GL_LINEAR : GL_NEAREST;
    const int wrap[] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, g_have_border ? GL_CLAMP_TO_BORDER_ : GL_CLAMP_TO_EDGE };
    int u = wrap[s->u & 3], v = wrap[s->v & 3], w = wrap[s->w & 3];
    int aniso = s->aniso > 1 ? s->aniso : 1, cmp = s->compare;
    if (((t->samp.cmp != cmp && gfx_format_is_depth(t->fmt)) || t->samp.min != min || t->samp.mag != mag || t->samp.u != u ||
         t->samp.v != v || (t->type != GFX_TEX_2D && t->samp.w != w) || (g_have_aniso && t->samp.aniso != aniso)) && g_active_unit != unit)
        glActiveTexture(GL_TEXTURE0 + (GLenum)unit), g_active_unit = unit;
    if (t->samp.min != min) glTexParameteri(tg, GL_TEXTURE_MIN_FILTER, min), t->samp.min = min;
    if (t->samp.mag != mag) glTexParameteri(tg, GL_TEXTURE_MAG_FILTER, mag), t->samp.mag = mag;
    if (t->samp.u != u) glTexParameteri(tg, GL_TEXTURE_WRAP_S, u), t->samp.u = u;
    if (t->samp.v != v) glTexParameteri(tg, GL_TEXTURE_WRAP_T, v), t->samp.v = v;
    if (t->type != GFX_TEX_2D && t->samp.w != w) glTexParameteri(tg, GL_TEXTURE_WRAP_R, w), t->samp.w = w;
    if (g_have_aniso && t->samp.aniso != aniso) glTexParameterf(tg, GL_TEXTURE_MAX_ANISOTROPY_EXT, (float)aniso), t->samp.aniso = aniso;
    if (gfx_format_is_depth(t->fmt) && t->samp.cmp != cmp) {       /* a shadow map: compared, and filtered as such */
        glTexParameteri(tg, GL_TEXTURE_COMPARE_MODE, cmp ? GL_COMPARE_REF_TO_TEXTURE : GL_NONE);
        if (cmp) glTexParameteri(tg, GL_TEXTURE_COMPARE_FUNC, GL_NEVER + (GLenum)(cmp - 1));
        t->samp.cmp = cmp;
    }
}

static void set_array(unsigned loc, const gfx_attrib *a, int stride, size_t base) {
    static const struct { int n; GLenum type; int norm; } t[GFX_VF_COUNT] = {
        { 1, GL_FLOAT, 0 }, { 2, GL_FLOAT, 0 }, { 3, GL_FLOAT, 0 }, { 4, GL_FLOAT, 0 }, { 4, GL_UNSIGNED_BYTE, 1 },
        { 4, GL_UNSIGNED_BYTE, 0 }, { 2, GL_SHORT, 0 }, { 4, GL_SHORT, 0 }, { 2, GL_SHORT, 1 },
        { 4, GL_SHORT, 1 }, { 2, GL_UNSIGNED_SHORT, 1 }, { 4, GL_UNSIGNED_SHORT, 1 },
        { 2, GL_HALF_FLOAT, 0 }, { 4, GL_HALF_FLOAT, 0 }, { 4, GL_BYTE, 1 }, { 2, GL_UNSIGNED_BYTE, 1 },
        { 4, GL_UNSIGNED_INT_2_10_10_10_REV, 1 },
        { 1, GL_UNSIGNED_INT, 0 }, { 2, GL_UNSIGNED_INT, 0 }, { 3, GL_UNSIGNED_INT, 0 }, { 4, GL_UNSIGNED_INT, 0 },
        { 1, GL_INT, 0 }, { 2, GL_INT, 0 }, { 3, GL_INT, 0 }, { 4, GL_INT, 0 },
        { 4, GL_UNSIGNED_BYTE, 0 }, { 4, GL_BYTE, 0 }, { 2, GL_UNSIGNED_SHORT, 0 }, { 4, GL_UNSIGNED_SHORT, 0 },
        { 2, GL_SHORT, 0 }, { 4, GL_SHORT, 0 },
    };
    if (a->format >= GFX_VF_COUNT) return;
    const void *at = (const void *)(base + (size_t)a->offset);
    if (gfx_vertex_format_integer(a->format)) glVertexAttribIPointer(loc, t[a->format].n, t[a->format].type, stride, at);
    else glVertexAttribPointer(loc, t[a->format].n, t[a->format].type, (GLboolean)t[a->format].norm, stride, at);
}
static void enable_arrays(unsigned want) {
    if (want == g_enabled) return;
    for (unsigned i = 0; i < 16; i++) {
        unsigned bit = 1u << i;
        if ((want & bit) && !(g_enabled & bit)) glEnableVertexAttribArray(i);
        else if (!(want & bit) && (g_enabled & bit)) { glDisableVertexAttribArray(i); glVertexAttrib4f(i, 0.0f, 0.0f, 0.0f, 1.0f); }
    }
    g_enabled = want;
}

/* ---- Direct3D 10/11's resource model ---- */
static gfx_buffer gl_buffer_create_use(unsigned use, size_t size, const void *data) {
    gfx_buffer h = gl_buffer_create(use & GFX_BUFUSE_INDEX ? GFX_BUF_INDEX : GFX_BUF_VERTEX, size, data);
    buf_t *b = B(h);
    /* bound where it is wanted at the time; its own target only says where it is filled from */
    if (b && !(use & (GFX_BUFUSE_VERTEX | GFX_BUFUSE_INDEX))) b->target = use & GFX_BUFUSE_STORAGE ? GL_SHADER_STORAGE_BUFFER : GL_UNIFORM_BUFFER;
    return h;
}
#define MAX_LAYOUTS 256
static gfx_layout_desc *g_layouts[MAX_LAYOUTS];
static int g_nlayouts;
static gfx_layout gl_layout_create(const gfx_layout_desc *d) {
    size_t n = offsetof(gfx_layout_desc, r) + (size_t)d->n * sizeof d->r[0];
    for (int i = 0; i < g_nlayouts; i++) if (!memcmp(g_layouts[i], d, n)) return (gfx_layout)(i + 1);
    if (g_nlayouts >= MAX_LAYOUTS || d->n > GFX_MAX_RESOURCES) return 0;
    gfx_layout_desc *c = malloc(sizeof *c);
    if (!c) return 0;
    memcpy(c, d, n);
    g_layouts[g_nlayouts] = c;
    return (gfx_layout)++g_nlayouts;
}
/* A view: a texture from a level, so many levels (GL's base and max level,
 * set when it is bound), or where it is another format or type a texture
 * view of its own (OES/EXT_texture_view: a texture whose storage is the
 * first's); for a target, its level and layer. */
typedef struct { int used; gfx_texture t, vt; int first, levels, part; } view_t;
#define MAX_VIEWS 8192
static view_t g_views[MAX_VIEWS];
static int g_nviews;
static gfx_view gl_view_create(const gfx_view_desc *d) {
    if (d->type == GFX_VIEW_BUFFER) {          /* a buffer's texels: a buffer texture of its own */
        buf_t *b = B(d->buffer);
        if (!b || !d->fmt || !p_glTexBufferRange || !g_glfmt[d->fmt].inner || !enter()) return 0;
        int i = new_slot(g_views, sizeof g_views[0], &g_nviews, MAX_VIEWS), j = new_slot(g_tex, sizeof g_tex[0], &g_ntex, MAX_TEX);
        if (i < 0 || j < 0) return 0;
        tex_t *w = &g_tex[j];
        memset(w, 0, sizeof *w);
        w->used = 1, w->kind = 5, w->target = GL_TEXTURE_BUFFER, w->fmt = d->fmt, w->levels = 1, w->layers = 1, w->defined = ~0u;
        samp_unknown(w);
        size_t size = d->size ? d->size : (d->offset < b->size ? b->size - d->offset : 0);
        glGenTextures(1, &w->name);
        bind_tex_as(0, 5, w->name);
        p_glTexBufferRange(GL_TEXTURE_BUFFER, g_glfmt[d->fmt].inner, b->name, (GLintptr)d->offset, (GLsizeiptr)size);
        memset(&g_views[i], 0, sizeof g_views[i]);
        g_views[i].used = 1, g_views[i].vt = (gfx_texture)(j + 1);
        return (gfx_view)(i + 1);
    }
    tex_t *t = T(d->texture);
    if (!t || !enter()) return 0;
    int i = new_slot(g_views, sizeof g_views[0], &g_nviews, MAX_VIEWS);
    if (i < 0) return 0;
    view_t *v = &g_views[i];
    memset(v, 0, sizeof *v);
    v->used = 1, v->t = d->texture, v->first = d->first_level, v->levels = d->levels;
    v->part = (d->first_level & 255) | (d->first_layer << 8);
    static const int kind_of[5] = { 0, 3, 1, 4, 2 };            /* GFX_VIEW_*: GL's kind */
    int kind = kind_of[d->type >= 0 && d->type < 5 ? d->type : 0];
    int other = (d->fmt && d->fmt != t->fmt) || kind != t->kind;
    if (other && p_glTextureView && t->defined == ~0u && !t->rb) {
        int j = new_slot(g_tex, sizeof g_tex[0], &g_ntex, MAX_TEX);
        if (j >= 0) {
            tex_t *w = &g_tex[j];
            *w = *t;
            w->of = d->texture, w->kind = kind, w->target = g_gl_target[kind], w->fmt = d->fmt ? d->fmt : t->fmt;
            samp_unknown(w), w->samp.cmp = -1;
            int nl = d->levels > 0 ? d->levels : t->levels - d->first_level;
            int ly = d->layers > 0 ? d->layers : t->layers - d->first_layer;
            if (kind == 0 || kind == 2) ly = 1;
            if (kind == 1) ly = 6;
            glGenTextures(1, &w->name);
            p_glTextureView(w->name, w->target, t->name, g_glfmt[w->fmt].inner, (GLuint)d->first_level, (GLuint)nl,
                            (GLuint)d->first_layer, (GLuint)ly);
            v->vt = (gfx_texture)(j + 1), v->first = 0, v->levels = 0;
        }
    } else if (other) {
        static int said;
        if (!said++) fprintf(stderr, "[gles] a view of another format or type, without texture views: the texture as it is\n");
    }
    return (gfx_view)(i + 1);
}
static void gl_view_destroy(gfx_view h) {
    view_t *v = SLOT(g_views, g_nviews, h);
    if (!v) return;
    tex_t *w = T(v->vt);
    if (w) retire(w->name, 0, 0, 0, 0, 0), memset(w, 0, sizeof *w);
    memset(v, 0, sizeof *v);
}
static void gl_set_target_views(const gfx_view *color, int n, gfx_view depth) {
    if (n < 0) n = 0;
    if (n > GFX_MAX_TARGETS) n = GFX_MAX_TARGETS;
    memset(g_want.color, 0, sizeof g_want.color), memset(g_want.part, 0, sizeof g_want.part);
    for (int i = 0; i < n; i++) {
        view_t *v = SLOT(g_views, g_nviews, color[i]);
        if (v) g_want.color[i] = v->t, g_want.part[i] = v->part;
    }
    view_t *z = SLOT(g_views, g_nviews, depth);
    g_want.ncolor = n, g_want.depth = z ? z->t : 0, g_want.part[GFX_MAX_TARGETS] = z ? z->part : 0;
}
static void gl_buffer_copy(gfx_buffer fh, size_t fo, gfx_buffer th, size_t to, size_t size) {
    buf_t *f = B(fh), *t = B(th);
    if (!f || !t || f == t || !size || (t->size && to + size > t->size) || !enter()) return;
    glBindBuffer(GL_COPY_READ_BUFFER, f->name), glBindBuffer(GL_COPY_WRITE_BUFFER, t->name);
    glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, (GLintptr)fo, (GLintptr)to, (GLsizeiptr)size);
}
static void gl_generate_mips(gfx_texture h) {
    tex_t *t = T(h);
    if (!t || t->rb || t->levels < 2 || gfx_format_compressed(t->fmt) || gfx_format_is_depth(t->fmt) || gfx_format_integer(t->fmt) ||
        !enter())
        return;
    bind_tex_as(0, t->kind, t->name);
    if (g_active_unit != 0) glActiveTexture(GL_TEXTURE0), g_active_unit = 0;
    if (t->vbase != 0 || t->vtop != t->levels - 1) {          /* every level, not a view's */
        glTexParameteri(t->target, GL_TEXTURE_BASE_LEVEL, 0), glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, t->levels - 1);
        t->vbase = 0, t->vtop = t->levels - 1;
    }
    glGenerateMipmap(t->target);
}
/* Read back through a framebuffer of the level and layer: the formats GL reads as they are kept. */
static int gl_texture_read_raw(gfx_texture h, int level, int layer, int x, int y, int w, int hh, void *out, int row_bytes) {
    tex_t *t = T(h);
    if (!t || t->rb || gfx_format_compressed(t->fmt) || gfx_format_is_depth(t->fmt) || !g_glfmt[t->fmt].fmt || !enter()) return -1;
    int block, bytes = gfx_format_bytes(t->fmt, &block);
    int part[GFX_MAX_TARGETS + 1] = { (level & 255) | (layer << 8) };
    bind_fbo(fbo_parts(&h, 1, 0, part));
    while (glGetError() != GL_NO_ERROR) {}
    glPixelStorei(GL_PACK_ROW_LENGTH, bytes ? row_bytes / bytes : 0);
    glReadPixels(x, y, w, hh, g_glfmt[t->fmt].fmt, g_glfmt[t->fmt].type, out);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    return glGetError() == GL_NO_ERROR ? 0 : -1;
}
static int gl_buffer_read(gfx_buffer h, size_t off, size_t size, void *out) {
    buf_t *b = B(h);
    if (!b || !size || (b->size && off + size > b->size) || !enter()) return -1;
    glBindBuffer(GL_COPY_READ_BUFFER, b->name);
    void *p = glMapBufferRange(GL_COPY_READ_BUFFER, (GLintptr)off, (GLsizeiptr)size, GL_MAP_READ_BIT);
    if (!p) return -1;
    memcpy(out, p, size);
    glUnmapBuffer(GL_COPY_READ_BUFFER);
    return 0;
}
/* A view's levels and layers cleared through a framebuffer of each, as its format is cleared (float, int, uint). */
static void gl_clear_image(gfx_view h, const uint32_t bits[4]) {
    view_t *v = SLOT(g_views, g_nviews, h);
    tex_t *t = v ? T(v->vt ? v->vt : v->t) : NULL;
    if (!t || t->rb || t->kind == 5 || gfx_format_is_depth(t->fmt) || !enter()) return;
    int first = v->vt ? 0 : v->first, levels = v->vt ? 1 : (v->levels ? v->levels : t->levels - first);
    int layers = t->kind == 2 ? 1 : t->layers, base = v->part >> 8;
    if (v->vt) base = 0;
    glDisable(GL_SCISSOR_TEST), glColorMask(1, 1, 1, 1);     /* (a clear of every texel, every channel) */
    for (int l = first; l < first + levels && l < t->levels; l++)
        for (int a = 0; a < layers; a++) {
            gfx_texture th = v->vt ? v->vt : v->t;
            int part[GFX_MAX_TARGETS + 1] = { (l & 255) | ((base + a) << 8) };
            bind_fbo(fbo_parts(&th, 1, 0, part));
            int kind = gfx_format_integer(t->fmt);
            if (kind == 2) glClearBufferuiv(GL_COLOR, 0, bits);
            else if (kind == 1) glClearBufferiv(GL_COLOR, 0, (const GLint *)(const void *)bits);
            else glClearBufferfv(GL_COLOR, 0, (const GLfloat *)(const void *)bits);
        }
    state_forget();
}
static void gl_fill_buffer(gfx_buffer h, size_t off, size_t size, uint32_t word) {
    buf_t *b = B(h);
    if (!b || !size || (b->size && off + size > b->size) || !enter()) return;
    uint32_t *w = malloc(size + 4);
    if (!w) return;
    for (size_t i = 0; i < (size + 3) / 4; i++) w[i] = word;
    glBindBuffer(GL_COPY_WRITE_BUFFER, b->name);
    glBufferSubData(GL_COPY_WRITE_BUFFER, (GLintptr)off, (GLsizeiptr)size, w);
    free(w);
}
static void gl_texture_copy(gfx_texture fh, int level, int layer, int x, int y, gfx_texture th, int tlevel, int tlayer,
                            int tx, int ty, int w, int h) {
    tex_t *from = T(fh), *to = T(th);
    if (!from || !to || !enter()) return;
    if (!p_glCopyImageSubData) {
        static int said;
        if (!said++) fprintf(stderr, "[gles] not done: copies between textures without glCopyImageSubData (OpenGL ES 3.2)\n");
        return;
    }
    /* a cube's face and an array's layer are its z here, as for a volume's slice */
    p_glCopyImageSubData(from->name, from->rb ? GL_RENDERBUFFER : from->target, level, x, y, layer,
                         to->name, to->rb ? GL_RENDERBUFFER : to->target, tlevel, tx, ty, tlayer, w, h, 1);
}
#define BINDINGS 192
static struct { gfx_buffer b; size_t off, size; gfx_view v; gfx_sampler s; } g_bind[GFX_RES_KINDS][BINDINGS];
static void gl_bind_uniform(int i, gfx_buffer b, size_t off, size_t size) {
    if (i >= 0 && i < BINDINGS) g_bind[GFX_RES_UNIFORM][i].b = b, g_bind[GFX_RES_UNIFORM][i].off = off, g_bind[GFX_RES_UNIFORM][i].size = size;
}
static void gl_bind_storage(int i, gfx_buffer b, size_t off, size_t size) {
    if (i >= 0 && i < BINDINGS) g_bind[GFX_RES_STORAGE][i].b = b, g_bind[GFX_RES_STORAGE][i].off = off, g_bind[GFX_RES_STORAGE][i].size = size;
}
static void gl_bind_sampled(int i, gfx_view v, const gfx_sampler *s) {
    if (i < 0 || i >= BINDINGS) return;
    g_bind[GFX_RES_SAMPLED][i].v = v;
    if (s) g_bind[GFX_RES_SAMPLED][i].s = *s;
}
static void gl_bind_image(int i, gfx_view v) { if (i >= 0 && i < BINDINGS) g_bind[GFX_RES_IMAGE][i].v = v; }
/* Everything a layout names, at its bindings: a texture on the unit of its number. */
static void bind_resources(gfx_layout l) {
    if (!l || l > (gfx_layout)g_nlayouts) return;
    const gfx_layout_desc *d = g_layouts[l - 1];
    for (int i = 0; i < d->n; i++) {
        const gfx_resource *r = &d->r[i];
        int k = r->kind, n = r->binding;
        if (n >= BINDINGS || k <= 0 || k >= GFX_RES_KINDS) continue;
        if (k == GFX_RES_UNIFORM || k == GFX_RES_STORAGE) {
            buf_t *b = B(g_bind[k][n].b);
            GLenum tg = k == GFX_RES_UNIFORM ? GL_UNIFORM_BUFFER : GL_SHADER_STORAGE_BUFFER;
            if (b && g_bind[k][n].size) glBindBufferRange(tg, (GLuint)n, b->name, (GLintptr)g_bind[k][n].off, (GLsizeiptr)g_bind[k][n].size);
            else glBindBufferBase(tg, (GLuint)n, 0);
            continue;
        }
        view_t *v = SLOT(g_views, g_nviews, g_bind[k][n].v);
        tex_t *t = v ? T(v->vt ? v->vt : v->t) : NULL;
        if (k == GFX_RES_IMAGE) {
            if (t && p_glBindImageTexture) {
                gfx_format f = t->fmt;
                p_glBindImageTexture((GLuint)n, t->name, v->first, GL_TRUE, 0, GL_READ_WRITE,
                                     g_glfmt[f].inner ? g_glfmt[f].inner : GL_RGBA8);
            }
            continue;
        }
        if (n >= UNITS) continue;
        for (int kind = 0; kind < KINDS; kind++) bind_tex_as(n, kind, t && t->kind == kind ? t->name : 0);
        if (!t || t->kind == 5) continue;      /* (a buffer's texels have no sampling of their own) */
        apply_sampler(n, t, &g_bind[k][n].s);
        /* the view's levels, told on its unit, and again when another view of it wants others */
        int base = v->first < t->levels ? v->first : 0, top = v->levels ? base + v->levels - 1 : t->levels - 1;
        if (t->vbase != base || t->vtop != top) {
            if (g_active_unit != n) glActiveTexture(GL_TEXTURE0 + (GLenum)n), g_active_unit = n;
            glTexParameteri(t->target, GL_TEXTURE_BASE_LEVEL, base), glTexParameteri(t->target, GL_TEXTURE_MAX_LEVEL, top);
            t->vbase = base, t->vtop = top;
        }
    }
}
static gfx_pipeline gl_compute_create(gfx_shader cs, gfx_layout layout) {
    shd_t *s = SLOT(g_shd, g_nshd, cs);
    if (!s || !enter()) return 0;
    int pr = program_for(s->name, 0, 0);
    if (pr < 0) return 0;
    int i = new_slot(g_pipe, sizeof g_pipe[0], &g_npipe, MAX_PIPE);
    if (i < 0) return 0;
    memset(&g_pipe[i], 0, sizeof g_pipe[i]);
    g_pipe[i].used = 1, g_pipe[i].prog = pr, g_pipe[i].d.vs = cs, g_pipe[i].d.layout = layout;
    return (gfx_pipeline)(i + 1);
}
static void gl_dispatch(gfx_pipeline h, uint32_t x, uint32_t y, uint32_t z) {
    pipe_t *p = SLOT(g_pipe, g_npipe, h);
    if (!p || !p_glDispatchCompute || !enter()) return;
    bind_resources(p->d.layout);
    GLuint id = g_prog[p->prog].id;
    if (g_cur_prog != id) glUseProgram(id), g_cur_prog = id;
    p_glDispatchCompute(x, y, z);
    if (p_glMemoryBarrier) p_glMemoryBarrier(GL_ALL_BARRIER_BITS);      /* what it wrote, seen by all that follows */
}

static void gl_draw(const gfx_draw_desc *dd) {
    static const GLenum mode[] = { GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_STRIP, GL_TRIANGLE_FAN };
    pipe_t *p = g_want.pipe ? &g_pipe[g_want.pipe - 1] : NULL;
    if (!p || !p->used || dd->prim > GFX_PRIM_TRIANGLE_FAN || !enter()) return;
    for (int s = 0; s < GFX_MAX_STREAMS; s++) if ((p->streams >> s & 1) && !B(dd->vb[s])) return;
    prog_t *pr = &g_prog[p->prog];
    if (p->d.layout) bind_resources(p->d.layout);
    /* textures first: binding one may disturb nothing else, but a target
     * made for it does (target_storage) */
    for (int u = 0; !p->d.layout && u < GFX_TEX_SLOTS; u++) {
        /* Every kind on every unit: the texture where the draw has one, else
         * none, which reads as black (not a texture left there by a draw
         * before, which a shader's other samplers would see). */
        tex_t *t = g_want.tex[u].t ? T(g_want.tex[u].t) : NULL;
        for (int k = 0; k < KINDS; k++) bind_tex_as(u, k, t && t->kind == k ? t->name : 0);
        if (t) apply_sampler(u, t, &g_want.tex[u].s);
    }
    apply_state(p);
    if (g_cur_prog != pr->id) glUseProgram(pr->id), g_cur_prog = pr->id;
    for (int st = 0; st < GFX_CONST_STAGES; st++)
        if (pr->loc[st] >= 0 && g_want.nconsts[st] && pr->sent[st] != g_want.version[st] + 1) {
            glUniform4fv(pr->loc[st], g_want.nconsts[st], &g_want.consts[st][0][0]);
            pr->sent[st] = g_want.version[st] + 1;
        }
    /* Vertices: each stream's arrays stay pointed where its element 0 is (a
     * front end streaming one buffer keeps that at the buffer's start and
     * says which vertex is its first), so that draw after draw from the same
     * buffers says nothing of arrays. */
    int same = g_arr_sig == p->sig;
    for (int s = 0; same && s < GFX_MAX_STREAMS; s++)
        if (p->streams >> s & 1) same = g_arr[s].buf == B(dd->vb[s])->name && g_arr[s].base == dd->vb_offset[s];
    if (!same) {
        for (int s = 0; s < GFX_MAX_STREAMS; s++) {
            if (!(p->streams >> s & 1)) continue;
            buf_t *vb = B(dd->vb[s]);
            bind_buffer(vb);
            for (int a = 0; a < p->d.nattribs; a++)
                if (p->d.attrib[a].stream == s) set_array(p->d.attrib[a].location, &p->d.attrib[a], p->d.stride[s], dd->vb_offset[s]);
            g_arr[s].buf = vb->name, g_arr[s].base = dd->vb_offset[s];
        }
        for (int a = 0; a < p->d.nattribs; a++) {
            unsigned loc = p->d.attrib[a].location, inst = p->d.per_instance >> (p->d.attrib[a].stream & 15) & 1;
            if ((g_divisor >> loc & 1) != inst) glVertexAttribDivisor(loc, inst), g_divisor ^= 1u << loc;
        }
        g_arr_sig = p->sig;
    }
    enable_arrays(p->want);
    GLsizei inst = dd->instances > 1 ? dd->instances : 1;
    if (!dd->index_size) {
        if (inst > 1) glDrawArraysInstanced(mode[dd->prim], dd->first, dd->count, inst);
        else glDrawArrays(mode[dd->prim], dd->first, dd->count);
    } else {
        buf_t *ib = B(dd->ib);
        if (!ib) return;
        bind_buffer(ib);
        GLenum type = dd->index_size == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT;
        const void *at = (const void *)(uintptr_t)dd->ib_offset;
        if (inst > 1) glDrawElementsInstanced(mode[dd->prim], dd->count, type, at, inst);
        else glDrawElements(mode[dd->prim], dd->count, type, at);
    }
}

static void gl_clear(unsigned flags, const float rgba[4], float z, unsigned stencil, int x, int y, int w, int h) {
    if (!enter()) return;
    GLbitfield bits = 0;
    bind_fbo(fbo_parts(g_want.color, g_want.ncolor, g_want.depth, g_want.part));
    glEnable(GL_SCISSOR_TEST);                 /* Direct3D clears the viewport, GL the whole buffer */
    glScissor(x, y, w, h);
    if (flags & GFX_CLEAR_COLOR) { glColorMask(1, 1, 1, 1); glClearColor(rgba[0], rgba[1], rgba[2], rgba[3]); bits |= GL_COLOR_BUFFER_BIT; }
    if ((flags & GFX_CLEAR_DEPTH) && g_want.depth) { glDepthMask(1); glClearDepthf(z); bits |= GL_DEPTH_BUFFER_BIT; }
    tex_t *zt = T(g_want.depth);
    if ((flags & GFX_CLEAR_STENCIL) && zt && gfx_format_has_stencil(zt->fmt)) { glStencilMask(~0u); glClearStencil((GLint)stencil); bits |= GL_STENCIL_BUFFER_BIT; }
    if (bits) glClear(bits);
    state_forget();
}

/* A copy between targets is a framebuffer blit. From a texture that was only
 * ever filled from memory it is a textured rectangle instead: a copy between
 * framebuffers from such a texture came out black under one Switch emulator. */
static void quad_blit(tex_t *from, const int *fr, const int *tr, int tw, int th, int linear) {
    static GLuint program;
    static GLint u_rect, u_src;
    if (!program) {
        static const char *vsrc =
            "#version 300 es\nprecision highp float;\nuniform vec4 u_rect;\nuniform vec4 u_src;\nout vec2 v_uv;\nvoid main() {\n"
            "  vec2 k = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
            "  v_uv = u_src.xy + k * u_src.zw;\n"
            "  gl_Position = vec4((u_rect.xy + k * u_rect.zw) * 2.0 - 1.0, 0.0, 1.0);\n}\n";
        static const char *fsrc =
            "#version 300 es\nprecision mediump float;\nuniform sampler2D u_t0;\nin vec2 v_uv;\nout vec4 o_color;\n"
            "void main() { o_color = vec4(texture(u_t0, v_uv).rgb, 1.0); }\n";
        gfx_shader v = gl_shader_create(GFX_STAGE_VERTEX, vsrc), f = gl_shader_create(GFX_STAGE_FRAGMENT, fsrc);
        int pr = v && f ? program_for(g_shd[v - 1].name, 0, g_shd[f - 1].name) : -1;
        if (pr < 0) return;
        program = g_prog[pr].id;
        u_rect = glGetUniformLocation(program, "u_rect");
        u_src = glGetUniformLocation(program, "u_src");
    }
    glViewport(0, 0, tw, th);
    glDisable(GL_SCISSOR_TEST), glDisable(GL_DEPTH_TEST), glDisable(GL_BLEND), glDisable(GL_CULL_FACE);
    glColorMask(1, 1, 1, 1);
    state_forget();
    glUseProgram(program), g_cur_prog = program;
    bind_tex(0, from->name);
    gfx_sampler s = { linear ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST, linear ? GFX_FILTER_LINEAR : GFX_FILTER_NEAREST,
                      GFX_MIP_NONE, GFX_WRAP_CLAMP, GFX_WRAP_CLAMP, 1 };
    apply_sampler(0, from, &s);
    /* rows are stored top first on both sides: no turning over */
    glUniform4f(u_rect, (float)tr[0] / (float)tw, (float)tr[1] / (float)th, (float)(tr[2] - tr[0]) / (float)tw, (float)(tr[3] - tr[1]) / (float)th);
    glUniform4f(u_src, (float)fr[0] / (float)from->w, (float)fr[1] / (float)from->h,
                (float)(fr[2] - fr[0]) / (float)from->w, (float)(fr[3] - fr[1]) / (float)from->h);
    enable_arrays(0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}
static void gl_blit(gfx_texture fh, const int *fr, gfx_texture th, const int *tr, int linear) {
    tex_t *from = T(fh), *to = T(th);
    if (!from || !to || !enter() || from->type != GFX_TEX_2D || to->type != GFX_TEX_2D) return;
    if (!(from->use & GFX_USE_TARGET) || from->fmt != to->fmt) {
        bind_fbo(fbo_for(&th, 1, 0));
        quad_blit(from, fr, tr, to->w, to->h, linear);
        return;
    }
    GLuint a = fbo_for(&fh, 1, 0), b = fbo_for(&th, 1, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, a);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, b);
    g_cur_fbo = ~0u;
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glBlitFramebuffer(fr[0], fr[1], fr[2], fr[3], tr[0], tr[1], tr[2], tr[3], GL_COLOR_BUFFER_BIT, linear ? GL_LINEAR : GL_NEAREST);
    state_forget();
}

static void gl_present(gfx_texture h, int w, int hgt, int vsync) {
    if (!enter()) return;
    state_forget();
    {
        static int said;
        GLenum e = glGetError();               /* nothing here asks GL for what it may refuse: one of these is a fault */
        if (e != GL_NO_ERROR && said < 24) said++, fprintf(stderr, "[gles] GL error 0x%04X\n", (unsigned)e);
    }
    if (!g_win) { glFlush(); return; }
    int ww, wh;
    SDL_GL_GetDrawableSize(g_win, &ww, &wh);
    int pw = ww, ph = w ? ww * hgt / w : wh;   /* as large as fits, its shape kept */
    if (ph > wh) ph = wh, pw = hgt ? wh * w / hgt : ww;
    int x = (ww - pw) / 2, y = (wh - ph) / 2;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo_for(&h, 1, 0));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    g_cur_fbo = ~0u;
    glDisable(GL_SCISSOR_TEST);
    glColorMask(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBlitFramebuffer(0, 0, w, hgt, x, y + ph, x + pw, y, GL_COLOR_BUFFER_BIT, GL_LINEAR);   /* turned the right way up */
    if (vsync != g_swap_interval) SDL_GL_SetSwapInterval(vsync), g_swap_interval = vsync;
    SDL_GL_SwapWindow(g_win);
}

static gfx_query gl_query_create(void) {
    int i = new_slot(g_qry, sizeof g_qry[0], &g_nqry, MAX_QRY);
    if (i < 0) return 0;
    memset(&g_qry[i], 0, sizeof g_qry[i]);
    g_qry[i].used = 1;
    return (gfx_query)(i + 1);
}
static void gl_query_end(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q || !q->counting || !enter()) return;
    glEndQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE);
    q->counting = 0, q->ended = 1;
    if (g_counting == h) g_counting = 0;
}
static void gl_query_begin(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q || !enter()) return;
    if (g_counting) gl_query_end(g_counting);  /* GL counts one at a time */
    if (!q->name) glGenQueries(1, &q->name);
    glBeginQuery(GL_ANY_SAMPLES_PASSED_CONSERVATIVE, q->name);
    q->counting = 1, q->ended = 0, g_counting = h;
}
static int gl_query_result(gfx_query h, uint64_t *samples, int flush) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    *samples = 0;
    if (!q || !q->ended || !enter()) return 1; /* never counted: nothing passed */
    GLuint ready = 0, r = 0;
    glGetQueryObjectuiv(q->name, GL_QUERY_RESULT_AVAILABLE, &ready);
    if (!ready && !flush) return 0;
    glGetQueryObjectuiv(q->name, GL_QUERY_RESULT, &r);     /* waits, when flushing */
    *samples = r != 0;
    return 1;
}
static void gl_query_destroy(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q) return;
    if (q->counting) gl_query_end(h);
    if (q->name) {
        if (g_nretired_q < 256) g_retired_q[g_nretired_q++] = q->name;
        else fprintf(stderr, "[gles] too many queries waiting to be deleted: one leaks\n");
    }
    memset(q, 0, sizeof *q);
}

const gfx_backend gfx_gles = {
    gl_open, gl_caps, gl_window, gl_drawable_size,
    gl_texture_create, gl_texture_upload, gl_texture_read, gl_texture_destroy,
    gl_buffer_create, gl_buffer_update, gl_buffer_destroy, gl_stream,
    gl_shader_create, gl_shader_destroy, gl_pipeline_create, gl_pipeline_destroy,
    gl_set_targets, gl_set_stencil_ref, gl_set_viewport, gl_set_scissor, gl_set_blend_color, gl_set_pipeline, gl_set_constants,
    gl_set_texture,
    gl_draw, gl_clear, gl_blit, gl_present,
    gl_query_create, gl_query_begin, gl_query_end, gl_query_result, gl_query_destroy,
    gl_leave, gl_last_error,
    gl_buffer_create_use, gl_layout_create, gl_view_create, gl_view_destroy, gl_bind_uniform, gl_bind_sampled, gl_bind_storage,
    gl_bind_image, gl_compute_create, gl_dispatch, gl_set_target_views, gl_texture_copy, gl_buffer_copy, gl_generate_mips,
    gl_texture_read_raw, gl_buffer_read, gl_clear_image, gl_fill_buffer,
};
#endif /* GFX_NO_GLES */
