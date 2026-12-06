/*
 * d3d9_sm.c - Direct3D 9 shader bytecode to GLSL (d3d9_sm.h).
 *
 * Covered: vs_1_1, vs_2_0, vs_2_x, vs_3_0, ps_2_0, ps_2_x, ps_3_0: every
 * arithmetic instruction, the matrix macros, flow control (if, ifc, else,
 * rep, loop with aL, break, breakc, breakp, call, callnz, label, ret),
 * predication (setp and the predicated forms), the source modifiers, the
 * saturate destination modifier, relative addressing of the float
 * constants, def/defi/defb, and every texture fetch of shader model 2 and 3
 * (texld, texldp, texldb, texldl, texldd, texkill, dsx, dsy) on 2D, cube and
 * volume samplers. Not covered (the translation fails and says why): the
 * pixel shaders of model 1 (ps_1_x), co-issue, the destination shift of
 * model 1, the constant banks past c2047, and relative addressing of
 * anything but the float constants.
 *
 * Every instruction becomes a vec4 expression of its sources (swizzle and
 * modifier applied) written to its destination through the write mask,
 * clamped for _sat, component by component under a predicate. The address
 * register a0 is an ivec4, aL an int, p0 a bvec4. Subroutines (label ...
 * ret) become functions over the same global registers, as Direct3D's share
 * them. Derivatives are written ddx()/ddy() and the wrapper defines them
 * (its picture may be stored the other way up).
 *
 * The token stream (bytecode of shader models 1 to 3):
 *   version      0xFFFE0000 (vertex) or 0xFFFF0000 (pixel) | major << 8 | minor
 *   instruction  opcode in bits 0-15, controls in 16-23 (comparison,
 *                texld's projection or bias), length in 24-27 from model 2
 *                on, predicated bit 28, co-issue bit 30
 *   parameter    bit 31; register number in bits 0-10, type split over bits
 *                28-30 and 11-12, relative bit 13; a destination has its
 *                write mask in 16-19, modifiers in 20-23 (1 saturate,
 *                2 partial precision, 4 centroid) and shift in 24-27; a
 *                source has its swizzle in 16-23 and modifier in 24-27
 *   relative     from model 2 a relative source is followed by a token
 *                naming a0 or aL and the component
 *   predicate    a predicated instruction's predicate source follows its
 *                destination
 *   comment      0xFFFE | length << 16;  end 0x0000FFFF
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "d3d9_sm.h"

#define PARAM 0x80000000u
enum {
    RT_TEMP = 0, RT_INPUT = 1, RT_CONST = 2, RT_ADDR = 3 /* ps: texture */, RT_RASTOUT = 4, RT_ATTROUT = 5,
    RT_OUTPUT = 6 /* vs_1/2: texcrdout */, RT_CONSTINT = 7, RT_COLOROUT = 8, RT_DEPTHOUT = 9, RT_SAMPLER = 10,
    RT_CONST2 = 11, RT_CONST3 = 12, RT_CONST4 = 13, RT_CONSTBOOL = 14, RT_LOOP = 15, RT_TEMPF16 = 16,
    RT_MISC = 17, RT_LABEL = 18, RT_PRED = 19
};
enum {
    OP_NOP = 0, OP_MOV, OP_ADD, OP_SUB, OP_MAD, OP_MUL, OP_RCP, OP_RSQ, OP_DP3, OP_DP4, OP_MIN, OP_MAX, OP_SLT,
    OP_SGE, OP_EXP, OP_LOG, OP_LIT, OP_DST, OP_LRP, OP_FRC, OP_M4X4, OP_M4X3, OP_M3X4, OP_M3X3, OP_M3X2,
    OP_CALL, OP_CALLNZ, OP_LOOP, OP_RET, OP_ENDLOOP, OP_LABEL, OP_DCL, OP_POW, OP_CRS, OP_SGN, OP_ABS, OP_NRM,
    OP_SINCOS, OP_REP, OP_ENDREP, OP_IF, OP_IFC, OP_ELSE, OP_ENDIF, OP_BREAK, OP_BREAKC, OP_MOVA, OP_DEFB,
    OP_DEFI, OP_TEXKILL = 65, OP_TEX = 66, OP_EXPP = 78, OP_LOGP = 79, OP_CND = 80, OP_DEF = 81, OP_CMP = 88,
    OP_BEM = 89, OP_DP2ADD = 90, OP_DSX = 91, OP_DSY = 92, OP_TEXLDD = 93, OP_SETP = 94, OP_TEXLDL = 95,
    OP_BREAKP = 96, OP_PHASE = 0xFFFD, OP_COMMENT = 0xFFFE, OP_END = 0xFFFF
};
/* how many destinations and sources an instruction has (sincos: see below) */
static int shape(uint32_t op, int major, int *ndst, int *nsrc) {
    static const struct { uint16_t op; uint8_t d, s; } t[] = {
        { OP_NOP, 0, 0 }, { OP_MOV, 1, 1 }, { OP_ADD, 1, 2 }, { OP_SUB, 1, 2 }, { OP_MAD, 1, 3 }, { OP_MUL, 1, 2 },
        { OP_RCP, 1, 1 }, { OP_RSQ, 1, 1 }, { OP_DP3, 1, 2 }, { OP_DP4, 1, 2 }, { OP_MIN, 1, 2 }, { OP_MAX, 1, 2 },
        { OP_SLT, 1, 2 }, { OP_SGE, 1, 2 }, { OP_EXP, 1, 1 }, { OP_LOG, 1, 1 }, { OP_LIT, 1, 1 }, { OP_DST, 1, 2 },
        { OP_LRP, 1, 3 }, { OP_FRC, 1, 1 }, { OP_M4X4, 1, 2 }, { OP_M4X3, 1, 2 }, { OP_M3X4, 1, 2 }, { OP_M3X3, 1, 2 },
        { OP_M3X2, 1, 2 }, { OP_CALL, 0, 1 }, { OP_CALLNZ, 0, 2 }, { OP_LOOP, 0, 2 }, { OP_RET, 0, 0 },
        { OP_ENDLOOP, 0, 0 }, { OP_LABEL, 0, 1 }, { OP_POW, 1, 2 }, { OP_CRS, 1, 2 }, { OP_SGN, 1, 3 },
        { OP_ABS, 1, 1 }, { OP_NRM, 1, 1 }, { OP_REP, 0, 1 }, { OP_ENDREP, 0, 0 }, { OP_IF, 0, 1 }, { OP_IFC, 0, 2 },
        { OP_ELSE, 0, 0 }, { OP_ENDIF, 0, 0 }, { OP_BREAK, 0, 0 }, { OP_BREAKC, 0, 2 }, { OP_MOVA, 1, 1 },
        { OP_TEXKILL, 1, 0 }, { OP_TEX, 1, 2 }, { OP_EXPP, 1, 1 }, { OP_LOGP, 1, 1 }, { OP_CND, 1, 3 },
        { OP_CMP, 1, 3 }, { OP_DP2ADD, 1, 3 }, { OP_DSX, 1, 1 }, { OP_DSY, 1, 1 }, { OP_TEXLDD, 1, 4 },
        { OP_SETP, 1, 2 }, { OP_TEXLDL, 1, 2 }, { OP_BREAKP, 0, 1 },
    };
    if (op == OP_SINCOS) { *ndst = 1, *nsrc = major >= 3 ? 1 : 3; return 1; }
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (t[i].op == op) { *ndst = t[i].d, *nsrc = t[i].s; return 1; }
    return 0;
}

