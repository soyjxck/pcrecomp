/*
 * d3d9_sm.h - Direct3D 9 shader bytecode (vertex and pixel shaders, shader
 * models 2.0 to 3.0, and vs_1_1) translated to GLSL statements.
 *
 * The module is pure: tokens in, malloc'd text and a description out. It
 * knows nothing of the guest or of a GPU. The text is the same for GLSL ES
 * 3.00 and GLSL 4.50: whoever wraps it (d3d9_draw.c) writes the head for its
 * dialect, declares what the description names, and maps the outputs.
 *
 * The names the text uses, which the wrapper must declare:
 *   inputs     vs: v0..v15 (vec4); ps_2: v0, v1 (colours), t0..t7 (texture
 *              coordinates); ps_3: v0..v9 (vec4, by their dcl), vPos (vec4:
 *              the pixel's x, y), vFace (float: +1 front, -1 back)
 *   outputs    vs_1/2: oPos, oD0, oD1, oT0..oT7, oFog, oPts (vec4; of oFog
 *              and oPts .x); vs_3: o0..o11 (vec4, by their dcl); ps: oC0..oC3
 *              (vec4), oDepth (float)
 *   constants  c[] (vec4), ci(n) (ivec4), cb(n) (bool): the device's, with the
 *              shader's own def/defi/defb in place (the description lists
 *              them), indexed as the shader indexes them
 *   samplers   s0..s15, of the type the description says; a 2D sampler's lookups
 *              are macros of the coordinate (vec4): TEX2D_sN(c), TEX2DP_sN(c)
 *              (projected), TEX2DB_sN(c) (bias in .w), TEX2DL_sN(c) (level in
 *              .w), TEX2DD_sN(c, dx, dy) (gradients), each a vec4: a texture
 *              lookup, or with a depth texture for hardware shadows a
 *              comparison with .z (the wrapper knows which); any other
 *              sampler's lookup is written SRGB_sN(lookup), a macro the
 *              wrapper defines as its argument or its value decoded from
 *              sRGB (D3DSAMP_SRGBTEXTURE)
 * The text declares its own temporaries (r#, a0, aL, p0) and subroutines.
 */
#ifndef D3D9_SM_H
#define D3D9_SM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { D3D9_SM_VERTEX = 0, D3D9_SM_PIXEL = 1 };
enum { D3D9_SM_TEX_NONE = 0, D3D9_SM_TEX_2D = 2, D3D9_SM_TEX_CUBE = 3, D3D9_SM_TEX_VOLUME = 4 };

typedef struct {
    int stage, major, minor;
    /* inputs: v0..v15 with their dcl (D3DDECLUSAGE and index); ps_2's t0..t7 */
    struct { uint8_t declared, usage, usage_index, centroid; } in[16];
    uint8_t texcoords;                 /* ps_2: t registers read, a bit each */
    uint8_t vpos, vface;               /* ps_3: read */
    /* outputs: vs_3's o0..o11 with their dcl; written, a bit each, for the rest */
    struct { uint8_t declared, usage, usage_index; } out[12];
    uint32_t outputs;                  /* vs_1/2: D3D9_SM_OUT_*; ps: oC0..oC3 bits 0-3, oDepth bit 4 */
    uint8_t sampler[16];               /* D3D9_SM_TEX_* of each sampler used */
    int consts;                        /* one more than the highest c read; 256 (vs) / 224 (ps) if any read is relative */
    uint16_t iconsts, bconsts;         /* i and b registers read, a bit each */
    int ndefs, nidefs, nbdefs;
    struct { int reg; float v[4]; } def[64];
    struct { int reg; int32_t v[4]; } idef[16];
    struct { int reg; int v; } bdef[16];
    int kills;                         /* texkill or a discard: the program discards */
    const char *why;                   /* when translation failed: what was not handled */
} d3d9_sm_info;

#define D3D9_SM_OUT_POS  0x0001u
#define D3D9_SM_OUT_D0   0x0002u
#define D3D9_SM_OUT_D1   0x0004u
#define D3D9_SM_OUT_FOG  0x0008u
#define D3D9_SM_OUT_PTS  0x0010u
#define D3D9_SM_OUT_T(n) (0x0100u << (n))

/* DWORDs in a shader (vertex or pixel), END token included; 0 if tokens[0] is not a version token. */
uint32_t d3d9_sm_length(const uint32_t *tokens);

/* The shader as GLSL: *globals (declarations and subroutines, to go before
 * main) and *body (main's statements), both malloc'd. 0 on success; -1 with
 * info->why set for a shader this module does not handle. */
int d3d9_sm_glsl(const uint32_t *tokens, d3d9_sm_info *info, char **globals, char **body);

#ifdef __cplusplus
}
#endif
#endif
