/*
 * dxbc_glsl.c - Direct3D 10/11 shaders as GLSL (dxbc_glsl.h).
 *
 * Shape of a translation:
 *   - every register file is an array of uvec4 holding bits: r[] (temps),
 *     v[] (inputs), o[] (outputs), x0[] .. (indexable temps), icb[];
 *     constant buffers are blocks of uvec4 (std140, so a vec4 a slot);
 *   - an ALU instruction is worked a component at a time into scalars, then
 *     written, so that a destination that is also a source reads its old
 *     value (mad r0.xy, r0.yx, ...); float instructions read their sources
 *     with uintBitsToFloat and write with floatBitsToUint;
 *   - the shader body is a function, so that `ret` cannot skip the
 *     epilogue: main copies the inputs into v[] (the prologue), calls the
 *     body, and copies o[] to the outputs (with the clip-space fix for the
 *     last vertex stage); a geometry shader runs the epilogue at each emit;
 *   - subroutines (label/call) are functions of their own.
 *
 * Shader models 4.0 to 5.0: vertex, pixel, geometry and compute shaders.
 * Hull and domain shaders, interfaces (fcall) and msad are refused, with why.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dxbc_glsl.h"

/* ---- locations by semantic, the same for every shader of the run ---- */
static struct { char name[32]; uint32_t index; } g_sem[32];
static int g_nsem;
int dxbc_glsl_location(const char *semantic, uint32_t index) {
    char up[32];
    size_t i = 0;
    for (; semantic[i] && i + 1 < sizeof up; i++) up[i] = (char)(semantic[i] >= 'a' && semantic[i] <= 'z' ? semantic[i] - 32 : semantic[i]);
    up[i] = 0;
    for (int k = 0; k < g_nsem; k++) if (g_sem[k].index == index && !strcmp(g_sem[k].name, up)) return k;
    if (g_nsem >= 31) return -1;                   /* 31: where a position goes between vertex stages */
    memcpy(g_sem[g_nsem].name, up, sizeof up), g_sem[g_nsem].index = index;
    return g_nsem++;
}