/* ---- text that grows ---- */
typedef struct { char *p; size_t len, cap; int failed; } sbuf;
static void sb_put(sbuf *b, const char *s, size_t n) {
    if (b->failed) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 1024;
        while (cap < b->len + n + 1) cap *= 2;
        char *q = realloc(b->p, cap);
        if (!q) { b->failed = 1; return; }
        b->p = q, b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}
static void sb_printf(sbuf *b, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { b->failed = 1; return; }
    sb_put(b, tmp, (size_t)n);
}
static char *sb_take(sbuf *b) {
    sb_put(b, "", 0);
    if (b->failed) { free(b->p); b->p = NULL; }
    return b->p;
}

/* ---- decoding ---- */
typedef struct {
    uint32_t type, num;
    uint32_t mask, swz;
    uint32_t mod;                /* source modifier, or destination modifier bits */
    uint32_t shift;
    int rel;                     /* relative: reltype a0 or aL, relcomp its component */
    uint32_t reltype;
    int relcomp;
} reg_t;
typedef struct {
    uint32_t op, ctrl;
    int ndst, nsrc;
    reg_t dst, src[4];
    int pred;                    /* predicated: pred_reg is the predicate source */
    reg_t pred_reg;
    uint32_t usage, usage_index, samp_type;   /* dcl */
    uint32_t value[4];                        /* def, defi, defb */
} ins_t;

static void reg_of(uint32_t t, reg_t *r) {
    memset(r, 0, sizeof *r);
    r->type = (t >> 28 & 7) | (t >> 8 & 0x18);
    r->num = t & 0x7FF;
    r->rel = (t >> 13 & 1) != 0;
}
static const uint32_t *read_src(const uint32_t *p, int major, reg_t *r) {
    uint32_t t = *p++;
    reg_of(t, r);
    r->swz = t >> 16 & 0xFF;
    r->mod = t >> 24 & 0xF;
    if (r->rel) {
        if (major >= 2) {
            uint32_t a = *p++;
            reg_t ar;
            reg_of(a, &ar);
            r->reltype = ar.type;
            r->relcomp = (int)(a >> 16 & 3);
        } else r->reltype = RT_ADDR, r->relcomp = 0;
    }
    return p;
}
static const uint32_t *read_dst(const uint32_t *p, int major, reg_t *r) {
    uint32_t t = *p++;
    reg_of(t, r);
    r->mask = t >> 16 & 0xF;
    r->mod = t >> 20 & 0xF;
    r->shift = t >> 24 & 0xF;
    if (r->rel && major >= 3) {
        uint32_t a = *p++;
        reg_t ar;
        reg_of(a, &ar);
        r->reltype = ar.type, r->relcomp = (int)(a >> 16 & 3);
    }
    return p;
}

uint32_t d3d9_sm_length(const uint32_t *tokens) {
    if (!tokens || (tokens[0] >> 16 != 0xFFFEu && tokens[0] >> 16 != 0xFFFFu)) return 0;
    int major = (int)(tokens[0] >> 8 & 0xFF);
    const uint32_t *p = tokens + 1;
    for (;;) {
        uint32_t tok = *p, op = tok & 0xFFFF;
        if (op == OP_END) break;
        if (op == OP_COMMENT) { p += 1 + (tok >> 16 & 0x7FFF); continue; }
        if (major >= 2) { p += 1 + (tok >> 24 & 0xF); continue; }
        p++;
        if (op == OP_DEF) { p += 5; continue; }
        while (*p & PARAM) p++;
    }
    return (uint32_t)(p - tokens) + 1;
}

/* ---- translating ---- */
#define MAX_DEPTH 32
typedef struct {
    d3d9_sm_info *info;
    int major, minor, ps;
    sbuf main, funcs, *out;
    int depth;                   /* nesting, for the indent */
    int nloop;                   /* loops so far: each gets counters of its own */
    int loop_stack[MAX_DEPTH], nstack;    /* the open loops' numbers, rep or loop */
    int loop_is_aL[MAX_DEPTH];
    int in_func, main_done;
    uint32_t temps;              /* r registers used, a bit each (r0..r31) */
    int uses_a0, uses_aL, uses_p0;
    uint8_t labels[2048 / 8];    /* labels seen */
    int failed;
} tr_t;

