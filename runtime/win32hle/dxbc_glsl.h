/*
 * dxbc_glsl.h - Direct3D 10/11 shaders (dxbc.h) as GLSL: 4.50 for Vulkan,
 * ES 3.20 for OpenGL ES.
 *
 * Registers carry bits: every register is a uvec4, a float instruction turns
 * its sources into floats and its result back into bits, so that moves and
 * integer instructions keep every pattern. Stages meet by semantic (one
 * table of locations for the whole run), not by register, since Direct3D
 * packs a semantic into a register differently in each stage. Each texture
 * a shader samples is a combined sampler per texture and sampler pair.
 *
 * Bindings (Vulkan: set 0; ES: each kind its own numbers): constant buffer
 * slot n at cb_base + n, the samplers in the order of pair[], typed UAVs
 * (images) at img_base + u, raw and structured buffers (UAVs and SRVs, as
 * storage buffers) at ssbo_base + their index in buf[].
 */
#ifndef DXBC_GLSL_H
#define DXBC_GLSL_H

#include "dxbc.h"

enum { DXBC_GLSL_VK450 = 1, DXBC_GLSL_ES320 };

typedef struct {
    int lang;                   /* DXBC_GLSL_* */
    int flip_y, z_minus1;       /* the last vertex stage's clip-space fix (gfx_caps) */
    int feeds_gs;               /* a vertex shader before a geometry shader: the position goes on as it is (location 31) */
    int cb_base, tex_base, img_base, ssbo_base;
    uint32_t in_bgra;           /* vertex inputs (a bit per register) fed bytes B, G, R, A: read through .zyxw */
} dxbc_glsl_opts;

#define DXBC_GLSL_MAX_PAIRS 32
#define DXBC_GLSL_MAX_BUFS 16
typedef struct {
    char *glsl;                 /* malloc'd */
    uint16_t cbs;               /* constant buffer slots used, a bit each */
    int npairs;
    struct {
        uint8_t t, s;           /* the texture (t#) and sampler (s#, 0xFF: none: a fetch) */
        uint8_t dim;            /* the resource's dimension (dxbc listing's numbering) */
        uint8_t cmp;            /* sampled with a comparison */
        uint8_t ret;            /* 0 float, 1 int, 2 uint */
    } pair[DXBC_GLSL_MAX_PAIRS];
    uint8_t uavs;               /* typed UAVs (images) used, a bit each */
    struct { uint8_t dim, ret; } uav[8];   /* each one's dimension (dxbc's numbering; 1 a buffer) and type (as pair[].ret) */
    int nbufs;
    struct { uint8_t uav, reg; uint32_t stride; } buf[DXBC_GLSL_MAX_BUFS];   /* storage buffers: u# or t#, 0 stride raw */
    uint32_t threads[3];        /* a compute shader's group */
    char why[160];              /* why it could not be translated */
} dxbc_glsl_out;

/* 0 if it was translated (out->glsl set). */
int dxbc_glsl(const dxbc_shader *s, const dxbc_glsl_opts *opts, dxbc_glsl_out *out);

/* The location a semantic has between stages (the same for every shader of the run), -1 if full. */
int dxbc_glsl_location(const char *semantic, uint32_t index);

#endif /* DXBC_GLSL_H */