/* ---- text ---- */
typedef struct { char *s; size_t n, cap; } sb_t;
static void put(sb_t *b, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int k = vsnprintf(b->s + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (k >= 0 && (size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
        size_t cap = b->cap * 2 + (size_t)(k > 0 ? k : 0) + 1024;
        char *s = realloc(b->s, cap);
        if (!s) return;
        b->s = s, b->cap = cap;
        if (b->n == 0) b->s[0] = 0;
    }
}

enum { T_U, T_I, T_F };
enum { K_NONE, K_TYPED, K_RAW, K_STRUCT };

typedef struct {
    const dxbc_shader *sh;
    const dxbc_glsl_opts *o;
    dxbc_glsl_out *out;
    sb_t head, code;
    int es;
    /* what the declarations say */
    int ntemps, nv, no;                            /* registers: r[], v[], o[] */
    int gs_verts;                                  /* a geometry shader's input vertices */
    struct { uint32_t size; int on; } x[32];       /* indexable temps */
    const uint32_t *icb; uint32_t nicb;
    struct { uint8_t dim, ret, kind, ms; uint32_t stride; } t[128];
    uint8_t s_cmp[16];
    uint8_t img_load[64], img_store[64];           /* how each typed UAV is used */
    struct { uint8_t dim, ret, kind; uint32_t stride; } u[64];
    struct { uint32_t words, stride; int on; } g[32];
    uint32_t cb_size[16];
    uint8_t interp[64];                            /* by input register: the dcl_input_ps mode */
    uint8_t in_dcl[64], out_dcl[64];               /* the components declared, by register */
    int depth_out, mask_out, coverage_in;
    int in_prim, out_topo, maxout, instances;
    int depth;                                     /* nesting, for indenting */
    int after_case;                                /* the line before was a case label */
    char tmp[256][512];                            /* expressions in the making, in turn */
    char prec[2048];                               /* ES: the precision statements of the sampler and image types used */
    int ntmp;
    int fail;
    char *why;
} ctx;

static void fail(ctx *c, const char *fmt, ...) {
    if (c->fail) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->why, sizeof c->out->why, fmt, ap);
    va_end(ap);
    c->fail = 1;
}
static char *tmp(ctx *c) { return c->tmp[c->ntmp++ & 255]; }
/* ES has no default precision for most sampler and image types: one statement for each used. */
static void precision(ctx *c, const char *type) {
    if (!c->es) return;
    char want[96];
    snprintf(want, sizeof want, "precision highp %s;\n", type);
    if (!strstr(c->prec, want) && strlen(c->prec) + strlen(want) < sizeof c->prec) strcat(c->prec, want);
}
static void line(ctx *c, const char *fmt, ...) {
    for (int i = 0; i < c->depth + 1; i++) put(&c->code, "  ");
    va_list ap;
    va_start(ap, fmt);
    char buf[2048];
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    put(&c->code, "%s\n", buf);
    c->after_case = 0;
}

/* ---- operands ---- */
static const char g_xyzw[] = "xyzw";
static const char *operand_value(ctx *c, const dxbc_inst *in, int k, int comp, int ty);

/* A scalar register index: immediate, or relative plus immediate. */
static const char *index_expr(ctx *c, const dxbc_inst *in, const dxbc_operand *op, int d) {
    char *e = tmp(c);
    if (op->idx[d].rel >= 0) snprintf(e, 512, "int(%s) + %u", operand_value(c, in, op->idx[d].rel, 0, T_U), op->idx[d].imm);
    else snprintf(e, 512, "%u", op->idx[d].imm);
    return e;
}
/* A register's place: a uvec4 (or for one-component registers, a uint). */
static const char *reg_base(ctx *c, const dxbc_inst *in, int k, int *scalar) {
    const dxbc_operand *op = &in->op[k];
    char *e = tmp(c);
    *scalar = 0;
    switch (op->type) {
    case DXBC_OT_TEMP: snprintf(e, 512, "r[%s]", index_expr(c, in, op, 0)); break;
    case DXBC_OT_INPUT:
        if (op->dims == 2) snprintf(e, 512, "v[%s][%s]", index_expr(c, in, op, 0), index_expr(c, in, op, 1));
        else snprintf(e, 512, "v[%s]", index_expr(c, in, op, 0));
        break;
    case DXBC_OT_OUTPUT: snprintf(e, 512, "o[%s]", index_expr(c, in, op, 0)); break;
    case DXBC_OT_INDEXABLE_TEMP: snprintf(e, 512, "x%u[%s]", op->idx[0].imm, index_expr(c, in, op, 1)); break;
    case DXBC_OT_CB: snprintf(e, 512, "cb%u[%s]", op->idx[0].imm, index_expr(c, in, op, 1)); break;
    case DXBC_OT_ICB: snprintf(e, 512, "icb[%s]", index_expr(c, in, op, 0)); break;
    case DXBC_OT_DEPTH: case DXBC_OT_DEPTH_GE: case DXBC_OT_DEPTH_LE: *scalar = 1; snprintf(e, 512, "o_depth"); break;
    case DXBC_OT_COVERAGE_OUT: *scalar = 1; snprintf(e, 512, "o_mask"); break;
    case DXBC_OT_COVERAGE_IN: *scalar = 1; snprintf(e, 512, "uint(gl_SampleMaskIn[0])"); break;
    case DXBC_OT_PRIMITIVE_ID: *scalar = 1; snprintf(e, 512, "uint(gl_PrimitiveID)"); break;
    case DXBC_OT_GS_INSTANCE_ID: case DXBC_OT_OUTPUT_CP_ID: *scalar = 1; snprintf(e, 512, "uint(gl_InvocationID)"); break;
    case DXBC_OT_THREAD_ID: snprintf(e, 512, "uvec4(gl_GlobalInvocationID, 0u)"); break;
    case DXBC_OT_THREAD_GROUP_ID: snprintf(e, 512, "uvec4(gl_WorkGroupID, 0u)"); break;
    case DXBC_OT_THREAD_ID_IN_GROUP: snprintf(e, 512, "uvec4(gl_LocalInvocationID, 0u)"); break;
    case DXBC_OT_THREAD_ID_IN_GROUP_FLAT: *scalar = 1; snprintf(e, 512, "gl_LocalInvocationIndex"); break;
    default:
        fail(c, "operand type %u is not translated", op->type);
        snprintf(e, 512, "uvec4(0u)");
    }
    return e;
}
/* An immediate as a literal of the type asked for. */
static const char *literal(ctx *c, uint32_t bits, int ty) {
    char *e = tmp(c);
    if (ty == T_U) snprintf(e, 512, "0x%08xu", bits);
    else if (ty == T_I) {
        if (bits == 0x80000000u) snprintf(e, 512, "int(0x80000000u)");
        else snprintf(e, 512, "%d", (int32_t)bits);
    } else {
        float f;
        memcpy(&f, &bits, 4);
        uint32_t exp = bits >> 23 & 0xFF;
        if (exp == 0xFF || (exp == 0 && (bits & 0x7FFFFF))) snprintf(e, 512, "uintBitsToFloat(0x%08xu)", bits);   /* inf, NaN, denormal */
        else {
            char num[48];
            snprintf(num, sizeof num, "%.9g", (double)f);
            float back = strtof(num, NULL);
            uint32_t bb;
            memcpy(&bb, &back, 4);
            if (bb != bits) snprintf(e, 512, "uintBitsToFloat(0x%08xu)", bits);
            else snprintf(e, 512, "%s%s", num, strpbrk(num, ".e") ? "" : ".0");
        }
    }
    return e;
}
/* The source component a destination component reads from operand k. */
static int src_comp(const dxbc_operand *op, int comp) {
    if (op->ncomp != 4) return 0;
    if (op->sel == DXBC_SEL_SWIZZLE) return op->swz[comp];
    if (op->sel == DXBC_SEL_SELECT1) return op->swz[0];
    return comp;
}
/* Operand k's value for destination component comp, as a scalar of type ty (modifiers applied). */
static const char *operand_value(ctx *c, const dxbc_inst *in, int k, int comp, int ty) {
    const dxbc_operand *op = &in->op[k];
    int sc = src_comp(op, comp);
    const char *raw;
    char *e = tmp(c);
    if (op->type == DXBC_OT_IMM32) {
        uint32_t bits = op->imm[op->ncomp == 4 ? sc : 0];
        if (!op->mod) return literal(c, bits, ty);
        raw = literal(c, bits, T_U);
    } else {
        int scalar;
        const char *b = reg_base(c, in, k, &scalar);
        char *r = tmp(c);
        if (scalar) snprintf(r, 512, "%s", b);
        else snprintf(r, 512, "%s.%c", b, g_xyzw[sc]);
        raw = r;
    }
    int mty = ty == T_U && op->mod ? T_I : ty;           /* a modifier on an integer works on it signed */
    if (mty == T_F) snprintf(e, 512, "uintBitsToFloat(%s)", raw);
    else if (mty == T_I) snprintf(e, 512, "int(%s)", raw);
    else snprintf(e, 512, "%s", raw);
    char w[512];
    if (op->mod & DXBC_MOD_ABS) snprintf(w, sizeof w, "abs(%s)", e), memcpy(e, w, sizeof w);
    if (op->mod & DXBC_MOD_NEG) snprintf(w, sizeof w, "(-%s)", e), memcpy(e, w, sizeof w);
    if (mty != ty) snprintf(w, sizeof w, "uint(%s)", e), memcpy(e, w, sizeof w);
    return e;
}
/* The first n components of operand k (by its swizzle), as a vector of type ty. */
static const char *operand_vec(ctx *c, const dxbc_inst *in, int k, int n, int ty) {
    static const char *const vt[3][5] = { { "", "uint", "uvec2", "uvec3", "uvec4" }, { "", "int", "ivec2", "ivec3", "ivec4" },
                                          { "", "float", "vec2", "vec3", "vec4" } };
    if (n == 1) return operand_value(c, in, k, 0, ty);
    char *e = tmp(c);
    size_t at = (size_t)snprintf(e, 512, "%s(", vt[ty][n]);
    for (int i = 0; i < n && at < 500; i++) at += (size_t)snprintf(e + at, 512 - at, "%s%s", i ? ", " : "", operand_value(c, in, k, i, ty));
    snprintf(e + at, 512 - at, ")");
    return e;
}
/* The destination's components, a list of 0..3. */
static int dest_comps(const dxbc_operand *op, int *comps) {
    int n = 0;
    if (op->type == DXBC_OT_NULL) return 0;
    if (op->ncomp != 4) { comps[0] = 0; return 1; }
    if (op->sel == DXBC_SEL_MASK) { for (int i = 0; i < 4; i++) if (op->mask >> i & 1) comps[n++] = i; }
    else if (op->sel == DXBC_SEL_SELECT1) comps[n++] = op->swz[0];
    else for (int i = 0; i < 4; i++) comps[n++] = i;
    return n;
}
/* The bits of a value of type ty. */
static const char *to_bits(ctx *c, const char *v, int ty, int sat) {
    char *e = tmp(c);
    if (ty == T_F) snprintf(e, 512, sat ? "floatBitsToUint(clamp(%s, 0.0, 1.0))" : "floatBitsToUint(%s)", v);
    else if (ty == T_I) snprintf(e, 512, "uint(%s)", v);
    else snprintf(e, 512, "%s", v);
    return e;
}
/* Write vals[i] (bits) to destination component comps[i] of operand k. */
static void write_dest(ctx *c, const dxbc_inst *in, int k, const int *comps, int n, char vals[][512]) {
    if (in->op[k].type == DXBC_OT_NULL || !n) return;
    int scalar;
    const char *b = reg_base(c, in, k, &scalar);
    for (int i = 0; i < n; i++) {
        if (scalar) line(c, "%s = %s;", b, vals[i]);
        else line(c, "%s.%c = %s;", b, g_xyzw[comps[i]], vals[i]);
    }
}

/* ---- ALU: a pattern a component at a time ($1, $2, $3: sources 1 to 3) ---- */
static void alu(ctx *c, const dxbc_inst *in, int ty_in, int ty_out, const char *pat) {
    int comps[4], n = dest_comps(&in->op[0], comps);
    if (!n) return;
    char vals[4][512];
    for (int i = 0; i < n; i++) {
        char e[512];
        size_t at = 0;
        for (const char *p = pat; *p && at < 500; p++) {
            if (*p == '$' && p[1] >= '1' && p[1] <= '4') {
                at += (size_t)snprintf(e + at, sizeof e - at, "%s", operand_value(c, in, p[1] - '0', comps[i], ty_in));
                p++;
            } else e[at++] = *p, e[at] = 0;
        }
        e[at] = 0;
        snprintf(vals[i], 512, "%s", to_bits(c, e, ty_out, in->saturate && ty_out == T_F));
    }
    if (n == 1) { write_dest(c, in, 0, comps, n, vals); return; }
    /* every component worked out before any is written */
    line(c, "{");
    c->depth++;
    char names[4][512];
    for (int i = 0; i < n; i++) {
        line(c, "uint t%d = %s;", i, vals[i]);
        snprintf(names[i], 512, "t%d", i);
    }
    write_dest(c, in, 0, comps, n, names);
    c->depth--;
    line(c, "}");
}
/* A comparison: all ones where true. */
static void compare(ctx *c, const dxbc_inst *in, int ty, const char *op) {
    char pat[64];
    snprintf(pat, sizeof pat, "($1 %s $2 ? 0xFFFFFFFFu : 0u)", op);
    alu(c, in, ty, T_U, pat);
}
/* A dot product of n components, in every component written. */
static void dot(ctx *c, const dxbc_inst *in, int n) {
    int comps[4], m = dest_comps(&in->op[0], comps);
    if (!m) return;
    char vals[4][512];
    char e[1024];
    snprintf(e, sizeof e, "dot(%s, %s)", operand_vec(c, in, 1, n, T_F), operand_vec(c, in, 2, n, T_F));
    line(c, "{");
    c->depth++;
    line(c, "uint t0 = %s;", to_bits(c, e, T_F, in->saturate));
    for (int i = 0; i < m; i++) snprintf(vals[i], 512, "t0");
    write_dest(c, in, 0, comps, m, vals);
    c->depth--;
    line(c, "}");
}
/* An instruction with two destinations, each a pattern of the sources (2.. ) */
static void alu2(ctx *c, const dxbc_inst *in, int ty_in, int ty_out, const char *pat0, const char *pat1, int first_src) {
    const char *pats[2] = { pat0, pat1 };
    line(c, "{");
    c->depth++;
    char names[2][4][512];
    int comps[2][4], n[2];
    for (int d = 0; d < 2; d++) {
        n[d] = pats[d] ? dest_comps(&in->op[d], comps[d]) : 0;
        for (int i = 0; i < n[d]; i++) {
            char e[512];
            size_t at = 0;
            for (const char *p = pats[d]; *p && at < 500; p++) {
                if (*p == '$' && p[1] >= '1' && p[1] <= '4') {
                    at += (size_t)snprintf(e + at, sizeof e - at, "%s", operand_value(c, in, first_src + p[1] - '1', comps[d][i], ty_in));
                    p++;
                } else e[at++] = *p, e[at] = 0;
            }
            e[at] = 0;
            line(c, "uint t%d_%d = %s;", d, i, to_bits(c, e, ty_out, in->saturate && ty_out == T_F));
            snprintf(names[d][i], 512, "t%d_%d", d, i);
        }
    }
    for (int d = 0; d < 2; d++) write_dest(c, in, d, comps[d], n[d], names[d]);
    c->depth--;
    line(c, "}");
}

/* ---- doubles: a double is two components, low word first (.xy, .zw) ---- */
enum { D_D, D_32, I32_D };                         /* double to double, double to a 32-bit value a lane, 32-bit to double */
static const char *double_src(ctx *c, const dxbc_inst *in, int k, int lane) {
    const dxbc_operand *op = &in->op[k];
    char *e = tmp(c);
    if (op->type == DXBC_OT_IMM64) snprintf(e, 512, "packDouble2x32(uvec2(0x%08xu, 0x%08xu))", op->imm[2 * lane], op->imm[2 * lane + 1]);
    else {
        dxbc_operand plain = *op;
        plain.mod = 0;
        dxbc_inst tmpin = *in;
        tmpin.op[k] = plain;
        /* the two words of the lane, by the swizzle's positions 2 lane and 2 lane + 1 */
        snprintf(e, 512, "packDouble2x32(uvec2(%s, %s))", operand_value(c, &tmpin, k, 2 * lane, T_U),
                 operand_value(c, &tmpin, k, 2 * lane + 1, T_U));
    }
    char w[512];
    if (op->mod & DXBC_MOD_ABS) snprintf(w, sizeof w, "abs(%s)", e), memcpy(e, w, sizeof w);
    if (op->mod & DXBC_MOD_NEG) snprintf(w, sizeof w, "(-%s)", e), memcpy(e, w, sizeof w);
    return e;
}
/* A double instruction: $1.. are double sources (or, I32_D, 32-bit ones of type ty_in), a lane at a time. */
static void dalu(ctx *c, const dxbc_inst *in, int kind, int ty_in, int ty_out, const char *pat) {
    if (c->es) { fail(c, "double precision: none in OpenGL ES"); return; }
    const dxbc_operand *d = &in->op[0];
    int lanes[2], nl = 0;
    if (kind == D_32) {                            /* the destination's components, one a lane, in order */
        int comps[4], n = dest_comps(d, comps);
        for (int i = 0; i < n && i < 2; i++) lanes[nl++] = comps[i];
    } else {
        if (d->ncomp != 4 || (d->mask & 3)) lanes[nl++] = 0;
        if (d->ncomp == 4 && (d->mask & 12)) lanes[nl++] = 1;
    }
    line(c, "{");
    c->depth++;
    for (int l = 0; l < nl; l++) {
        int lane = kind == D_32 ? l : lanes[l];
        char e[1024];
        size_t at = 0;
        for (const char *p = pat; *p && at < 1000; p++) {
            if (*p == '$' && p[1] >= '1' && p[1] <= '3') {
                int k = p[1] - '0';
                const char *s = kind == I32_D || (in->opcode == DXBC_DMOVC && k == 1) ? operand_value(c, in, k, lane, ty_in) : double_src(c, in, k, lane);
                at += (size_t)snprintf(e + at, sizeof e - at, "%s", s);
                p++;
            } else e[at++] = *p, e[at] = 0;
        }
        e[at] = 0;
        if (kind == D_32) line(c, "uint t%d = %s;", l, to_bits(c, e, ty_out, 0));
        else line(c, "uvec2 t%d = unpackDouble2x32(%s);", l, e);
    }
    for (int l = 0; l < nl; l++) {
        char vals[2][512];
        if (kind == D_32) {
            int comp = lanes[l];
            snprintf(vals[0], 512, "t%d", l);
            write_dest(c, in, 0, &comp, 1, vals);
        } else {
            int comps[2] = { 2 * lanes[l], 2 * lanes[l] + 1 };
            snprintf(vals[0], 512, "t%d.x", l), snprintf(vals[1], 512, "t%d.y", l);
            write_dest(c, in, 0, comps, 2, vals);
        }
    }
    c->depth--;
    line(c, "}");
}

/* ---- textures ---- */
static int coord_count(int dim) {                  /* the coordinates a sample takes, the array layer included */
    static const int n[] = { 0, 1, 1, 2, 2, 3, 3, 2, 3, 3, 4, 1, 1 };
    return dim < 13 ? n[dim] : 2;
}
static int grad_count(int dim) {                   /* the coordinates a gradient or an offset has */
    static const int n[] = { 0, 1, 1, 2, 2, 3, 3, 1, 2, 2, 3, 1, 1 };
    return dim < 13 ? n[dim] : 2;
}
static const char *sampler_type(ctx *c, int dim, int ret, int cmp) {
    static const char *const base[] = { "2D", "Buffer", "1D", "2D", "2DMS", "3D", "Cube", "1DArray", "2DArray", "2DMSArray",
                                        "CubeArray", "Buffer", "Buffer" };
    char *e = tmp(c);
    const char *b = dim < 13 ? base[dim] : "2D";
    if ((dim == 2 || dim == 7)) b = dim == 2 ? "2D" : "2DArray";      /* no 1D textures in gfx: 2D, one row */
    snprintf(e, 512, "%ssampler%s%s", ret == 1 ? "i" : ret == 2 ? "u" : "", b, cmp ? "Shadow" : "");
    return e;
}
/* The combined sampler for texture t with sampler s (0xFF: a fetch), made the first time. */
static const char *pair(ctx *c, uint32_t t, uint32_t s, int cmp) {
    dxbc_glsl_out *o = c->out;
    if (t >= 128) { fail(c, "texture t%u", t); return "tx0"; }
    int i = 0;
    for (; i < o->npairs; i++) if (o->pair[i].t == t && o->pair[i].s == (s & 0xFF) && o->pair[i].cmp == cmp) break;
    if (i == o->npairs) {
        if (o->npairs >= DXBC_GLSL_MAX_PAIRS) { fail(c, "more than %d texture and sampler pairs", DXBC_GLSL_MAX_PAIRS); return "tx0"; }
        uint8_t r = c->t[t].ret;
        o->pair[i].t = (uint8_t)t, o->pair[i].s = (uint8_t)s, o->pair[i].dim = c->t[t].dim, o->pair[i].cmp = (uint8_t)cmp;
        o->pair[i].ret = (uint8_t)(r == 3 ? 1 : r == 4 ? 2 : 0);
        o->npairs++;
    }
    char *e = tmp(c);
    snprintf(e, 512, "tx%d", i);
    return e;
}
static int res_ret(uint8_t r) { return r == 3 ? T_I : r == 4 ? T_U : T_F; }
/* The coordinate of a texture access: float (or int for fetches), 1D made 2D. */
static const char *tex_coord(ctx *c, const dxbc_inst *in, int k, int dim, int ty, int extra_ref) {
    int n = coord_count(dim);
    char *e = tmp(c);
    if ((dim == 2 || dim == 7)) {             /* (x[, layer]) -> (x, 0.5[, layer]) */
        const char *half = ty == T_F ? "0.5" : "0";
        if (dim == 2) snprintf(e, 512, "%s(%s, %s)", ty == T_F ? "vec2" : "ivec2", operand_value(c, in, k, 0, ty), half);
        else snprintf(e, 512, "%s(%s, %s, %s)", ty == T_F ? "vec3" : "ivec3", operand_value(c, in, k, 0, ty), half, operand_value(c, in, k, 1, ty));
        n = dim == 2 ? 2 : 3;
        if (!extra_ref) return e;
    } else if (!extra_ref) return operand_vec(c, in, k, n, ty);
    (void)n;
    return e;
}
/* Write a texture result (a vec4 named res, of type ty) through the resource operand's swizzle. */
static void write_tex(ctx *c, const dxbc_inst *in, int resk, int ty, const char *res) {
    int comps[4], n = dest_comps(&in->op[0], comps);
    char vals[4][512];
    const dxbc_operand *r = &in->op[resk];
    for (int i = 0; i < n; i++) {
        char e[512];
        snprintf(e, sizeof e, "%s.%c", res, g_xyzw[r->ncomp == 4 ? src_comp(r, comps[i]) : comps[i]]);
        snprintf(vals[i], 512, "%s", to_bits(c, e, ty, in->saturate && ty == T_F));
    }
    write_dest(c, in, 0, comps, n, vals);
}
static const char *vec4_of(int ty) { return ty == T_I ? "ivec4" : ty == T_U ? "uvec4" : "vec4"; }
static const char *offset_arg(ctx *c, const dxbc_inst *in, int dim) {
    char *e = tmp(c);
    int n = grad_count(dim);
    if ((dim == 2 || dim == 7)) n = 2;
    if (n == 1) snprintf(e, 512, "%d", in->offset[0]);
    else if (n == 2) snprintf(e, 512, "ivec2(%d, %d)", in->offset[0], (dim == 2 || dim == 7) ? 0 : in->offset[1]);
    else snprintf(e, 512, "ivec3(%d, %d, %d)", in->offset[0], in->offset[1], in->offset[2]);
    return e;
}

static void sample(ctx *c, const dxbc_inst *in) {
    uint32_t op = in->opcode;
    uint32_t t = in->op[2].idx[0].imm, s = in->op[3].idx[0].imm;
    int dim = c->t[t < 128 ? t : 0].dim, rty = res_ret(c->t[t < 128 ? t : 0].ret);
    int cmp = op == DXBC_SAMPLE_C || op == DXBC_SAMPLE_C_LZ;
    if (s < 16 && c->s_cmp[s] && !cmp) cmp = 0;
    const char *tx = pair(c, t, s, cmp);
    const char *coord = tex_coord(c, in, 1, dim, T_F, 0);
    const char *off = in->has_offset ? offset_arg(c, in, dim) : NULL;
    char e[1536];
    if (cmp) {
        /* the reference goes with the coordinate; level 0 by gradients where textureLod has no form */
        const char *ref = operand_value(c, in, 4, 0, T_F);
        int n = coord_count(dim);
        char cc[600];
        if (dim == 10) snprintf(cc, sizeof cc, "%s, %s", operand_vec(c, in, 1, 4, T_F), ref);       /* cube array: the reference apart */
        else snprintf(cc, sizeof cc, "vec%d(%s, %s)", n + 1, coord, ref);
        if (op == DXBC_SAMPLE_C_LZ) {
            if (dim == 3 && !off) snprintf(e, sizeof e, "vec4(textureLod(%s, %s, 0.0))", tx, cc);
            else if (dim == 3) snprintf(e, sizeof e, "vec4(textureLodOffset(%s, %s, 0.0, %s))", tx, cc, off);
            else {
                const char *z = grad_count(dim) == 3 ? "vec3(0.0)" : grad_count(dim) == 2 ? "vec2(0.0)" : "0.0";
                if (off) snprintf(e, sizeof e, "vec4(textureGradOffset(%s, %s, %s, %s, %s))", tx, cc, z, z, off);
                else snprintf(e, sizeof e, "vec4(textureGrad(%s, %s, %s, %s))", tx, cc, z, z);
            }
        } else if (off) snprintf(e, sizeof e, "vec4(textureOffset(%s, %s, %s))", tx, cc, off);
        else snprintf(e, sizeof e, "vec4(texture(%s, %s))", tx, cc);
        rty = T_F;
    } else switch (op) {
    case DXBC_SAMPLE:
        if (off) snprintf(e, sizeof e, "textureOffset(%s, %s, %s)", tx, coord, off);
        else snprintf(e, sizeof e, "texture(%s, %s)", tx, coord);
        break;
    case DXBC_SAMPLE_B:
        if (off) snprintf(e, sizeof e, "textureOffset(%s, %s, %s, %s)", tx, coord, off, operand_value(c, in, 4, 0, T_F));
        else snprintf(e, sizeof e, "texture(%s, %s, %s)", tx, coord, operand_value(c, in, 4, 0, T_F));
        break;
    case DXBC_SAMPLE_L:
        if (off) snprintf(e, sizeof e, "textureLodOffset(%s, %s, %s, %s)", tx, coord, operand_value(c, in, 4, 0, T_F), off);
        else snprintf(e, sizeof e, "textureLod(%s, %s, %s)", tx, coord, operand_value(c, in, 4, 0, T_F));
        break;
    case DXBC_SAMPLE_D: {
        int g = grad_count(dim);
        if ((dim == 2 || dim == 7)) g = 2;
        const char *dx = operand_vec(c, in, 4, grad_count(dim), T_F), *dy = operand_vec(c, in, 5, grad_count(dim), T_F);
        char gx[600], gy[600];
        if (g != grad_count(dim)) snprintf(gx, sizeof gx, "vec2(%s, 0.0)", dx), snprintf(gy, sizeof gy, "vec2(%s, 0.0)", dy);
        else snprintf(gx, sizeof gx, "%s", dx), snprintf(gy, sizeof gy, "%s", dy);
        if (off) snprintf(e, sizeof e, "textureGradOffset(%s, %s, %s, %s, %s)", tx, coord, gx, gy, off);
        else snprintf(e, sizeof e, "textureGrad(%s, %s, %s, %s)", tx, coord, gx, gy);
        break;
    }
    }
    line(c, "{");
    c->depth++;
    line(c, "%s res = %s;", vec4_of(rty), e);
    write_tex(c, in, 2, rty, "res");
    c->depth--;
    line(c, "}");
}

/* ld, ld_ms: a texel by its integer address (the level in .w; a buffer's by .x alone). */
static void fetch(ctx *c, const dxbc_inst *in) {
    uint32_t t = in->op[2].idx[0].imm;
    if (in->op[2].type != DXBC_OT_RESOURCE || t >= 128) { fail(c, "a fetch from operand type %u", in->op[2].type); return; }
    int dim = c->t[t].dim, rty = res_ret(c->t[t].ret);
    const char *tx = pair(c, t, 0xFF, 0);
    char e[1024];
    const char *coord = tex_coord(c, in, 1, dim, T_I, 0);
    if (dim == 1) snprintf(e, sizeof e, "texelFetch(%s, %s)", tx, operand_value(c, in, 1, 0, T_I));
    else if (in->opcode == DXBC_LD_MS) snprintf(e, sizeof e, "texelFetch(%s, %s, %s)", tx, coord, operand_value(c, in, 3, 0, T_I));
    else if (in->has_offset) snprintf(e, sizeof e, "texelFetchOffset(%s, %s, %s, %s)", tx, coord, operand_value(c, in, 1, 3, T_I), offset_arg(c, in, dim));
    else snprintf(e, sizeof e, "texelFetch(%s, %s, %s)", tx, coord, operand_value(c, in, 1, 3, T_I));
    line(c, "{");
    c->depth++;
    line(c, "%s res = %s;", vec4_of(rty), e);
    write_tex(c, in, 2, rty, "res");
    c->depth--;
    line(c, "}");
}

/* resinfo: width, height, depth or layers, levels; as floats, their reciprocals, or uints. */
static void resinfo(ctx *c, const dxbc_inst *in) {
    uint32_t t = in->op[2].idx[0].imm;
    if (in->op[2].type != DXBC_OT_RESOURCE || t >= 128) { fail(c, "resinfo of operand type %u", in->op[2].type); return; }
    int dim = c->t[t].dim, mode = (int)(in->controls & 3);
    const char *tx = pair(c, t, 0xFF, 0);
    const char *lod = operand_value(c, in, 1, 0, T_I);
    char sz[600], levels[256];
    int n = coord_count(dim);
    if (dim == 6) n = 2;                               /* a cube's size is its face's */
    if (dim == 10) n = 3;
    if ((dim == 2 || dim == 7)) n++;
    snprintf(sz, sizeof sz, "textureSize(%s, %s)", tx, lod);
    if (c->es) snprintf(levels, sizeof levels, "1u");
    else snprintf(levels, sizeof levels, "uint(textureQueryLevels(%s))", tx);
    line(c, "{");
    c->depth++;
    if (n == 1) line(c, "uvec4 sz = uvec4(uint(%s), 0u, 0u, %s);", sz, levels);
    else if (n == 2) line(c, "uvec4 sz = uvec4(uvec2(%s), 0u, %s);", sz, levels);
    else line(c, "uvec4 sz = uvec4(uvec3(%s), %s);", sz, levels);
    if (c->es && dim == 2) line(c, "sz.y = 0u;");
    if (c->es && dim == 7) line(c, "sz.yz = uvec2(sz.z, 0u);");
    if (mode == 2) write_tex(c, in, 2, T_U, "sz");
    else {
        if (mode == 1) line(c, "vec4 f = vec4(1.0 / vec3(max(sz.xyz, uvec3(1u))), float(sz.w));");
        else line(c, "vec4 f = vec4(sz);");
        write_tex(c, in, 2, T_F, "f");
    }
    c->depth--;
    line(c, "}");
}

/* ---- storage: raw and structured buffers, groupshared memory, typed UAVs ---- */
static int buf_index(ctx *c, int uav, uint32_t reg, uint32_t stride) {
    dxbc_glsl_out *o = c->out;
    for (int i = 0; i < o->nbufs; i++) if (o->buf[i].uav == uav && o->buf[i].reg == reg) return i;
    if (o->nbufs >= DXBC_GLSL_MAX_BUFS) { fail(c, "more than %d storage buffers", DXBC_GLSL_MAX_BUFS); return 0; }
    o->buf[o->nbufs].uav = (uint8_t)uav, o->buf[o->nbufs].reg = (uint8_t)reg, o->buf[o->nbufs].stride = stride;
    return o->nbufs++;
}
/* The uint array behind a raw or structured operand (u#, t#, g#), and its stride (0: raw). */
static const char *mem_of(ctx *c, const dxbc_inst *in, int k, uint32_t *stride) {
    const dxbc_operand *op = &in->op[k];
    uint32_t r = op->idx[0].imm;
    char *e = tmp(c);
    *stride = 0;
    if (op->type == DXBC_OT_TGSM && r < 32) { *stride = c->g[r].stride; snprintf(e, 512, "g%u", r); return e; }
    if (op->type == DXBC_OT_UAV && r < 64) {
        *stride = c->u[r].kind == K_STRUCT ? c->u[r].stride : 0;
        snprintf(e, 512, "sb%d", buf_index(c, 1, r, *stride));
        return e;
    }
    if (op->type == DXBC_OT_RESOURCE && r < 128) {
        *stride = c->t[r].kind == K_STRUCT ? c->t[r].stride : 0;
        snprintf(e, 512, "sb%d", buf_index(c, 0, r, *stride));
        return e;
    }
    fail(c, "memory of operand type %u", op->type);
    return "g0";
}
/* The dword address: raw by a byte address (operand a, component 0); structured by index and byte offset. */
static const char *mem_addr(ctx *c, const dxbc_inst *in, int a, int b, uint32_t stride) {
    char *e = tmp(c);
    if (!stride) snprintf(e, 512, "(%s >> 2)", operand_value(c, in, a, 0, T_U));
    else if (b >= 0) snprintf(e, 512, "((%s * %uu + %s) >> 2)", operand_value(c, in, a, 0, T_U), stride, operand_value(c, in, b, 0, T_U));
    else snprintf(e, 512, "((%s * %uu + %s) >> 2)", operand_value(c, in, a, 0, T_U), stride, operand_value(c, in, a, 1, T_U));
    return e;
}
static void mem_load(ctx *c, const dxbc_inst *in, int structured) {
    int resk = structured ? 3 : 2;
    uint32_t stride;
    const char *m = mem_of(c, in, resk, &stride);
    const char *addr = mem_addr(c, in, 1, structured ? 2 : -1, structured ? stride : 0);
    line(c, "{");
    c->depth++;
    line(c, "uint a = %s;", addr);
    line(c, "uvec4 res = uvec4(%s[a], %s[a + 1u], %s[a + 2u], %s[a + 3u]);", m, m, m, m);
    write_tex(c, in, resk, T_U, "res");
    c->depth--;
    line(c, "}");
}
static void mem_store(ctx *c, const dxbc_inst *in, int structured) {
    uint32_t stride;
    const char *m = mem_of(c, in, 0, &stride);
    const char *addr = mem_addr(c, in, 1, structured ? 2 : -1, structured ? stride : 0);
    int valk = structured ? 3 : 2;
    const dxbc_operand *d = &in->op[0];
    line(c, "{");
    c->depth++;
    line(c, "uint a = %s;", addr);
    int i = 0;
    for (int comp = 0; comp < 4; comp++) {
        if (d->ncomp == 4 && d->sel == DXBC_SEL_MASK && !(d->mask >> comp & 1)) continue;
        line(c, "%s[a + %du] = %s;", m, i++, operand_value(c, in, valk, comp, T_U));
    }
    c->depth--;
    line(c, "}");
}
static const char *image_of(ctx *c, const dxbc_inst *in, int k, int *dim, int *ty) {
    uint32_t r = in->op[k].idx[0].imm;
    char *e = tmp(c);
    if (in->op[k].type != DXBC_OT_UAV || r >= 64 || c->u[r].kind != K_TYPED) { fail(c, "an image access to operand type %u", in->op[k].type); return "img0"; }
    c->out->uavs |= (uint8_t)(1u << (r & 7));
    c->out->uav[r & 7].dim = c->u[r].dim, c->out->uav[r & 7].ret = (uint8_t)(c->u[r].ret == 3 ? 1 : c->u[r].ret == 4 ? 2 : 0);
    if (k == 0 && in->opcode == DXBC_STORE_UAV_TYPED) c->img_store[r] = 1; else c->img_load[r] = 1;   /* (an atomic counts as both) */
    if (in->opcode != DXBC_STORE_UAV_TYPED && in->opcode != DXBC_LD_UAV_TYPED) c->img_store[r] = 1;
    *dim = c->u[r].dim, *ty = res_ret(c->u[r].ret);
    snprintf(e, 512, "img%u", r);
    return e;
}
static const char *image_coord(ctx *c, const dxbc_inst *in, int k, int dim) {
    int n = coord_count(dim);
    if (dim == 6 || dim == 10) n = 3;
    if ((dim == 2 || dim == 7)) {
        char *e = tmp(c);
        if (dim == 2) snprintf(e, 512, "ivec2(%s, 0)", operand_value(c, in, k, 0, T_I));
        else snprintf(e, 512, "ivec3(%s, 0, %s)", operand_value(c, in, k, 0, T_I), operand_value(c, in, k, 1, T_I));
        return e;
    }
    return operand_vec(c, in, k, n, T_I);
}
/* The atomics: on memory (raw, structured, groupshared) or on an image. A
 * signed min or max on memory (uint words) is a compare-and-swap loop. */
static void atomic(ctx *c, const dxbc_inst *in) {
    uint32_t op = in->opcode;
    int imm = op >= DXBC_IMM_ATOMIC_IADD;          /* returns the old value */
    const char *fn;
    int signed_ = 0;
    switch (op) {
    case DXBC_ATOMIC_AND: case DXBC_IMM_ATOMIC_AND: fn = "atomicAnd"; break;
    case DXBC_ATOMIC_OR: case DXBC_IMM_ATOMIC_OR: fn = "atomicOr"; break;
    case DXBC_ATOMIC_XOR: case DXBC_IMM_ATOMIC_XOR: fn = "atomicXor"; break;
    case DXBC_ATOMIC_CMP_STORE: case DXBC_IMM_ATOMIC_CMP_EXCH: fn = "atomicCompSwap"; break;
    case DXBC_ATOMIC_IADD: case DXBC_IMM_ATOMIC_IADD: fn = "atomicAdd"; break;
    case DXBC_ATOMIC_IMAX: case DXBC_IMM_ATOMIC_IMAX: fn = "atomicMax", signed_ = 1; break;
    case DXBC_ATOMIC_IMIN: case DXBC_IMM_ATOMIC_IMIN: fn = "atomicMin", signed_ = 1; break;
    case DXBC_ATOMIC_UMAX: case DXBC_IMM_ATOMIC_UMAX: fn = "atomicMax"; break;
    case DXBC_ATOMIC_UMIN: case DXBC_IMM_ATOMIC_UMIN: fn = "atomicMin"; break;
    default: fn = "atomicExchange";
    }
    int target = imm ? 1 : 0, addr = target + 1, val = addr + 1, cas = !strcmp(fn, "atomicCompSwap");
    line(c, "{");
    c->depth++;
    const dxbc_operand *tg = &in->op[target];
    if (tg->type == DXBC_OT_UAV && tg->idx[0].imm < 64 && c->u[tg->idx[0].imm].kind == K_TYPED) {
        int dim, ty;
        const char *img = image_of(c, in, target, &dim, &ty);
        const char *at = image_coord(c, in, addr, dim);
        int vty = ty == T_I ? T_I : T_U;           /* an int image takes ints (and is signed), a uint one uints */
        const char *v1 = operand_value(c, in, val, 0, vty), *v2 = cas ? operand_value(c, in, val + 1, 0, vty) : NULL;
        char ifn[32];
        snprintf(ifn, sizeof ifn, "image%c%s", fn[0] - 32, fn + 1);          /* atomicAdd: imageAtomicAdd */
        if (v2) line(c, "uint old = uint(%s(%s, %s, %s, %s));", ifn, img, at, v1, v2);
        else line(c, "uint old = uint(%s(%s, %s, %s));", ifn, img, at, v1);
    } else {
        uint32_t stride;
        const char *m = mem_of(c, in, target, &stride);
        line(c, "uint a = %s;", mem_addr(c, in, addr, -1, stride));
        const char *v1 = operand_value(c, in, val, 0, signed_ ? T_I : T_U);
        if (signed_) {
            line(c, "uint old = %s[a];", m);
            line(c, "while (true) { uint prev = atomicCompSwap(%s[a], old, uint(%s(int(old), %s))); if (prev == old) break; old = prev; }",
                 m, fn[6] == 'M' && fn[7] == 'a' ? "max" : "min", v1);
        } else if (cas) line(c, "uint old = atomicCompSwap(%s[a], %s, %s);", m, v1, operand_value(c, in, val + 1, 0, T_U));
        else line(c, "uint old = %s(%s[a], %s);", fn, m, v1);
    }
    if (imm) {
        int comps[4], n = dest_comps(&in->op[0], comps);
        char vals[4][512];
        for (int i = 0; i < n; i++) snprintf(vals[i], 512, "old");
        write_dest(c, in, 0, comps, n, vals);
    }
    c->depth--;
    line(c, "}");
}

/* ---- the declarations, read first ---- */
static void declare(ctx *c, const dxbc_inst *in) {
    const dxbc_operand *op = &in->op[0];
    uint32_t r = op->dims ? op->idx[0].imm : 0;
    switch (in->opcode) {
    case DXBC_DCL_TEMPS: c->ntemps = (int)in->dcl[0]; break;
    case DXBC_DCL_INDEXABLE_TEMP:
        if (in->dcl[0] < 32) c->x[in->dcl[0]].size = in->dcl[1], c->x[in->dcl[0]].on = 1;
        break;
    case DXBC_CUSTOMDATA: if (in->dcl[0] == 3) c->icb = in->data, c->nicb = in->ndata / 4; break;
    case DXBC_DCL_CONSTANT_BUFFER: if (r < 16) c->cb_size[r] = op->idx[1].imm ? op->idx[1].imm : 4096, c->out->cbs |= (uint16_t)(1u << r); break;
    case DXBC_DCL_SAMPLER: if (r < 16) c->s_cmp[r] = (in->controls & 3) == 1; break;
    case DXBC_DCL_RESOURCE:
        if (r < 128) {
            c->t[r].dim = (uint8_t)(in->controls & 31), c->t[r].kind = K_TYPED;
            c->t[r].ret = (uint8_t)(in->ret_token & 15), c->t[r].ms = (uint8_t)(in->controls >> 5 & 0x7F);
        }
        break;
    case DXBC_DCL_RESOURCE_RAW: if (r < 128) c->t[r].kind = K_RAW, c->t[r].dim = 11; break;
    case DXBC_DCL_RESOURCE_STRUCTURED: if (r < 128) c->t[r].kind = K_STRUCT, c->t[r].dim = 12, c->t[r].stride = in->dcl[0]; break;
    case DXBC_DCL_UAV_TYPED:
        if (r < 64) c->u[r].kind = K_TYPED, c->u[r].dim = (uint8_t)(in->controls & 31), c->u[r].ret = (uint8_t)(in->ret_token & 15);
        break;
    case DXBC_DCL_UAV_RAW: if (r < 64) c->u[r].kind = K_RAW; break;
    case DXBC_DCL_UAV_STRUCTURED: if (r < 64) c->u[r].kind = K_STRUCT, c->u[r].stride = in->dcl[0]; break;
    case DXBC_DCL_TGSM_RAW: if (r < 32) c->g[r].on = 1, c->g[r].words = in->dcl[0] / 4; break;
    case DXBC_DCL_TGSM_STRUCTURED: if (r < 32) c->g[r].on = 1, c->g[r].stride = in->dcl[0], c->g[r].words = in->dcl[0] / 4 * in->dcl[1]; break;
    case DXBC_DCL_INPUT: case DXBC_DCL_INPUT_SGV: case DXBC_DCL_INPUT_SIV:
    case DXBC_DCL_INPUT_PS: case DXBC_DCL_INPUT_PS_SGV: case DXBC_DCL_INPUT_PS_SIV: {
        if (op->type != DXBC_OT_INPUT) break;      /* vThreadID and the like: no register */
        uint32_t reg = op->dims == 2 ? op->idx[1].imm : op->idx[0].imm;
        if (op->dims == 2 && (int)op->idx[0].imm > c->gs_verts) c->gs_verts = (int)op->idx[0].imm;
        if (reg < 64) {
            c->in_dcl[reg] |= op->mask;
            if (in->opcode >= DXBC_DCL_INPUT_PS) c->interp[reg] = (uint8_t)(in->controls & 15);
            if ((int)reg + 1 > c->nv) c->nv = (int)reg + 1;
        }
        break;
    }
    case DXBC_DCL_OUTPUT: case DXBC_DCL_OUTPUT_SGV: case DXBC_DCL_OUTPUT_SIV:
        if (op->type == DXBC_OT_DEPTH || op->type == DXBC_OT_DEPTH_GE || op->type == DXBC_OT_DEPTH_LE) c->depth_out = 1;
        else if (op->type == DXBC_OT_COVERAGE_OUT) c->mask_out = 1;
        else if (op->type == DXBC_OT_OUTPUT && r < 64) {
            c->out_dcl[r] |= op->mask;
            if ((int)r + 1 > c->no) c->no = (int)r + 1;
        }
        break;
    case DXBC_DCL_GS_INPUT_PRIMITIVE: c->in_prim = (int)(in->controls & 63); break;
    case DXBC_DCL_GS_OUTPUT_TOPOLOGY: c->out_topo = (int)(in->controls & 127); break;
    case DXBC_DCL_MAX_OUTPUT_VERTEX_COUNT: c->maxout = (int)in->dcl[0]; break;
    case DXBC_DCL_GS_INSTANCE_COUNT: c->instances = (int)in->dcl[0]; break;
    case DXBC_DCL_THREAD_GROUP: for (int i = 0; i < 3; i++) c->out->threads[i] = in->dcl[i]; break;
    }
}

/* ---- the stages' ends: inputs into v[], o[] into the outputs ---- */
static const char *type_vec(uint32_t comptype) { return comptype == 1 ? "uvec4" : comptype == 2 ? "ivec4" : "vec4"; }
static const char *bits_of(ctx *c, const char *v, uint32_t comptype) {
    char *e = tmp(c);
    if (comptype == 1) snprintf(e, 512, "%s", v);
    else if (comptype == 2) snprintf(e, 512, "uvec4(%s)", v);
    else snprintf(e, 512, "floatBitsToUint(%s)", v);
    return e;
}
static const char *from_bits(ctx *c, const char *v, uint32_t comptype) {
    char *e = tmp(c);
    if (comptype == 1) snprintf(e, 512, "%s", v);
    else if (comptype == 2) snprintf(e, 512, "ivec4(%s)", v);
    else snprintf(e, 512, "uintBitsToFloat(%s)", v);
    return e;
}
/* A signature element's components, from x: "xy" for one in .zw, and where they sit in the register. */
static void sig_comps(uint8_t mask, char *in_reg, char *from_x) {
    int n = 0;
    for (int i = 0; i < 4; i++) if (mask >> i & 1) in_reg[n] = g_xyzw[i], from_x[n] = g_xyzw[n], n++;
    in_reg[n] = from_x[n] = 0;
}
static int is_vertex_like(int type) { return type == DXBC_VS || type == DXBC_DS || type == DXBC_GS; }

static int ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) if ((*a | 32) != (*b | 32)) return 0;
    return !*a && !*b;
}
/* The input varying behind input register reg's component comp, its location and the component there. */
static int varying_of(ctx *c, uint32_t reg, int comp, int *at) {
    const dxbc_shader *s = c->sh;
    for (int i = 0; i < s->nin; i++) {
        const dxbc_sig *e = &s->in[i];
        if (e->reg != reg || !(e->mask >> comp & 1) || e->sysval) continue;
        int k = 0;
        for (int j = 0; j < comp; j++) k += e->mask >> j & 1;
        *at = k;
        return dxbc_glsl_location(e->name, e->index);
    }
    return -1;
}
static void interface(ctx *c, sb_t *pro, sb_t *epi) {
    const dxbc_shader *s = c->sh;
    sb_t *h = &c->head;
    int vk = !c->es;
    static const char *const pad[5] = { "", ", 0u, 0u, 0u", ", 0u, 0u", ", 0u", "" };
    /* inputs into v[] */
    for (int i = 0; s->type != DXBC_CS && i < s->nin; i++) {
        const dxbc_sig *e = &s->in[i];
        if (e->reg >= 64 || !(c->in_dcl[e->reg] & e->mask)) continue;
        char reg[5], fx[5], nm[24];
        sig_comps(e->mask, reg, fx);
        if (s->type == DXBC_VS) {
            if (e->sysval == 6) put(pro, "  v[%u].x = uint(%s);\n", e->reg, vk ? "gl_VertexIndex" : "gl_VertexID");
            else if (e->sysval == 8) put(pro, "  v[%u].x = uint(%s);\n", e->reg, vk ? "gl_InstanceIndex - gl_BaseInstance" : "gl_InstanceID");
            else if (!e->sysval) {                 /* an attribute: its location is its register */
                snprintf(nm, sizeof nm, "a%u", e->reg);
                put(h, "layout(location = %u) in %s %s;\n", e->reg, type_vec(e->comptype), nm);
                if (e->reg < 32 && (c->o->in_bgra >> e->reg & 1)) strcat(nm, ".zyxw");
                put(pro, "  v[%u] = %s;\n", e->reg, bits_of(c, nm, e->comptype));
            } else fail(c, "vertex input system value %u is not translated", e->sysval);
            continue;
        }
        int gs = s->type == DXBC_GS;
        if (!e->sysval || (gs && e->sysval == 1)) {
            int loc = gs && e->sysval == 1 ? 31 : dxbc_glsl_location(e->name, e->index);
            if (loc < 0) { fail(c, "more than 31 semantics between stages"); return; }
            if (gs) {
                put(h, "layout(location = %d) in %s vin%d[];\n", loc, type_vec(e->comptype), loc);
                snprintf(nm, sizeof nm, "vin%d[k]", loc);
                put(pro, "  for (int k = 0; k < %d; k++) v[k][%u].%s = (%s).%s;\n", c->gs_verts, e->reg, reg, bits_of(c, nm, e->comptype), fx);
            } else {
                static const char *const im[] = { "", "flat ", "", "centroid ", "noperspective ", "noperspective centroid ",
                                                  "sample ", "noperspective sample " };
                const char *q = im[c->interp[e->reg] & 7];
                if (c->es && strstr(q, "noperspective")) q = strstr(q, "centroid") ? "centroid " : strstr(q, "sample") ? "sample " : "";
                if (e->comptype != 3) q = "flat ";
                put(h, "layout(location = %d) %sin %s vin%d;\n", loc, q, type_vec(e->comptype), loc);
                snprintf(nm, sizeof nm, "vin%d", loc);
                put(pro, "  v[%u].%s = (%s).%s;\n", e->reg, reg, bits_of(c, nm, e->comptype), fx);
            }
        } else if (gs) {
            if (e->sysval == 7) put(pro, "  for (int k = 0; k < %d; k++) v[k][%u].%c = uint(gl_PrimitiveIDIn);\n", c->gs_verts, e->reg, reg[0]);
            else fail(c, "geometry input system value %u is not translated", e->sysval);
        } else if (e->sysval == 1) put(pro, "  v[%u] = floatBitsToUint(vec4(gl_FragCoord.xyz, 1.0 / gl_FragCoord.w));\n", e->reg);
        else if (e->sysval == 9) put(pro, "  v[%u].%c = gl_FrontFacing ? 0xFFFFFFFFu : 0u;\n", e->reg, reg[0]);
        else if (e->sysval == 10) put(pro, "  v[%u].%c = uint(gl_SampleID);\n", e->reg, reg[0]);
        else if (e->sysval == 7) put(pro, "  v[%u].%c = uint(gl_PrimitiveID);\n", e->reg, reg[0]);
        else if (e->sysval == 4) put(pro, "  v[%u].%c = uint(gl_Layer);\n", e->reg, reg[0]);
        else if (e->sysval == 5) put(pro, "  v[%u].%c = uint(gl_ViewportIndex);\n", e->reg, reg[0]);
        else fail(c, "pixel input system value %u is not translated", e->sysval);
    }
    /* o[] into the outputs */
    if (is_vertex_like(s->type)) {
        for (int i = 0; i < s->nout; i++) {
            const dxbc_sig *e = &s->out[i];
            if (e->reg >= 64 || (s->type == DXBC_GS && e->stream)) continue;          /* only stream 0 is drawn */
            char reg[5], fx[5], from[64];
            sig_comps(e->mask, reg, fx);
            if (e->sysval == 1) {
                if (c->o->feeds_gs && s->type != DXBC_GS) {
                    put(h, "layout(location = 31) out vec4 vout31;\n");
                    put(epi, "  vout31 = uintBitsToFloat(o[%u]);\n", e->reg);
                }
                put(epi, "  { vec4 p = uintBitsToFloat(o[%u]);%s%s gl_Position = p; }\n", e->reg,
                    c->o->flip_y ? " p.y = -p.y;" : "", c->o->z_minus1 ? " p.z = 2.0 * p.z - p.w;" : "");
            } else if (e->sysval == 4) put(epi, "  gl_Layer = int(o[%u].%c);\n", e->reg, reg[0]);
            else if (e->sysval == 5) put(epi, "  gl_ViewportIndex = int(o[%u].%c);\n", e->reg, reg[0]);
            else if (e->sysval == 2 || e->sysval == 3) {
                if (c->es) continue;                   /* EXT_clip_cull_distance: not asked for */
                for (int k = 0; reg[k]; k++)
                    put(epi, "  gl_%sDistance[%u] = uintBitsToFloat(o[%u].%c);\n", e->sysval == 2 ? "Clip" : "Cull",
                        e->index * 4 + (unsigned)k, e->reg, reg[k]);
            } else if (!e->sysval) {
                int loc = dxbc_glsl_location(e->name, e->index);
                if (loc < 0) { fail(c, "more than 31 semantics between stages"); return; }
                put(h, "layout(location = %d) %sout %s vout%d;\n", loc, e->comptype != 3 ? "flat " : "", type_vec(e->comptype), loc);
                snprintf(from, sizeof from, "uvec4(o[%u].%s%s)", e->reg, reg, pad[strlen(reg)]);
                put(epi, "  vout%d = %s;\n", loc, from_bits(c, from, e->comptype));
            }
        }
    } else if (s->type == DXBC_PS) {
        for (int i = 0; i < s->nout; i++) {
            const dxbc_sig *e = &s->out[i];
            if (!(e->sysval == 64 || ieq(e->name, "SV_Target")) || e->reg >= 8) continue;
            put(h, "layout(location = %u) out %s f%u;\n", e->reg, type_vec(e->comptype), e->reg);
            char from[32];
            snprintf(from, sizeof from, "o[%u]", e->reg);
            put(epi, "  f%u = %s;\n", e->reg, from_bits(c, from, e->comptype));
        }
        if (c->depth_out) put(epi, "  gl_FragDepth = uintBitsToFloat(o_depth);\n");
        if (c->mask_out) put(epi, "  gl_SampleMask[0] = int(o_mask);\n");
    }
}