static int fail(tr_t *t, const char *why) {
    if (!t->failed) t->info->why = why, t->failed = 1;
    return -1;
}
static void line(tr_t *t, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { fail(t, "a line too long"); return; }
    for (int i = 0; i < t->depth + 1; i++) sb_put(t->out, "  ", 2);
    sb_put(t->out, tmp, (size_t)n);
    sb_put(t->out, "\n", 1);
}

static const char *comp = "xyzw";
static void swizzle_text(char *o, uint32_t swz) {
    o[0] = '.';
    for (int i = 0; i < 4; i++) o[1 + i] = comp[swz >> (2 * i) & 3];
    o[5] = 0;
}

/* A register as a vec4 expression (not yet swizzled), or NULL. *scalar: it
 * is one value (bool or int) the caller must widen. */
static int reg_text(tr_t *t, const reg_t *r, char *o, size_t cap) {
    d3d9_sm_info *in = t->info;
    char rel[48] = "";
    if (r->rel) {
        if (r->type != RT_CONST) return fail(t, "relative addressing of a register that is not a float constant");
        if (r->reltype == RT_LOOP) snprintf(rel, sizeof rel, "aL + "), t->uses_aL = 1;
        else if (r->reltype == RT_ADDR) snprintf(rel, sizeof rel, "a0.%c + ", comp[r->relcomp]), t->uses_a0 = 1;
        else return fail(t, "relative addressing through an unknown register");
    }
    switch (r->type) {
    case RT_TEMP:
        if (r->num >= 32) return fail(t, "a temporary past r31");
        t->temps |= 1u << r->num;
        snprintf(o, cap, "r%u", (unsigned)r->num);
        return 0;
    case RT_INPUT:
        if (r->num >= 16) return fail(t, "an input past v15");
        snprintf(o, cap, "v%u", (unsigned)r->num);
        if (!in->in[r->num].declared && !(t->ps && t->major >= 3)) in->in[r->num].declared = 1;
        return 0;
    case RT_CONST:
        if (r->rel) in->consts = t->ps ? 224 : 256;
        else if ((int)r->num + 1 > in->consts) in->consts = (int)r->num + 1;
        snprintf(o, cap, "c[%s%u]", rel, (unsigned)r->num);
        return 0;
    case RT_ADDR:
        if (t->ps) {                               /* ps_2: a texture coordinate */
            if (r->num >= 8) return fail(t, "a texture coordinate past t7");
            in->texcoords |= (uint8_t)(1u << r->num);
            snprintf(o, cap, "t%u", (unsigned)r->num);
        } else {
            t->uses_a0 = 1;
            snprintf(o, cap, "vec4(a0)");
        }
        return 0;
    case RT_CONSTINT:
        if (r->num >= 16) return fail(t, "an integer constant past i15");
        in->iconsts |= (uint16_t)(1u << r->num);
        snprintf(o, cap, "vec4(ci(%u))", (unsigned)r->num);
        return 0;
    case RT_CONSTBOOL:
        if (r->num >= 16) return fail(t, "a bool constant past b15");
        in->bconsts |= (uint16_t)(1u << r->num);
        snprintf(o, cap, "vec4(cb(%u) ? 1.0 : 0.0)", (unsigned)r->num);
        return 0;
    case RT_LOOP:
        t->uses_aL = 1;
        snprintf(o, cap, "vec4(float(aL))");
        return 0;
    case RT_MISC:
        if (r->num == 0) { in->vpos = 1; snprintf(o, cap, "vPos"); return 0; }
        if (r->num == 1) { in->vface = 1; snprintf(o, cap, "vec4(vFace)"); return 0; }
        return fail(t, "an unknown misc register");
    case RT_PRED:
        t->uses_p0 = 1;
        snprintf(o, cap, "vec4(p0)");
        return 0;
    case RT_SAMPLER:
        snprintf(o, cap, "s%u", (unsigned)r->num);
        return 0;
    case RT_CONST2: case RT_CONST3: case RT_CONST4:
        return fail(t, "a constant bank past c2047");
    case RT_TEMPF16:
        return fail(t, "a half-float temporary register");
    }
    return fail(t, "a register read that is not one");
}

/* A source as a vec4 expression: register, swizzle, modifier. */
static int src_text(tr_t *t, const reg_t *r, char *o, size_t cap) {
    char base[96], swz[8];
    if (reg_text(t, r, base, sizeof base) != 0) return -1;
    swizzle_text(swz, r->swz);
    char s[160];
    snprintf(s, sizeof s, "%s%s", base, r->swz == 0xE4u ? "" : swz);
    switch (r->mod) {
    case 0:  snprintf(o, cap, "%s", s); break;
    case 1:  snprintf(o, cap, "(-%s)", s); break;
    case 2:  snprintf(o, cap, "(%s - 0.5)", s); break;
    case 3:  snprintf(o, cap, "(0.5 - %s)", s); break;
    case 4:  snprintf(o, cap, "(2.0 * %s - 1.0)", s); break;
    case 5:  snprintf(o, cap, "(1.0 - 2.0 * %s)", s); break;
    case 6:  snprintf(o, cap, "(1.0 - %s)", s); break;
    case 7:  snprintf(o, cap, "(2.0 * %s)", s); break;
    case 8:  snprintf(o, cap, "(-2.0 * %s)", s); break;
    case 9:  snprintf(o, cap, "(%s / %s.z)", s, s); break;
    case 10: snprintf(o, cap, "(%s / %s.w)", s, s); break;
    case 11: snprintf(o, cap, "abs(%s)", s); break;
    case 12: snprintf(o, cap, "(-abs(%s))", s); break;
    case 13: snprintf(o, cap, "(1.0 - %s)", s); break;          /* not: on a bool widened to 0/1 */
    default: return fail(t, "an unknown source modifier");
    }
    return 0;
}
/* A source's first component as a scalar expression (rcp, rsq, ... read a replicated one). */
static int scalar_text(tr_t *t, const reg_t *r, char *o, size_t cap) {
    char s[200];
    if (src_text(t, r, s, sizeof s) != 0) return -1;
    snprintf(o, cap, "%s.x", s);
    return 0;
}
/* A condition: a bool constant or a predicate component, with not. */
static int cond_text(tr_t *t, const reg_t *r, char *o, size_t cap) {
    const char *neg = r->mod == 13 ? "!" : "";
    if (r->type == RT_CONSTBOOL) {
        if (r->num >= 16) return fail(t, "a bool constant past b15");
        t->info->bconsts |= (uint16_t)(1u << r->num);
        snprintf(o, cap, "%scb(%u)", neg, (unsigned)r->num);
        return 0;
    }
    if (r->type == RT_PRED) {
        t->uses_p0 = 1;
        snprintf(o, cap, "%sp0.%c", neg, comp[r->swz & 3]);
        return 0;
    }
    return fail(t, "a condition that is neither a bool constant nor the predicate");
}
static const char *cmp_op(uint32_t c) {
    static const char *const o[] = { NULL, ">", "==", ">=", "<", "!=", "<=" };
    return c >= 1 && c <= 6 ? o[c] : NULL;
}