/* ---- the instructions ---- */
static void inst(ctx *c, const dxbc_inst *in) {
    uint32_t op = in->opcode;
    switch (op) {
    /* float arithmetic */
    case DXBC_ADD: alu(c, in, T_F, T_F, "$1 + $2"); break;
    case DXBC_MUL: alu(c, in, T_F, T_F, "$1 * $2"); break;
    case DXBC_DIV: alu(c, in, T_F, T_F, "$1 / $2"); break;
    case DXBC_MAD: alu(c, in, T_F, T_F, "$1 * $2 + $3"); break;
    case DXBC_MIN: alu(c, in, T_F, T_F, "min($1, $2)"); break;
    case DXBC_MAX: alu(c, in, T_F, T_F, "max($1, $2)"); break;
    case DXBC_EXP: alu(c, in, T_F, T_F, "exp2($1)"); break;
    case DXBC_LOG: alu(c, in, T_F, T_F, "log2($1)"); break;
    case DXBC_SQRT: alu(c, in, T_F, T_F, "sqrt($1)"); break;
    case DXBC_RSQ: alu(c, in, T_F, T_F, "inversesqrt($1)"); break;
    case DXBC_RCP: alu(c, in, T_F, T_F, "(1.0 / $1)"); break;
    case DXBC_FRC: alu(c, in, T_F, T_F, "fract($1)"); break;
    case DXBC_ROUND_NE: alu(c, in, T_F, T_F, "roundEven($1)"); break;
    case DXBC_ROUND_NI: alu(c, in, T_F, T_F, "floor($1)"); break;
    case DXBC_ROUND_PI: alu(c, in, T_F, T_F, "ceil($1)"); break;
    case DXBC_ROUND_Z: alu(c, in, T_F, T_F, "trunc($1)"); break;
    case DXBC_DERIV_RTX: alu(c, in, T_F, T_F, "dFdx($1)"); break;
    case DXBC_DERIV_RTY: alu(c, in, T_F, T_F, "dFdy($1)"); break;
    case DXBC_DERIV_RTX_COARSE: alu(c, in, T_F, T_F, c->es ? "dFdx($1)" : "dFdxCoarse($1)"); break;
    case DXBC_DERIV_RTX_FINE: alu(c, in, T_F, T_F, c->es ? "dFdx($1)" : "dFdxFine($1)"); break;
    case DXBC_DERIV_RTY_COARSE: alu(c, in, T_F, T_F, c->es ? "dFdy($1)" : "dFdyCoarse($1)"); break;
    case DXBC_DERIV_RTY_FINE: alu(c, in, T_F, T_F, c->es ? "dFdy($1)" : "dFdyFine($1)"); break;
    case DXBC_DP2: dot(c, in, 2); break;
    case DXBC_DP3: dot(c, in, 3); break;
    case DXBC_DP4: dot(c, in, 4); break;
    case DXBC_SINCOS: alu2(c, in, T_F, T_F, "sin($1)", "cos($1)", 2); break;
    case DXBC_EQ: compare(c, in, T_F, "=="); break;
    case DXBC_NE: compare(c, in, T_F, "!="); break;
    case DXBC_LT: compare(c, in, T_F, "<"); break;
    case DXBC_GE: compare(c, in, T_F, ">="); break;
    case DXBC_MOV: {
        int f = in->saturate || in->op[1].mod;     /* a modifier or saturate makes it a float move */
        alu(c, in, f ? T_F : T_U, f ? T_F : T_U, "$1");
        break;
    }
    case DXBC_MOVC: {
        int f = in->saturate || in->op[2].mod || in->op[3].mod;
        /* the condition is read as bits whatever the others are */
        int comps[4], n = dest_comps(&in->op[0], comps);
        if (!n) break;
        line(c, "{");
        c->depth++;
        char names[4][512];
        for (int i = 0; i < n; i++) {
            char e[1024];
            snprintf(e, sizeof e, "(%s != 0u ? %s : %s)", operand_value(c, in, 1, comps[i], T_U),
                     operand_value(c, in, 2, comps[i], f ? T_F : T_U), operand_value(c, in, 3, comps[i], f ? T_F : T_U));
            line(c, "uint t%d = %s;", i, to_bits(c, e, f ? T_F : T_U, in->saturate));
            snprintf(names[i], 512, "t%d", i);
        }
        write_dest(c, in, 0, comps, n, names);
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_SWAPC: {                              /* swapc d0, d1, cond, a, b: d0 = cond ? b : a, d1 = cond ? a : b */
        line(c, "{");
        c->depth++;
        char names[2][4][512];
        int comps[2][4], n[2];
        for (int d = 0; d < 2; d++) {
            n[d] = dest_comps(&in->op[d], comps[d]);
            for (int i = 0; i < n[d]; i++) {
                const char *cc = operand_value(c, in, 2, comps[d][i], T_U);
                const char *a = operand_value(c, in, 3, comps[d][i], T_U), *b = operand_value(c, in, 4, comps[d][i], T_U);
                line(c, "uint t%d_%d = %s != 0u ? %s : %s;", d, i, cc, d ? a : b, d ? b : a);
                snprintf(names[d][i], 512, "t%d_%d", d, i);
            }
        }
        for (int d = 0; d < 2; d++) write_dest(c, in, d, comps[d], n[d], names[d]);
        c->depth--;
        line(c, "}");
        break;
    }
    /* integers */
    case DXBC_IADD: alu(c, in, T_U, T_U, "$1 + $2"); break;
    case DXBC_INEG: alu(c, in, T_I, T_I, "-$1"); break;
    case DXBC_IMAD: alu(c, in, T_I, T_I, "$1 * $2 + $3"); break;
    case DXBC_UMAD: alu(c, in, T_U, T_U, "$1 * $2 + $3"); break;
    case DXBC_IMAX: alu(c, in, T_I, T_I, "max($1, $2)"); break;
    case DXBC_IMIN: alu(c, in, T_I, T_I, "min($1, $2)"); break;
    case DXBC_UMAX: alu(c, in, T_U, T_U, "max($1, $2)"); break;
    case DXBC_UMIN: alu(c, in, T_U, T_U, "min($1, $2)"); break;
    case DXBC_AND: alu(c, in, T_U, T_U, "($1 & $2)"); break;
    case DXBC_OR: alu(c, in, T_U, T_U, "($1 | $2)"); break;
    case DXBC_XOR: alu(c, in, T_U, T_U, "($1 ^ $2)"); break;
    case DXBC_NOT: alu(c, in, T_U, T_U, "(~$1)"); break;
    case DXBC_ISHL: alu(c, in, T_U, T_U, "($1 << ($2 & 31u))"); break;
    case DXBC_USHR: alu(c, in, T_U, T_U, "($1 >> ($2 & 31u))"); break;
    case DXBC_ISHR: alu(c, in, T_I, T_I, "($1 >> ($2 & 31))"); break;
    case DXBC_ITOF: alu(c, in, T_I, T_F, "float($1)"); break;
    case DXBC_UTOF: alu(c, in, T_U, T_F, "float($1)"); break;
    case DXBC_FTOI: alu(c, in, T_F, T_I, "int($1)"); break;
    case DXBC_FTOU: alu(c, in, T_F, T_U, "uint(max($1, 0.0))"); break;
    case DXBC_IEQ: compare(c, in, T_U, "=="); break;
    case DXBC_INE: compare(c, in, T_U, "!="); break;
    case DXBC_IGE: compare(c, in, T_I, ">="); break;
    case DXBC_ILT: compare(c, in, T_I, "<"); break;
    case DXBC_UGE: compare(c, in, T_U, ">="); break;
    case DXBC_ULT: compare(c, in, T_U, "<"); break;
    case DXBC_UDIV: alu2(c, in, T_U, T_U, in->op[0].type == DXBC_OT_NULL ? NULL : "($2 == 0u ? 0xFFFFFFFFu : $1 / $2)",
                         in->op[1].type == DXBC_OT_NULL ? NULL : "($2 == 0u ? 0xFFFFFFFFu : $1 % $2)", 2); break;
    case DXBC_IMUL: case DXBC_UMUL: {                    /* imul hi, lo, a, b: the high half by the extended multiply */
        int ty = op == DXBC_IMUL ? T_I : T_U;
        if (in->op[0].type == DXBC_OT_NULL) { alu2(c, in, ty, ty, NULL, "$1 * $2", 2); break; }
        int comps[2][4], n[2];
        n[0] = dest_comps(&in->op[0], comps[0]), n[1] = dest_comps(&in->op[1], comps[1]);
        line(c, "{");
        c->depth++;
        char names[2][4][512];
        for (int d = 0; d < 2; d++)
            for (int i = 0; i < n[d]; i++) {
                const char *a = operand_value(c, in, 2, comps[d][i], ty), *b = operand_value(c, in, 3, comps[d][i], ty);
                if (ty == T_I) line(c, "int h%d_%d, l%d_%d; imulExtended(%s, %s, h%d_%d, l%d_%d);", d, i, d, i, a, b, d, i, d, i);
                else line(c, "uint h%d_%d, l%d_%d; umulExtended(%s, %s, h%d_%d, l%d_%d);", d, i, d, i, a, b, d, i, d, i);
                snprintf(names[d][i], 512, "uint(%c%d_%d)", d ? 'l' : 'h', d, i);
            }
        for (int d = 0; d < 2; d++) write_dest(c, in, d, comps[d], n[d], names[d]);
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_UADDC: alu2(c, in, T_U, T_U, "$1 + $2", "($1 + $2 < $1 ? 1u : 0u)", 2); break;
    case DXBC_USUBB: alu2(c, in, T_U, T_U, "$1 - $2", "($1 < $2 ? 1u : 0u)", 2); break;
    case DXBC_COUNTBITS: alu(c, in, T_U, T_U, "uint(bitCount($1))"); break;
    case DXBC_FIRSTBIT_LO: alu(c, in, T_U, T_U, "uint(findLSB($1))"); break;
    case DXBC_FIRSTBIT_HI: alu(c, in, T_U, T_U, "($1 == 0u ? 0xFFFFFFFFu : uint(31 - findMSB($1)))"); break;
    case DXBC_FIRSTBIT_SHI: alu(c, in, T_I, T_U, "(findMSB($1) < 0 ? 0xFFFFFFFFu : uint(31 - findMSB($1)))"); break;
    case DXBC_BFREV: alu(c, in, T_U, T_U, "bitfieldReverse($1)"); break;
    case DXBC_UBFE: alu(c, in, T_U, T_U, "(($1 & 31u) == 0u ? 0u : ($2 & 31u) + ($1 & 31u) < 32u ? bitfieldExtract($3, int($2 & 31u), int($1 & 31u)) : $3 >> ($2 & 31u))"); break;
    case DXBC_IBFE: alu(c, in, T_U, T_U, "(($1 & 31u) == 0u ? 0u : ($2 & 31u) + ($1 & 31u) < 32u ? uint(bitfieldExtract(int($3), int($2 & 31u), int($1 & 31u))) : uint(int($3) >> int($2 & 31u)))"); break;
    case DXBC_BFI: alu(c, in, T_U, T_U, "bitfieldInsert($4, $3, int($2 & 31u), int(min($1 & 31u, 32u - ($2 & 31u))))"); break;
    case DXBC_F32TOF16: alu(c, in, T_F, T_U, "(packHalf2x16(vec2($1, 0.0)) & 0xFFFFu)"); break;
    case DXBC_F16TOF32: alu(c, in, T_U, T_F, "unpackHalf2x16($1).x"); break;
    /* flow control */
    case DXBC_IF: line(c, "if (%s %s 0u) {", operand_value(c, in, 0, 0, T_U), in->test_nz ? "!=" : "=="); c->depth++; break;
    case DXBC_ELSE: c->depth--; line(c, "} else {"); c->depth++; break;
    case DXBC_ENDIF: case DXBC_ENDLOOP: c->depth--; line(c, "}"); break;
    case DXBC_LOOP: line(c, "while (true) {"); c->depth++; break;
    case DXBC_BREAK: line(c, "break;"); break;
    case DXBC_BREAKC: line(c, "if (%s %s 0u) break;", operand_value(c, in, 0, 0, T_U), in->test_nz ? "!=" : "=="); break;
    case DXBC_CONTINUE: line(c, "continue;"); break;
    case DXBC_CONTINUEC: line(c, "if (%s %s 0u) continue;", operand_value(c, in, 0, 0, T_U), in->test_nz ? "!=" : "=="); break;
    case DXBC_SWITCH: line(c, "switch (int(%s)) {", operand_value(c, in, 0, 0, T_U)); c->depth++; break;
    case DXBC_CASE: line(c, "case %d:", (int32_t)in->op[0].imm[0]); c->after_case = 1; break;
    case DXBC_DEFAULT: line(c, "default:"); c->after_case = 1; break;
    case DXBC_ENDSWITCH: if (c->after_case) line(c, "break;"); c->depth--; line(c, "}"); break;
    case DXBC_RET: line(c, "return;"); break;
    case DXBC_RETC: line(c, "if (%s %s 0u) return;", operand_value(c, in, 0, 0, T_U), in->test_nz ? "!=" : "=="); break;
    case DXBC_DISCARD: line(c, "if (%s %s 0u) discard;", operand_value(c, in, 0, 0, T_U), in->test_nz ? "!=" : "=="); break;
    case DXBC_LABEL:
        c->depth = 0;
        put(&c->code, "}\nvoid sub%u() {\n", in->op[0].idx[0].imm);
        break;
    case DXBC_CALL: line(c, "sub%u();", in->op[0].idx[0].imm); break;
    case DXBC_CALLC: line(c, "if (%s %s 0u) sub%u();", operand_value(c, in, 0, 0, T_U), in->test_nz ? "!=" : "==", in->op[1].idx[0].imm); break;
    case DXBC_NOP: break;
    /* geometry */
    case DXBC_EMIT: case DXBC_EMIT_STREAM: case DXBC_EMITTHENCUT: case DXBC_EMITTHENCUT_STREAM: {
        int stream = op == DXBC_EMIT_STREAM || op == DXBC_EMITTHENCUT_STREAM ? (int)in->op[0].idx[0].imm : 0;
        if (stream) break;                             /* only stream 0 is drawn */
        line(c, "epilogue();");
        line(c, "EmitVertex();");
        if (op == DXBC_EMITTHENCUT || op == DXBC_EMITTHENCUT_STREAM) line(c, "EndPrimitive();");
        break;
    }
    case DXBC_CUT: case DXBC_CUT_STREAM:
        if (op == DXBC_CUT || !in->op[0].idx[0].imm) line(c, "EndPrimitive();");
        break;
    /* textures */
    case DXBC_SAMPLE: case DXBC_SAMPLE_B: case DXBC_SAMPLE_L: case DXBC_SAMPLE_D: case DXBC_SAMPLE_C: case DXBC_SAMPLE_C_LZ:
        sample(c, in);
        break;
    case DXBC_LD: case DXBC_LD_MS: fetch(c, in); break;
    case DXBC_RESINFO: resinfo(c, in); break;
    case DXBC_GATHER4: case DXBC_GATHER4_C: case DXBC_GATHER4_PO: case DXBC_GATHER4_PO_C: {
        int po = op == DXBC_GATHER4_PO || op == DXBC_GATHER4_PO_C, cmp = op == DXBC_GATHER4_C || op == DXBC_GATHER4_PO_C;
        int resk = po ? 3 : 2, smpk = resk + 1;
        uint32_t t = in->op[resk].idx[0].imm, s = in->op[smpk].idx[0].imm;
        int dim = c->t[t < 128 ? t : 0].dim, rty = cmp ? T_F : res_ret(c->t[t < 128 ? t : 0].ret);
        const char *tx = pair(c, t, s, cmp);
        const char *coord = operand_vec(c, in, 1, coord_count(dim), T_F);
        char e[1024], offs[600] = "";
        if (po) snprintf(offs, sizeof offs, ", %s", operand_vec(c, in, 2, 2, T_I));
        else if (in->has_offset) snprintf(offs, sizeof offs, ", %s", offset_arg(c, in, dim));
        const char *fn = offs[0] ? "textureGatherOffset" : "textureGather";
        if (cmp) snprintf(e, sizeof e, "%s(%s, %s, %s%s)", fn, tx, coord, operand_value(c, in, smpk + 1, 0, T_F), offs);
        else snprintf(e, sizeof e, "%s(%s, %s%s, %d)", fn, tx, coord, offs, in->op[smpk].ncomp == 4 ? src_comp(&in->op[smpk], 0) : 0);
        line(c, "{");
        c->depth++;
        line(c, "%s res = %s;", vec4_of(rty), e);
        write_tex(c, in, resk, rty, "res");
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_LOD: {
        uint32_t t = in->op[2].idx[0].imm, s = in->op[3].idx[0].imm;
        if (c->es) { fail(c, "lod: no textureQueryLod in OpenGL ES"); break; }
        int dim = c->t[t < 128 ? t : 0].dim;
        const char *tx = pair(c, t, s, 0);
        line(c, "{");
        c->depth++;
        line(c, "vec4 res = vec4(textureQueryLod(%s, %s), 0.0, 0.0);", tx, operand_vec(c, in, 1, grad_count(dim), T_F));
        write_tex(c, in, 2, T_F, "res");
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_SAMPLE_INFO: {
        uint32_t t = in->op[1].idx[0].imm;
        const char *n = "1";
        char e[256];
        if (in->op[1].type == DXBC_OT_RESOURCE && t < 128 && !c->es) {
            snprintf(e, sizeof e, "textureSamples(%s)", pair(c, t, 0xFF, 0));
            n = e;
        } else if (in->op[1].type == DXBC_OT_RASTERIZER) n = "1";        /* the backends draw one sample a pixel so far */
        int comps[4], m = dest_comps(&in->op[0], comps);
        char vals[4][512];
        for (int i = 0; i < m; i++) {
            char v[300];
            snprintf(v, sizeof v, "%s(%s)", (in->controls & 1) ? "uint" : "float", n);
            snprintf(vals[i], 512, "%s", to_bits(c, v, (in->controls & 1) ? T_U : T_F, 0));
        }
        write_dest(c, in, 0, comps, m, vals);
        break;
    }
    case DXBC_SAMPLE_POS: {                            /* Direct3D's standard sample positions, by count */
        line(c, "{");
        c->depth++;
        const char *count = "1";
        char e[256];
        uint32_t t = in->op[1].idx[0].imm;
        if (in->op[1].type == DXBC_OT_RESOURCE && t < 128 && !c->es) snprintf(e, sizeof e, "textureSamples(%s)", pair(c, t, 0xFF, 0)), count = e;
        /* (the rasterizer's: one sample a pixel so far) */
        line(c, "int n = %s, i = int(%s);", count, operand_value(c, in, 2, 0, T_U));
        line(c, "const vec2 p2[2] = vec2[2](vec2(4.0, 4.0), vec2(-4.0, -4.0));");
        line(c, "const vec2 p4[4] = vec2[4](vec2(-2.0, -6.0), vec2(6.0, -2.0), vec2(-6.0, 2.0), vec2(2.0, 6.0));");
        line(c, "const vec2 p8[8] = vec2[8](vec2(1.0, -3.0), vec2(-1.0, 3.0), vec2(5.0, 1.0), vec2(-3.0, -5.0), vec2(-5.0, 5.0), vec2(-7.0, -1.0), vec2(3.0, 7.0), vec2(7.0, -7.0));");
        line(c, "vec2 q = n == 2 && i < 2 ? p2[i] : n == 4 && i < 4 ? p4[i] : n == 8 && i < 8 ? p8[i] : vec2(0.0);");
        line(c, "vec4 res = vec4(q / 16.0, 0.0, 0.0);");
        write_tex(c, in, 1, T_F, "res");
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_BUFINFO: {
        uint32_t t = in->op[1].idx[0].imm;
        int comps[4], m = dest_comps(&in->op[0], comps);
        char vals[4][512], e[300];
        if (in->op[1].type == DXBC_OT_RESOURCE && t < 128 && c->t[t].kind == K_TYPED) snprintf(e, sizeof e, "uint(textureSize(%s))", pair(c, t, 0xFF, 0));
        else {
            uint32_t stride;
            const char *mm = mem_of(c, in, 1, &stride);
            if (stride) snprintf(e, sizeof e, "uint(%s.length()) * 4u / %uu", mm, stride);
            else snprintf(e, sizeof e, "uint(%s.length()) * 4u", mm);
        }
        for (int i = 0; i < m; i++) snprintf(vals[i], 512, "%s", e);
        write_dest(c, in, 0, comps, m, vals);
        break;
    }
    case DXBC_EVAL_CENTROID: case DXBC_EVAL_SAMPLE_INDEX: case DXBC_EVAL_SNAPPED: {
        /* interpolateAt* take the input varying itself, not v[]: the one behind each component */
        if (in->op[1].type != DXBC_OT_INPUT) { fail(c, "an evaluation of operand type %u", in->op[1].type); break; }
        int comps[4], n = dest_comps(&in->op[0], comps);
        char where[300] = "";
        if (op == DXBC_EVAL_SAMPLE_INDEX) snprintf(where, sizeof where, ", int(%s)", operand_value(c, in, 2, 0, T_U));
        else if (op == DXBC_EVAL_SNAPPED)          /* four-bit signed sixteenths of a pixel */
            snprintf(where, sizeof where, ", vec2((ivec2(int(%s), int(%s)) << 28) >> 28) / 16.0",
                     operand_value(c, in, 2, 0, T_U), operand_value(c, in, 2, 1, T_U));
        const char *fn = op == DXBC_EVAL_CENTROID ? "interpolateAtCentroid" : op == DXBC_EVAL_SNAPPED ? "interpolateAtOffset" : "interpolateAtSample";
        line(c, "{");
        c->depth++;
        char names[4][512];
        for (int i = 0; i < n; i++) {
            int at, sc = src_comp(&in->op[1], comps[i]);
            int loc = varying_of(c, in->op[1].idx[0].imm, sc, &at);
            if (loc < 0) { fail(c, "an evaluation of an input that is not a varying"); break; }
            line(c, "uint t%d = floatBitsToUint(%s(vin%d%s).%c);", i, fn, loc, where, g_xyzw[at]);
            snprintf(names[i], 512, "t%d", i);
        }
        write_dest(c, in, 0, comps, n, names);
        c->depth--;
        line(c, "}");
        break;
    }
    /* storage */
    case DXBC_LD_RAW: mem_load(c, in, 0); break;
    case DXBC_LD_STRUCTURED: mem_load(c, in, 1); break;
    case DXBC_STORE_RAW: mem_store(c, in, 0); break;
    case DXBC_STORE_STRUCTURED: mem_store(c, in, 1); break;
    case DXBC_LD_UAV_TYPED: {
        int dim, ty;
        const char *img = image_of(c, in, 2, &dim, &ty);
        line(c, "{");
        c->depth++;
        line(c, "%s res = imageLoad(%s, %s);", vec4_of(ty), img, image_coord(c, in, 1, dim));
        write_tex(c, in, 2, ty, "res");
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_STORE_UAV_TYPED: {
        int dim, ty;
        const char *img = image_of(c, in, 0, &dim, &ty);
        line(c, "imageStore(%s, %s, %s);", img, image_coord(c, in, 1, dim), operand_vec(c, in, 2, 4, ty));
        break;
    }
    case DXBC_ATOMIC_AND: case DXBC_ATOMIC_OR: case DXBC_ATOMIC_XOR: case DXBC_ATOMIC_CMP_STORE: case DXBC_ATOMIC_IADD:
    case DXBC_ATOMIC_IMAX: case DXBC_ATOMIC_IMIN: case DXBC_ATOMIC_UMAX: case DXBC_ATOMIC_UMIN: case DXBC_IMM_ATOMIC_IADD:
    case DXBC_IMM_ATOMIC_AND: case DXBC_IMM_ATOMIC_OR: case DXBC_IMM_ATOMIC_XOR: case DXBC_IMM_ATOMIC_EXCH:
    case DXBC_IMM_ATOMIC_CMP_EXCH: case DXBC_IMM_ATOMIC_IMAX: case DXBC_IMM_ATOMIC_IMIN: case DXBC_IMM_ATOMIC_UMAX:
    case DXBC_IMM_ATOMIC_UMIN:
        atomic(c, in);
        break;
    case DXBC_IMM_ATOMIC_ALLOC: case DXBC_IMM_ATOMIC_CONSUME: {
        uint32_t u = in->op[1].idx[0].imm;
        int b = buf_index(c, 1, 0x80 | (u & 0x7F), 0);          /* the UAV's counter: a buffer of its own */
        int comps[4], m = dest_comps(&in->op[0], comps);
        char vals[4][512];
        line(c, "{");
        c->depth++;
        if (op == DXBC_IMM_ATOMIC_ALLOC) line(c, "uint old = atomicAdd(sb%d[0], 1u);", b);
        else line(c, "uint old = atomicAdd(sb%d[0], 0xFFFFFFFFu) - 1u;", b);
        for (int i = 0; i < m; i++) snprintf(vals[i], 512, "old");
        write_dest(c, in, 0, comps, m, vals);
        c->depth--;
        line(c, "}");
        break;
    }
    case DXBC_SYNC: {
        uint32_t f = in->controls;
        if (f & 8) line(c, "memoryBarrier();");
        else if (f & 4) line(c, "groupMemoryBarrier();");
        if (f & 2) line(c, "memoryBarrierShared();");
        if (f & 1) line(c, "barrier();");
        break;
    }
    case DXBC_DADD: dalu(c, in, D_D, T_U, T_U, "$1 + $2"); break;
    case DXBC_DMUL: dalu(c, in, D_D, T_U, T_U, "$1 * $2"); break;
    case DXBC_DDIV: dalu(c, in, D_D, T_U, T_U, "$1 / $2"); break;
    case DXBC_DMAX: dalu(c, in, D_D, T_U, T_U, "max($1, $2)"); break;
    case DXBC_DMIN: dalu(c, in, D_D, T_U, T_U, "min($1, $2)"); break;
    case DXBC_DFMA: dalu(c, in, D_D, T_U, T_U, "fma($1, $2, $3)"); break;
    case DXBC_DRCP: dalu(c, in, D_D, T_U, T_U, "(1.0LF / $1)"); break;
    case DXBC_DMOV: dalu(c, in, D_D, T_U, T_U, "$1"); break;
    case DXBC_DMOVC: dalu(c, in, D_D, T_U, T_U, "($1 != 0u ? $2 : $3)"); break;
    case DXBC_DEQ: dalu(c, in, D_32, T_U, T_U, "($1 == $2 ? 0xFFFFFFFFu : 0u)"); break;
    case DXBC_DNE: dalu(c, in, D_32, T_U, T_U, "($1 != $2 ? 0xFFFFFFFFu : 0u)"); break;
    case DXBC_DLT: dalu(c, in, D_32, T_U, T_U, "($1 < $2 ? 0xFFFFFFFFu : 0u)"); break;
    case DXBC_DGE: dalu(c, in, D_32, T_U, T_U, "($1 >= $2 ? 0xFFFFFFFFu : 0u)"); break;
    case DXBC_DTOF: dalu(c, in, D_32, T_U, T_F, "float($1)"); break;
    case DXBC_DTOI: dalu(c, in, D_32, T_U, T_I, "int($1)"); break;
    case DXBC_DTOU: dalu(c, in, D_32, T_U, T_U, "uint($1)"); break;
    case DXBC_FTOD: dalu(c, in, I32_D, T_F, T_U, "double($1)"); break;
    case DXBC_ITOD: dalu(c, in, I32_D, T_I, T_U, "double($1)"); break;
    case DXBC_UTOD: dalu(c, in, I32_D, T_U, T_U, "double($1)"); break;
    default: {
        const char *n = dxbc_opcode_name(op);
        if (op >= DXBC_DADD && op <= DXBC_FTOD) fail(c, "double precision (%s) is not translated", n ? n : "?");
        else if (op >= DXBC_DDIV && op <= DXBC_UTOD) fail(c, "double precision (%s) is not translated", n ? n : "?");
        else fail(c, "%s is not translated", n ? n : "an unknown instruction");
    }
    }
}

static int is_dcl(uint32_t op) {
    return (op >= DXBC_DCL_RESOURCE && op <= DXBC_DCL_GLOBAL_FLAGS) || op == DXBC_CUSTOMDATA ||
           (op >= DXBC_DCL_STREAM && op <= DXBC_DCL_RESOURCE_STRUCTURED) || op == DXBC_DCL_GS_INSTANCE_COUNT;
}

int dxbc_glsl(const dxbc_shader *s, const dxbc_glsl_opts *opts, dxbc_glsl_out *out) {
    memset(out, 0, sizeof *out);
    if (s->type == DXBC_HS || s->type == DXBC_DS) {
        snprintf(out->why, sizeof out->why, "%s shaders are not translated yet", s->type == DXBC_HS ? "hull" : "domain");
        return -1;
    }
    ctx *c = calloc(1, sizeof *c);
    if (!c) { snprintf(out->why, sizeof out->why, "out of memory"); return -1; }
    c->sh = s, c->o = opts, c->out = out, c->why = out->why, c->es = opts->lang == DXBC_GLSL_ES320;
    /* the declarations, and the labels */
    uint32_t labels[64];
    int nlabels = 0;
    for (size_t at = 0; at < s->ncode;) {
        dxbc_inst in;
        uint32_t n = dxbc_decode(s->code + at, s->ncode - at, &in);
        if (!n) { fail(c, "an instruction that cannot be decoded at dword %zu", at); break; }
        if (is_dcl(in.opcode)) declare(c, &in);
        if (in.opcode == DXBC_LABEL && nlabels < 64) labels[nlabels++] = in.op[0].idx[0].imm;
        if (in.opcode == DXBC_INTERFACE_CALL || in.opcode == DXBC_DCL_INTERFACE) fail(c, "interfaces (fcall) are not translated");
        at += n;
    }
    /* the body */
    put(&c->code, "void body() {\n");
    for (size_t at = 0; !c->fail && at < s->ncode;) {
        dxbc_inst in;
        uint32_t n = dxbc_decode(s->code + at, s->ncode - at, &in);
        if (!n) break;
        if (!is_dcl(in.opcode)) inst(c, &in);
        at += n;
    }
    put(&c->code, "}\n");
    /* the head */
    sb_t *h = &c->head;
    /* (the version and, for ES, the precisions go before all this at the end) */
    const char *set = c->es ? "" : "set = 0, ";
    if (s->type == DXBC_CS)
        put(h, "layout(local_size_x = %u, local_size_y = %u, local_size_z = %u) in;\n",
            out->threads[0] ? out->threads[0] : 1, out->threads[1] ? out->threads[1] : 1, out->threads[2] ? out->threads[2] : 1);
    if (s->type == DXBC_GS) {
        static const char *const ip[] = { "points", "points", "lines", "triangles", "points", "points", "lines_adjacency", "triangles_adjacency" };
        static const int nv[] = { 1, 1, 2, 3, 1, 1, 4, 6 };
        static const char *const ot[] = { "points", "points", "line_strip", "line_strip", "triangle_strip", "triangle_strip" };
        int p = c->in_prim < 8 ? c->in_prim : 1;
        c->gs_verts = nv[p];
        put(h, "layout(%s%s) in;\n", ip[p], c->instances > 1 ? "" : "");
        if (c->instances > 1) put(h, "layout(invocations = %d) in;\n", c->instances);
        put(h, "layout(%s, max_vertices = %d) out;\n", ot[c->out_topo < 6 ? c->out_topo : 0], c->maxout ? c->maxout : 1);
    }
    for (int i = 0; i < 16; i++)
        if (c->cb_size[i]) put(h, "layout(std140, %sbinding = %d) uniform CB%d { uvec4 cb%d[%u]; };\n", set, opts->cb_base + i, i, i, c->cb_size[i]);
    for (int i = 0; i < out->npairs; i++)
    {
        const char *ty = sampler_type(c, out->pair[i].dim, out->pair[i].ret, out->pair[i].cmp);
        precision(c, ty);
        put(h, "layout(%sbinding = %d) uniform %s tx%d;\n", set, opts->tex_base + i, ty, i);
    }
    for (int i = 0; i < 64; i++) {
        if (c->u[i].kind != K_TYPED || !(out->uavs >> (i & 7) & 1) || i >= 8) continue;
        static const char *const it[] = { "2D", "Buffer", "1D", "2D", "2DMS", "3D", "Cube", "1DArray", "2DArray", "2DMSArray", "CubeArray", "Buffer", "Buffer" };
        int ty = res_ret(c->u[i].ret);
        const char *fmt = ty == T_U ? "r32ui" : ty == T_I ? "r32i" : "rgba32f";
        int d = c->u[i].dim < 13 ? c->u[i].dim : 3;
        const char *dn = (d == 2 || d == 7) ? (d == 2 ? "2D" : "2DArray") : it[d];
        char itype[32];
        snprintf(itype, sizeof itype, "%simage%s", ty == T_U ? "u" : ty == T_I ? "i" : "", dn);
        precision(c, itype);
        /* Written only: writeonly (Vulkan then needs no format); read only: readonly; both: the
         * format must be a 32-bit one in ES (r32f for a float image) */
        const char *mem = !c->img_load[i] ? "writeonly " : !c->img_store[i] ? "readonly " : "";
        if (c->es && *mem == 0 && ty == T_F) fmt = "r32f";
        if (c->es) put(h, "layout(%s, binding = %d) %suniform %s img%d;\n", fmt, opts->img_base + i, mem, itype, i);
        else put(h, "layout(%sbinding = %d%s%s) %suniform %s img%d;\n", set, opts->img_base + i, ty == T_F ? "" : ", ", ty == T_F ? "" : fmt,
                 mem, itype, i);
    }
    for (int i = 0; i < out->nbufs; i++)
        put(h, "layout(std430, %sbinding = %d) %sbuffer SB%d { uint sb%d[]; };\n", set, opts->ssbo_base + i, out->buf[i].uav ? "" : "readonly ", i, i);
    for (int i = 0; i < 32; i++) if (c->g[i].on) put(h, "shared uint g%d[%u];\n", i, c->g[i].words ? c->g[i].words : 1);
    if (c->icb && c->nicb) {
        put(h, "const uvec4 icb[%u] = uvec4[%u](", c->nicb, c->nicb);
        for (uint32_t i = 0; i < c->nicb; i++)
            put(h, "%suvec4(0x%08xu, 0x%08xu, 0x%08xu, 0x%08xu)", i ? ", " : "", c->icb[4 * i], c->icb[4 * i + 1], c->icb[4 * i + 2], c->icb[4 * i + 3]);
        put(h, ");\n");
    }
    for (int i = 0; i < 32; i++) if (c->x[i].on) put(h, "uvec4 x%d[%u];\n", i, c->x[i].size ? c->x[i].size : 1);
    /* the version first; a typed load without a format needs Vulkan GLSL's extension for it */
    {
        sb_t v = { 0 };
        if (c->es) put(&v, "#version 320 es\nprecision highp float;\nprecision highp int;\n%s", c->prec);
        else put(&v, "#version 450\n%s", c->code.s && strstr(c->code.s, "imageLoad") ? "#extension GL_EXT_shader_image_load_formatted : require\n" : "");
        put(&v, "%s", h->s ? h->s : "");
        free(h->s);
        *h = v;
    }
    sb_t pro = { 0 }, epi = { 0 };
    put(&pro, "%s", "");
    put(&epi, "%s", "");
    interface(c, &pro, &epi);
    put(h, "uvec4 r[%d];\n", c->ntemps ? c->ntemps : 1);
    if (s->type == DXBC_GS) put(h, "uvec4 v[%d][%d];\n", c->gs_verts, c->nv ? c->nv : 1);
    else put(h, "uvec4 v[%d];\n", c->nv ? c->nv : 1);
    put(h, "uvec4 o[%d];\n", c->no ? c->no : 1);
    if (c->depth_out) put(h, "uint o_depth;\n");
    if (c->mask_out) put(h, "uint o_mask = 0xFFFFFFFFu;\n");
    for (int i = 0; i < nlabels; i++) put(h, "void sub%u();\n", labels[i]);
    put(h, "void epilogue() {\n%s}\n", epi.s ? epi.s : "");
    if (c->fail) {
        free(c->head.s), free(c->code.s), free(pro.s), free(epi.s), free(c);
        return -1;
    }
    sb_t all = { 0 };
    put(&all, "%s%svoid main() {\n%s  body();\n%s}\n", h->s, c->code.s, pro.s ? pro.s : "", s->type == DXBC_GS ? "" : "  epilogue();\n");
    out->glsl = all.s;
    free(c->head.s), free(c->code.s), free(pro.s), free(epi.s), free(c);
    return 0;
}