/* The destination's name; *scalar: it is a float (oDepth). */
static int dst_name(tr_t *t, const reg_t *r, char *o, size_t cap, int *scalar) {
    d3d9_sm_info *in = t->info;
    *scalar = 0;
    if (r->rel) return fail(t, "relative addressing of a destination");
    switch (r->type) {
    case RT_TEMP:
        if (r->num >= 32) return fail(t, "a temporary past r31");
        t->temps |= 1u << r->num;
        snprintf(o, cap, "r%u", (unsigned)r->num);
        return 0;
    case RT_ADDR:
        if (t->ps) return fail(t, "a write to a texture coordinate");
        t->uses_a0 = 1;
        snprintf(o, cap, "a0");
        return 0;
    case RT_RASTOUT: {
        static const char *const n[] = { "oPos", "oFog", "oPts" };
        static const uint32_t bit[] = { D3D9_SM_OUT_POS, D3D9_SM_OUT_FOG, D3D9_SM_OUT_PTS };
        if (r->num > 2) return fail(t, "an unknown rasterizer output");
        in->outputs |= bit[r->num];
        snprintf(o, cap, "%s", n[r->num]);
        return 0;
    }
    case RT_ATTROUT:
        if (r->num > 1) return fail(t, "a colour output past oD1");
        in->outputs |= r->num ? D3D9_SM_OUT_D1 : D3D9_SM_OUT_D0;
        snprintf(o, cap, "oD%u", (unsigned)r->num);
        return 0;
    case RT_OUTPUT:
        if (t->major >= 3) {
            if (r->num >= 12) return fail(t, "an output past o11");
            snprintf(o, cap, "o%u", (unsigned)r->num);
        } else {
            if (r->num >= 8) return fail(t, "a texture coordinate output past oT7");
            in->outputs |= D3D9_SM_OUT_T(r->num);
            snprintf(o, cap, "oT%u", (unsigned)r->num);
        }
        return 0;
    case RT_COLOROUT:
        if (r->num >= 4) return fail(t, "a colour output past oC3");
        in->outputs |= 1u << r->num;
        snprintf(o, cap, "oC%u", (unsigned)r->num);
        return 0;
    case RT_DEPTHOUT:
        in->outputs |= 0x10u;
        snprintf(o, cap, "oDepth");
        *scalar = 1;
        return 0;
    case RT_PRED:
        t->uses_p0 = 1;
        snprintf(o, cap, "p0");
        return 0;
    }
    return fail(t, "a write to a register that cannot be written");
}

/* dst = value (a vec4 expression), through its mask, saturated if asked,
 * component by component under the instruction's predicate. */
static void assign(tr_t *t, const ins_t *ins, const char *value) {
    char name[32];
    int scalar;
    if (dst_name(t, &ins->dst, name, sizeof name, &scalar) != 0) return;
    if (ins->dst.shift) { fail(t, "a destination shift (shader model 1)"); return; }
    char v[2400];
    if (ins->dst.mod & 1) snprintf(v, sizeof v, "clamp(%s, 0.0, 1.0)", value);
    else snprintf(v, sizeof v, "%s", value);
    uint32_t mask = ins->dst.mask ? ins->dst.mask : 0xF;
    if (scalar) {
        if (ins->pred) {
            char c[48];
            if (cond_text(t, &ins->pred_reg, c, sizeof c) != 0) return;
            line(t, "if (%s) %s = (%s).x;", c, name, v);
        } else line(t, "%s = (%s).x;", name, v);
        return;
    }
    int is_a0 = ins->dst.type == RT_ADDR && !t->ps;
    if (ins->pred) {
        line(t, "{ vec4 q_ = %s;", v);
        t->depth++;
        for (int i = 0; i < 4; i++) {
            if (!(mask >> i & 1)) continue;
            int pc = (int)(ins->pred_reg.swz >> (2 * i) & 3);
            line(t, "if (%sp0.%c) %s.%c = %s(q_.%c);", ins->pred_reg.mod == 13 ? "!" : "", comp[pc], name, comp[i],
                 is_a0 ? "int" : "", comp[i]);
        }
        t->uses_p0 = 1;
        t->depth--;
        line(t, "}");
        return;
    }
    char m[6];
    int n = 0;
    for (int i = 0; i < 4; i++) if (mask >> i & 1) m[n++] = comp[i];
    m[n] = 0;
    if (is_a0) {
        line(t, "a0.%s = ivec4(%s).%s;", m, v, m);
        return;
    }
    if (mask == 0xF) line(t, "%s = %s;", name, v);
    else line(t, "%s.%s = (%s).%s;", name, m, v, m);
}

/* The sampler's coordinate width and function by its type. */
static int sampler_type(tr_t *t, uint32_t s) {
    if (s >= 16) { fail(t, "a sampler past s15"); return D3D9_SM_TEX_2D; }
    if (!t->info->sampler[s]) t->info->sampler[s] = D3D9_SM_TEX_2D;   /* ps_2_0 may sample an undeclared one: 2D */
    return t->info->sampler[s];
}
static const char *coord_part(int type) { return type == D3D9_SM_TEX_2D ? "xy" : "xyz"; }

static void translate(tr_t *t, const ins_t *ins) {
    char a[400], b[400], c[400], d[400], v[2400];
    const reg_t *s = ins->src;
    switch (ins->op) {
    case OP_NOP: return;
    case OP_MOV: if (src_text(t, &s[0], a, sizeof a) == 0) assign(t, ins, a); return;
    case OP_ADD: case OP_SUB: case OP_MUL:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        snprintf(v, sizeof v, "(%s %s %s)", a, ins->op == OP_ADD ? "+" : ins->op == OP_SUB ? "-" : "*", b);
        assign(t, ins, v);
        return;
    case OP_MAD:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b) || src_text(t, &s[2], c, sizeof c)) return;
        snprintf(v, sizeof v, "(%s * %s + %s)", a, b, c);
        assign(t, ins, v);
        return;
    case OP_RCP: if (scalar_text(t, &s[0], a, sizeof a)) return; snprintf(v, sizeof v, "vec4(1.0 / %s)", a); assign(t, ins, v); return;
    case OP_RSQ: if (scalar_text(t, &s[0], a, sizeof a)) return; snprintf(v, sizeof v, "vec4(inversesqrt(abs(%s)))", a); assign(t, ins, v); return;
    case OP_EXP: case OP_EXPP:
        if (scalar_text(t, &s[0], a, sizeof a)) return;
        if (ins->op == OP_EXPP && t->major < 2)
            snprintf(v, sizeof v, "vec4(exp2(floor(%s)), fract(%s), exp2(%s), 1.0)", a, a, a);
        else snprintf(v, sizeof v, "vec4(exp2(%s))", a);
        assign(t, ins, v);
        return;
    case OP_LOG: case OP_LOGP:
        if (scalar_text(t, &s[0], a, sizeof a)) return;
        snprintf(v, sizeof v, "vec4(log2(abs(%s)))", a);
        assign(t, ins, v);
        return;
    case OP_DP3: case OP_DP4:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        if (ins->op == OP_DP3) snprintf(v, sizeof v, "vec4(dot((%s).xyz, (%s).xyz))", a, b);
        else snprintf(v, sizeof v, "vec4(dot(%s, %s))", a, b);
        assign(t, ins, v);
        return;
    case OP_MIN: case OP_MAX:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        snprintf(v, sizeof v, "%s(%s, %s)", ins->op == OP_MIN ? "min" : "max", a, b);
        assign(t, ins, v);
        return;
    case OP_SLT: case OP_SGE:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        snprintf(v, sizeof v, "vec4(%s(%s, %s))", ins->op == OP_SLT ? "lessThan" : "greaterThanEqual", a, b);
        assign(t, ins, v);
        return;
    case OP_LIT:
        if (src_text(t, &s[0], a, sizeof a)) return;
        line(t, "{ vec4 l_ = %s;", a);
        snprintf(v, sizeof v, "vec4(1.0, max(l_.x, 0.0), l_.x > 0.0 ? pow(max(l_.y, 0.0), clamp(l_.w, -127.9961, 127.9961)) : 0.0, 1.0)");
        t->depth++;
        assign(t, ins, v);
        t->depth--;
        line(t, "}");
        return;
    case OP_DST:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        snprintf(v, sizeof v, "vec4(1.0, (%s).y * (%s).y, (%s).z, (%s).w)", a, b, a, b);
        assign(t, ins, v);
        return;
    case OP_LRP:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b) || src_text(t, &s[2], c, sizeof c)) return;
        snprintf(v, sizeof v, "mix(%s, %s, %s)", c, b, a);
        assign(t, ins, v);
        return;
    case OP_FRC: if (src_text(t, &s[0], a, sizeof a)) return; snprintf(v, sizeof v, "fract(%s)", a); assign(t, ins, v); return;
    case OP_M4X4: case OP_M4X3: case OP_M3X4: case OP_M3X3: case OP_M3X2: {
        int cols = ins->op == OP_M4X4 || ins->op == OP_M4X3 ? 4 : 3;
        int rows = ins->op == OP_M4X4 || ins->op == OP_M3X4 ? 4 : ins->op == OP_M3X2 ? 2 : 3;
        if (src_text(t, &s[0], a, sizeof a)) return;
        size_t n = (size_t)snprintf(v, sizeof v, "vec4(");
        for (int i = 0; i < 4; i++) {
            if (i < rows) {
                reg_t row = s[1];
                row.num += (uint32_t)i;
                if (src_text(t, &row, b, sizeof b)) return;
                n += (size_t)snprintf(v + n, sizeof v - n, cols == 4 ? "dot(%s, %s)" : "dot((%s).xyz, (%s).xyz)", a, b);
            } else n += (size_t)snprintf(v + n, sizeof v - n, "0.0");
            n += (size_t)snprintf(v + n, sizeof v - n, i < 3 ? ", " : ")");
        }
        assign(t, ins, v);
        return;
    }
    case OP_POW:
        if (scalar_text(t, &s[0], a, sizeof a) || scalar_text(t, &s[1], b, sizeof b)) return;
        snprintf(v, sizeof v, "vec4(pow(abs(%s), %s))", a, b);
        assign(t, ins, v);
        return;
    case OP_CRS:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        snprintf(v, sizeof v, "vec4(cross((%s).xyz, (%s).xyz), 0.0)", a, b);
        assign(t, ins, v);
        return;
    case OP_SGN: if (src_text(t, &s[0], a, sizeof a)) return; snprintf(v, sizeof v, "sign(%s)", a); assign(t, ins, v); return;
    case OP_ABS: if (src_text(t, &s[0], a, sizeof a)) return; snprintf(v, sizeof v, "abs(%s)", a); assign(t, ins, v); return;
    case OP_NRM:
        if (src_text(t, &s[0], a, sizeof a)) return;
        line(t, "{ vec4 n_ = %s; float d_ = dot(n_.xyz, n_.xyz);", a);
        t->depth++;
        assign(t, ins, "(d_ == 0.0 ? n_ : n_ * inversesqrt(d_))");
        t->depth--;
        line(t, "}");
        return;
    case OP_SINCOS:
        if (scalar_text(t, &s[0], a, sizeof a)) return;
        snprintf(v, sizeof v, "vec4(cos(%s), sin(%s), 0.0, 0.0)", a, a);
        assign(t, ins, v);
        return;
    case OP_MOVA:
        if (src_text(t, &s[0], a, sizeof a)) return;
        snprintf(v, sizeof v, t->major < 2 ? "floor(%s)" : "floor(%s + 0.5)", a);
        assign(t, ins, v);
        return;
    case OP_CMP:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b) || src_text(t, &s[2], c, sizeof c)) return;
        snprintf(v, sizeof v, "mix(%s, %s, vec4(greaterThanEqual(%s, vec4(0.0))))", c, b, a);
        assign(t, ins, v);
        return;
    case OP_CND:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b) || src_text(t, &s[2], c, sizeof c)) return;
        snprintf(v, sizeof v, "mix(%s, %s, vec4(greaterThan(%s, vec4(0.5))))", c, b, a);
        assign(t, ins, v);
        return;
    case OP_DP2ADD:
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b) || scalar_text(t, &s[2], c, sizeof c)) return;
        snprintf(v, sizeof v, "vec4(dot((%s).xy, (%s).xy) + %s)", a, b, c);
        assign(t, ins, v);
        return;
    case OP_DSX: case OP_DSY:
        if (src_text(t, &s[0], a, sizeof a)) return;
        snprintf(v, sizeof v, "%s(%s)", ins->op == OP_DSX ? "ddx" : "ddy", a);
        assign(t, ins, v);
        return;
    case OP_TEX: case OP_TEXLDL: case OP_TEXLDD: {
        if (!t->ps && ins->op != OP_TEXLDL) { fail(t, "a texture fetch other than texldl in a vertex shader"); return; }
        if (t->ps && t->major < 2) { fail(t, "a pixel shader of model 1"); return; }
        if (s[1].type != RT_SAMPLER) { fail(t, "a texture fetch from something not a sampler"); return; }
        int ty = sampler_type(t, s[1].num);
        const char *cp = coord_part(ty);
        if (src_text(t, &s[0], a, sizeof a)) return;
        char swz[8] = "";
        if (s[1].swz != 0xE4u) swizzle_text(swz, s[1].swz);
        if (ty == D3D9_SM_TEX_2D) {
            /* A 2D lookup is a macro the program defines: a texture lookup, or with a
             * depth texture bound for hardware shadows a comparison (the reference
             * in .z), which only the draw knows. */
            unsigned n = (unsigned)s[1].num;
            if (ins->op == OP_TEXLDL) snprintf(v, sizeof v, "TEX2DL_s%u(%s)%s", n, a, swz);
            else if (ins->op == OP_TEXLDD) {
                if (src_text(t, &s[2], c, sizeof c) || src_text(t, &s[3], d, sizeof d)) return;
                snprintf(v, sizeof v, "TEX2DD_s%u(%s, %s, %s)%s", n, a, c, d, swz);
            } else snprintf(v, sizeof v, "%s_s%u(%s)%s", ins->ctrl == 1 ? "TEX2DP" : ins->ctrl == 2 ? "TEX2DB" : "TEX2D", n, a, swz);
            assign(t, ins, v);
            return;
        }
        if (ins->op == OP_TEXLDL) snprintf(v, sizeof v, "textureLod(s%u, (%s).%s, (%s).w)%s", (unsigned)s[1].num, a, cp, a, swz);
        else if (ins->op == OP_TEXLDD) {
            if (src_text(t, &s[2], c, sizeof c) || src_text(t, &s[3], d, sizeof d)) return;
            snprintf(v, sizeof v, "textureGrad(s%u, (%s).%s, (%s).%s, (%s).%s)%s", (unsigned)s[1].num, a, cp, c, cp, d, cp, swz);
        } else if (ins->ctrl == 1) {                     /* texldp */
            if (ty == D3D9_SM_TEX_2D) snprintf(v, sizeof v, "textureProj(s%u, %s)%s", (unsigned)s[1].num, a, swz);
            else snprintf(v, sizeof v, "texture(s%u, (%s).xyz / (%s).w)%s", (unsigned)s[1].num, a, a, swz);
        } else if (ins->ctrl == 2) {                     /* texldb */
            snprintf(v, sizeof v, "texture(s%u, (%s).%s, (%s).w)%s", (unsigned)s[1].num, a, cp, a, swz);
        } else snprintf(v, sizeof v, "texture(s%u, (%s).%s)%s", (unsigned)s[1].num, a, cp, swz);
        assign(t, ins, v);
        return;
    }
    case OP_TEXKILL: {
        if (t->ps && t->major < 2) { fail(t, "a pixel shader of model 1"); return; }
        reg_t r = ins->dst;
        r.swz = 0xE4u, r.mod = 0;
        if (reg_text(t, &r, a, sizeof a)) return;
        t->info->kills = 1;
        line(t, "if (any(lessThan((%s).xyz, vec3(0.0)))) discard;", a);
        return;
    }
    case OP_SETP: {
        const char *o = cmp_op(ins->ctrl);
        if (!o) { fail(t, "an unknown comparison"); return; }
        if (src_text(t, &s[0], a, sizeof a) || src_text(t, &s[1], b, sizeof b)) return;
        t->uses_p0 = 1;
        line(t, "{ vec4 x_ = %s, y_ = %s;", a, b);
        t->depth++;
        for (int i = 0; i < 4; i++)
            if ((ins->dst.mask ? ins->dst.mask : 0xF) >> i & 1) line(t, "p0.%c = x_.%c %s y_.%c;", comp[i], comp[i], o, comp[i]);
        t->depth--;
        line(t, "}");
        return;
    }
    /* flow control */
    case OP_IF:
        if (cond_text(t, &s[0], a, sizeof a)) return;
        line(t, "if (%s) {", a), t->depth++;
        return;
    case OP_IFC: {
        const char *o = cmp_op(ins->ctrl);
        if (!o) { fail(t, "an unknown comparison"); return; }
        if (scalar_text(t, &s[0], a, sizeof a) || scalar_text(t, &s[1], b, sizeof b)) return;
        line(t, "if (%s %s %s) {", a, o, b), t->depth++;
        return;
    }
    case OP_ELSE: t->depth--, line(t, "} else {"), t->depth++; return;
    case OP_ENDIF: t->depth--, line(t, "}"); return;
    case OP_REP: case OP_LOOP: {
        const reg_t *cnt = ins->op == OP_REP ? &s[0] : &s[1];
        if (cnt->type != RT_CONSTINT || cnt->num >= 16) { fail(t, "a loop count that is not an integer constant"); return; }
        if (t->nstack >= MAX_DEPTH) { fail(t, "loops nested too deep"); return; }
        t->info->iconsts |= (uint16_t)(1u << cnt->num);
        int k = t->nloop++;
        t->loop_stack[t->nstack] = k, t->loop_is_aL[t->nstack] = ins->op == OP_LOOP, t->nstack++;
        if (ins->op == OP_LOOP) {
            t->uses_aL = 1;
            line(t, "{ int aLsave%d = aL; aL = ci(%u).y;", k, (unsigned)cnt->num);
            t->depth++;
            line(t, "for (int k%d = 0; k%d < clamp(ci(%u).x, 0, 255); k%d++, aL += ci(%u).z) {", k, k, (unsigned)cnt->num, k, (unsigned)cnt->num);
        } else line(t, "for (int k%d = 0; k%d < clamp(ci(%u).x, 0, 255); k%d++) {", k, k, (unsigned)cnt->num, k);
        t->depth++;
        return;
    }
    case OP_ENDREP: case OP_ENDLOOP: {
        if (!t->nstack) { fail(t, "an end of a loop that was not opened"); return; }
        t->nstack--;
        t->depth--, line(t, "}");
        if (t->loop_is_aL[t->nstack]) t->depth--, line(t, "aL = aLsave%d; }", t->loop_stack[t->nstack]);
        return;
    }
    case OP_BREAK: line(t, "break;"); return;
    case OP_BREAKC: {
        const char *o = cmp_op(ins->ctrl);
        if (!o) { fail(t, "an unknown comparison"); return; }
        if (scalar_text(t, &s[0], a, sizeof a) || scalar_text(t, &s[1], b, sizeof b)) return;
        line(t, "if (%s %s %s) break;", a, o, b);
        return;
    }
    case OP_BREAKP: if (cond_text(t, &s[0], a, sizeof a)) return; line(t, "if (%s) break;", a); return;
    case OP_CALL:
        if (s[0].type != RT_LABEL) { fail(t, "a call to something not a label"); return; }
        line(t, "l%u();", (unsigned)s[0].num);
        return;
    case OP_CALLNZ:
        if (s[0].type != RT_LABEL || cond_text(t, &s[1], a, sizeof a)) { fail(t, "a callnz not to a label"); return; }
        line(t, "if (%s) l%u();", a, (unsigned)s[0].num);
        return;
    case OP_LABEL:
        if (t->in_func) { t->depth = 0; sb_printf(&t->funcs, "}\n"); }
        t->main_done = 1, t->in_func = 1, t->depth = 0;
        t->out = &t->funcs;
        sb_printf(&t->funcs, "void l%u() {\n", (unsigned)s[0].num);
        return;
    case OP_RET:
        if (t->depth > 0) { line(t, "return;"); return; }
        if (t->in_func) { sb_printf(&t->funcs, "}\n"); t->in_func = 0; }
        else t->main_done = 1;
        return;
    case OP_BEM: fail(t, "bem (a pixel shader of model 1.4)"); return;
    }
    fail(t, "an instruction this translator does not know");
}

int d3d9_sm_glsl(const uint32_t *tokens, d3d9_sm_info *info, char **globals, char **body) {
    memset(info, 0, sizeof *info);
    *globals = *body = NULL;
    if (!tokens || (tokens[0] >> 16 != 0xFFFEu && tokens[0] >> 16 != 0xFFFFu)) { info->why = "not a shader"; return -1; }
    tr_t t;
    memset(&t, 0, sizeof t);
    t.info = info;
    t.ps = tokens[0] >> 16 == 0xFFFFu;
    t.major = (int)(tokens[0] >> 8 & 0xFF), t.minor = (int)(tokens[0] & 0xFF);
    info->stage = t.ps ? D3D9_SM_PIXEL : D3D9_SM_VERTEX, info->major = t.major, info->minor = t.minor;
    if (t.major < 1 || t.major > 3) { info->why = "a shader model past 3"; return -1; }
    if (t.ps && t.major < 2) { info->why = "a pixel shader of model 1"; return -1; }
    t.out = &t.main;
    /* labels first, for their prototypes */
    for (const uint32_t *p = tokens + 1; (*p & 0xFFFF) != OP_END;) {
        uint32_t tok = *p, op = tok & 0xFFFF;
        if (op == OP_COMMENT) { p += 1 + (tok >> 16 & 0x7FFF); continue; }
        if (op == OP_LABEL && t.major >= 2) { reg_t r; reg_of(p[1], &r); if (r.num < 2048) t.labels[r.num >> 3] |= (uint8_t)(1u << (r.num & 7)); }
        if (t.major >= 2) p += 1 + (tok >> 24 & 0xF);
        else { p++; if (op == OP_DEF) p += 5; else while (*p & PARAM) p++; }
    }
    const uint32_t *p = tokens + 1;
    while (!t.failed) {
        uint32_t tok = *p, op = tok & 0xFFFF;
        if (op == OP_END) break;
        if (op == OP_COMMENT) { p += 1 + (tok >> 16 & 0x7FFF); continue; }
        const uint32_t *start = p++;
        ins_t ins;
        memset(&ins, 0, sizeof ins);
        ins.op = op, ins.ctrl = tok >> 16 & 0xFF;
        if (tok & 0x40000000u) { info->why = "co-issue (shader model 1)"; t.failed = 1; break; }
        ins.pred = (tok >> 28 & 1) != 0;
        if (op == OP_DCL) {
            uint32_t d = *p++;
            p = read_dst(p, t.major, &ins.dst);
            ins.usage = d & 0x1F, ins.usage_index = d >> 16 & 0xF, ins.samp_type = d >> 27 & 0xF;
            const reg_t *r = &ins.dst;
            if (r->type == RT_SAMPLER && r->num < 16) info->sampler[r->num] = (uint8_t)(ins.samp_type ? ins.samp_type : D3D9_SM_TEX_2D);
            else if (r->type == RT_INPUT && r->num < 16) {
                info->in[r->num].declared = 1, info->in[r->num].usage = (uint8_t)ins.usage, info->in[r->num].usage_index = (uint8_t)ins.usage_index;
                info->in[r->num].centroid = (r->mod & 4) != 0;
            } else if (r->type == RT_OUTPUT && t.major >= 3 && r->num < 12) {
                info->out[r->num].declared = 1, info->out[r->num].usage = (uint8_t)ins.usage, info->out[r->num].usage_index = (uint8_t)ins.usage_index;
            } else if (r->type == RT_ADDR && t.ps && r->num < 8) info->texcoords |= (uint8_t)(1u << r->num);
            else if (r->type == RT_MISC) { if (r->num == 0) info->vpos = 1; else if (r->num == 1) info->vface = 1; }
        } else if (op == OP_DEF || op == OP_DEFI) {
            p = read_dst(p, t.major, &ins.dst);
            memcpy(ins.value, p, 16), p += 4;
            if (op == OP_DEF && info->ndefs < 64) {
                info->def[info->ndefs].reg = (int)ins.dst.num;
                memcpy(info->def[info->ndefs].v, ins.value, 16);
                info->ndefs++;
            } else if (op == OP_DEFI && info->nidefs < 16) {
                info->idef[info->nidefs].reg = (int)ins.dst.num;
                memcpy(info->idef[info->nidefs].v, ins.value, 16);
                info->nidefs++;
            }
        } else if (op == OP_DEFB) {
            p = read_dst(p, t.major, &ins.dst);
            if (info->nbdefs < 16) info->bdef[info->nbdefs].reg = (int)ins.dst.num, info->bdef[info->nbdefs].v = *p != 0, info->nbdefs++;
            p++;
        } else if (op == OP_PHASE) {
            info->why = "phase (a pixel shader of model 1.4)", t.failed = 1;
            break;
        } else {
            if (!shape(op, t.major, &ins.ndst, &ins.nsrc)) { info->why = "an instruction this translator does not know"; t.failed = 1; break; }
            if (ins.ndst) p = read_dst(p, t.major, &ins.dst);
            if (ins.pred) p = read_src(p, t.major, &ins.pred_reg);
            for (int i = 0; i < ins.nsrc; i++) p = read_src(p, t.major, &ins.src[i]);
            if (t.main_done && !t.in_func && op != OP_LABEL) { /* nothing runs after main's ret but subroutines */ }
            else translate(&t, &ins);
        }
        if (t.major >= 2 && (uint32_t)(p - start - 1) != (tok >> 24 & 0xF)) {
            if (!t.failed) info->why = "an instruction longer or shorter than it says", t.failed = 1;
        }
        if (t.major >= 2) p = start + 1 + (tok >> 24 & 0xF);
    }
    if (t.in_func) sb_printf(&t.funcs, "}\n");
    if (t.nstack && !t.failed) info->why = "a loop left open", t.failed = 1;
    if (t.failed) { free(t.main.p), free(t.funcs.p); return -1; }
    sbuf g = { 0 };
    for (int i = 0; i < 32; i++) if (t.temps >> i & 1) sb_printf(&g, "vec4 r%d = vec4(0.0);\n", i);
    if (t.uses_a0) sb_printf(&g, "ivec4 a0 = ivec4(0);\n");
    if (t.uses_aL) sb_printf(&g, "int aL = 0;\n");
    if (t.uses_p0) sb_printf(&g, "bvec4 p0 = bvec4(false);\n");
    for (int i = 0; i < 2048; i++) if (t.labels[i >> 3] >> (i & 7) & 1) sb_printf(&g, "void l%d();\n", i);
    if (t.funcs.p) sb_put(&g, t.funcs.p, t.funcs.len);
    free(t.funcs.p);
    *globals = sb_take(&g);
    *body = sb_take(&t.main);
    if (!*globals || !*body) {
        free(*globals), free(*body);
        *globals = *body = NULL;
        info->why = "out of memory";
        return -1;
    }
    return 0;
}
