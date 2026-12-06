/*
 * dxbc.c - Direct3D 10/11 shader bytecode: the container, signatures, the
 * instruction stream decoded, and a listing in fxc's words (dxbc.h).
 *
 * The token format is Microsoft's (d3d11TokenizedProgramFormat.hpp, the
 * Direct3D 11 functional specification): an opcode token (the opcode in bits
 * 0..10, controls in 11..23, the length in 24..30, an extended token
 * following when bit 31 is set), then operand tokens, each with its own
 * extended token, indices (immediate, relative to another operand, or both)
 * and immediate values. The listing follows fxc /Fc, so that the decoder can
 * be checked against fxc's own (tests/dxbc).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dxbc.h"

/* ---- the container ---- */
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int read_signature(const uint8_t *d, uint32_t size, uint32_t fourcc, dxbc_sig *out, int *n) {
    if (size < 8) return -1;
    uint32_t count = rd32(d), elem = 24, first = 8;
    int has_stream = 0, has_prec = 0;
    if (fourcc == 0x3547534F) elem = 28, has_stream = 1;                                  /* OSG5 */
    else if (fourcc == 0x31475349 || fourcc == 0x3147534F || fourcc == 0x31475350) elem = 32, has_stream = has_prec = 1;   /* ISG1, OSG1, PSG1 */
    if (count > DXBC_MAX_SIG || first + count * elem > size) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = d + first + i * elem;
        dxbc_sig *s = &out[i];
        memset(s, 0, sizeof *s);
        if (has_stream) s->stream = rd32(e), e += 4;
        uint32_t name = rd32(e);
        s->index = rd32(e + 4), s->sysval = rd32(e + 8), s->comptype = rd32(e + 12), s->reg = rd32(e + 16);
        s->mask = e[20], s->rwmask = e[21];
        (void)has_prec;
        if (name < size) {
            size_t k = 0;
            while (name + k < size && d[name + k] && k + 1 < sizeof s->name) s->name[k] = (char)d[name + k], k++;
            s->name[k] = 0;
        }
    }
    *n = (int)count;
    return 0;
}

int dxbc_parse(const void *blob, size_t size, dxbc_shader *s) {
    const uint8_t *b = blob;
    memset(s, 0, sizeof *s);
    if (size < 32 || memcmp(b, "DXBC", 4)) { snprintf(s->why, sizeof s->why, "not a DXBC container"); return -1; }
    uint32_t total = rd32(b + 24), nchunks = rd32(b + 28);
    if (total > size || 32 + (size_t)nchunks * 4 > size) { snprintf(s->why, sizeof s->why, "a container cut short"); return -1; }
    for (uint32_t i = 0; i < nchunks; i++) {
        uint32_t at = rd32(b + 32 + 4 * i);
        if (at + 8 > size) continue;
        uint32_t fourcc = rd32(b + at), len = rd32(b + at + 4);
        const uint8_t *d = b + at + 8;
        if (at + 8 + (size_t)len > size) continue;
        switch (fourcc) {
        case 0x4E475349: case 0x31475349:                                     /* ISGN, ISG1 */
            if (read_signature(d, len, fourcc, s->in, &s->nin)) { snprintf(s->why, sizeof s->why, "a bad input signature"); return -1; }
            break;
        case 0x4E47534F: case 0x3147534F: case 0x3547534F:                    /* OSGN, OSG1, OSG5 */
            if (read_signature(d, len, fourcc, s->out, &s->nout)) { snprintf(s->why, sizeof s->why, "a bad output signature"); return -1; }
            break;
        case 0x47534350: case 0x31475350:                                     /* PCSG, PSG1 */
            if (read_signature(d, len, fourcc, s->pc, &s->npc)) { snprintf(s->why, sizeof s->why, "a bad patch constant signature"); return -1; }
            break;
        case 0x52444853: case 0x58454853: {                                   /* SHDR, SHEX */
            if (len < 8 || (len & 3)) break;
            uint32_t ver = rd32(d), ndw = rd32(d + 4);
            if (ndw < 2 || (size_t)ndw * 4 > len) { snprintf(s->why, sizeof s->why, "a shader cut short"); return -1; }
            s->type = (int)(ver >> 16), s->major = (int)(ver >> 4 & 15), s->minor = (int)(ver & 15);
            s->code = (const uint32_t *)(const void *)(d + 8), s->ncode = ndw - 2;
            break;
        }
        }
    }
    if (!s->code) { snprintf(s->why, sizeof s->why, "no shader in the container"); return -1; }
    if (s->type > DXBC_CS || s->major < 4 || s->major > 5) {
        snprintf(s->why, sizeof s->why, "shader model %d.%d of type %d is not read", s->major, s->minor, s->type);
        return -1;
    }
    if ((uintptr_t)s->code & 3) { snprintf(s->why, sizeof s->why, "the shader is not on a 4-byte boundary"); return -1; }
    return 0;
}

/* ---- decoding ---- */
typedef struct { const uint32_t *t; size_t n, at; int bad; } rd_t;
static uint32_t next(rd_t *r) { if (r->at >= r->n) { r->bad = 1; return 0; } return r->t[r->at++]; }

static int operand(rd_t *r, dxbc_inst *in);
static int index_part(rd_t *r, dxbc_inst *in, int rep, uint32_t *imm, int *rel) {
    *imm = 0, *rel = -1;
    switch (rep) {
    case 0: *imm = next(r); return 0;                                  /* immediate */
    case 1: next(r); *imm = next(r); return 0;                         /* 64-bit immediate: the low word */
    case 2: return (*rel = operand(r, in)) < 0 ? -1 : 0;               /* relative */
    case 3: *imm = next(r); return (*rel = operand(r, in)) < 0 ? -1 : 0;
    case 4: next(r); *imm = next(r); return (*rel = operand(r, in)) < 0 ? -1 : 0;
    }
    return -1;
}
/* One operand, its indices' relative operands after it in the instruction's list: its number there. */
static int operand(rd_t *r, dxbc_inst *in) {
    if (in->nall >= DXBC_MAX_OPERANDS) return -1;
    int me = in->nall++;
    dxbc_operand *o = &in->op[me];
    memset(o, 0, sizeof *o);
    uint32_t t = next(r);
    static const uint8_t ncomp[4] = { 0, 1, 4, 4 };
    o->ncomp = ncomp[t & 3];
    o->type = (uint8_t)(t >> 12 & 0xFF);
    o->dims = (uint8_t)(t >> 20 & 3);
    if (o->ncomp == 4) {
        o->sel = (uint8_t)(t >> 2 & 3);
        if (o->sel == DXBC_SEL_MASK) o->mask = (uint8_t)(t >> 4 & 15);
        else if (o->sel == DXBC_SEL_SWIZZLE) for (int i = 0; i < 4; i++) o->swz[i] = (uint8_t)(t >> (4 + 2 * i) & 3);
        else o->swz[0] = (uint8_t)(t >> 4 & 3);
    }
    uint32_t ext = t >> 31;
    while (ext) {
        uint32_t e = next(r);
        if ((e & 63) == 1) o->mod = (uint8_t)(e >> 6 & 0xFF);
        ext = e >> 31;
    }
    if (o->type == DXBC_OT_IMM32) { for (int i = 0; i < (o->ncomp ? o->ncomp : 1) && i < 4; i++) o->imm[i] = next(r); }
    else if (o->type == DXBC_OT_IMM64) { for (int i = 0; i < (o->ncomp == 1 ? 2 : 4); i++) o->imm[i] = next(r); }
    for (int d = 0; d < o->dims; d++) {
        uint32_t imm;
        int rel;
        if (index_part(r, in, (int)(t >> (22 + 3 * d) & 7), &imm, &rel)) return -1;
        o = &in->op[me];                                               /* (the list may have grown) */
        o->idx[d].imm = imm, o->idx[d].rel = rel;
    }
    return r->bad ? -1 : me;
}

/* How many operands an opcode has (declarations and flow control apart). */
static int nsrc(uint32_t op) {
    switch (op) {
    case DXBC_BREAK: case DXBC_CONTINUE: case DXBC_CUT: case DXBC_DEFAULT: case DXBC_ELSE: case DXBC_EMIT:
    case DXBC_EMITTHENCUT: case DXBC_ENDIF: case DXBC_ENDLOOP: case DXBC_ENDSWITCH: case DXBC_LOOP: case DXBC_NOP:
    case DXBC_RET: case DXBC_HS_DECLS: case DXBC_HS_CONTROL_POINT_PHASE: case DXBC_HS_FORK_PHASE: case DXBC_HS_JOIN_PHASE:
    case DXBC_SYNC: case DXBC_ABORT: case DXBC_DEBUG_BREAK:
        return 0;
    case DXBC_BREAKC: case DXBC_CALL: case DXBC_CASE: case DXBC_CONTINUEC: case DXBC_DISCARD: case DXBC_IF: case DXBC_LABEL:
    case DXBC_RETC: case DXBC_SWITCH: case DXBC_EMIT_STREAM: case DXBC_CUT_STREAM: case DXBC_EMITTHENCUT_STREAM:
        return 1;
    case DXBC_CALLC: case DXBC_DERIV_RTX: case DXBC_DERIV_RTY: case DXBC_EXP: case DXBC_FRC: case DXBC_FTOI: case DXBC_FTOU:
    case DXBC_INEG: case DXBC_ITOF: case DXBC_LOG: case DXBC_MOV: case DXBC_NOT: case DXBC_ROUND_NE: case DXBC_ROUND_NI:
    case DXBC_ROUND_PI: case DXBC_ROUND_Z: case DXBC_RSQ: case DXBC_SQRT: case DXBC_UTOF: case DXBC_SAMPLE_INFO:
    case DXBC_BUFINFO: case DXBC_DERIV_RTX_COARSE: case DXBC_DERIV_RTX_FINE: case DXBC_DERIV_RTY_COARSE:
    case DXBC_DERIV_RTY_FINE: case DXBC_RCP: case DXBC_F32TOF16: case DXBC_F16TOF32: case DXBC_COUNTBITS:
    case DXBC_FIRSTBIT_HI: case DXBC_FIRSTBIT_LO: case DXBC_FIRSTBIT_SHI: case DXBC_BFREV: case DXBC_DMOV: case DXBC_DTOF:
    case DXBC_FTOD: case DXBC_EVAL_CENTROID: case DXBC_IMM_ATOMIC_ALLOC: case DXBC_IMM_ATOMIC_CONSUME: case DXBC_DRCP:
    case DXBC_DTOI: case DXBC_DTOU: case DXBC_ITOD: case DXBC_UTOD:
        return 2;
    case DXBC_SINCOS: case DXBC_SAMPLE_POS: case DXBC_LD: case DXBC_RESINFO: case DXBC_LD_UAV_TYPED: case DXBC_STORE_UAV_TYPED:
    case DXBC_LD_RAW: case DXBC_STORE_RAW: case DXBC_ATOMIC_AND: case DXBC_ATOMIC_OR: case DXBC_ATOMIC_XOR:
    case DXBC_ATOMIC_IADD: case DXBC_ATOMIC_IMAX: case DXBC_ATOMIC_IMIN: case DXBC_ATOMIC_UMAX: case DXBC_ATOMIC_UMIN:
    case DXBC_EVAL_SNAPPED: case DXBC_EVAL_SAMPLE_INDEX:
        return 3;
    case DXBC_UDIV: case DXBC_UMUL: case DXBC_IMUL: case DXBC_UADDC: case DXBC_USUBB: case DXBC_LD_MS:
    case DXBC_LOD: case DXBC_SAMPLE: case DXBC_GATHER4: case DXBC_LD_STRUCTURED: case DXBC_STORE_STRUCTURED:
    case DXBC_ATOMIC_CMP_STORE: case DXBC_IMM_ATOMIC_IADD: case DXBC_IMM_ATOMIC_AND: case DXBC_IMM_ATOMIC_OR:
    case DXBC_IMM_ATOMIC_XOR: case DXBC_IMM_ATOMIC_EXCH: case DXBC_IMM_ATOMIC_IMAX: case DXBC_IMM_ATOMIC_IMIN:
    case DXBC_IMM_ATOMIC_UMAX: case DXBC_IMM_ATOMIC_UMIN: case DXBC_MOVC: case DXBC_DMOVC: case DXBC_IMAD: case DXBC_MAD:
    case DXBC_UMAD: case DXBC_UBFE: case DXBC_IBFE: case DXBC_DFMA: case DXBC_MSAD:
        return 4;
    case DXBC_SAMPLE_C: case DXBC_SAMPLE_C_LZ: case DXBC_SAMPLE_L: case DXBC_SAMPLE_B: case DXBC_GATHER4_C:
    case DXBC_GATHER4_PO: case DXBC_IMM_ATOMIC_CMP_EXCH: case DXBC_BFI: case DXBC_SWAPC:
        return 5;
    case DXBC_SAMPLE_D: case DXBC_GATHER4_PO_C:
        return 6;
    }
    return 3;                                  /* the two-source arithmetic and comparisons */
}

uint32_t dxbc_decode(const uint32_t *tok, size_t avail, dxbc_inst *in) {
    memset(in, 0, sizeof *in);
    if (!avail) return 0;
    uint32_t t = tok[0], op = t & 0x7FF;
    in->opcode = op;
    in->controls = t >> 11 & 0x1FFF;
    if (op == DXBC_CUSTOMDATA) {
        if (avail < 2 || tok[1] < 2 || tok[1] > avail) return 0;
        in->len = tok[1], in->dcl[0] = t >> 11;                        /* the class: 3 an immediate constant buffer */
        in->data = tok + 2, in->ndata = tok[1] - 2;
        return in->len;
    }
    in->len = t >> 24 & 0x7F;
    if (!in->len || in->len > avail) return 0;
    rd_t r = { tok, in->len, 1, 0 };
    in->saturate = (t >> 13) & 1;
    in->test_nz = (t >> 18) & 1;
    in->precise = (uint8_t)(t >> 19 & 15);
    uint32_t ext = t >> 31;
    while (ext) {
        uint32_t e = next(&r);
        switch (e & 63) {
        case 1:                                                        /* texel offsets, four-bit signed */
            in->has_offset = 1;
            for (int i = 0; i < 3; i++) { int v = (int)(e >> (9 + 4 * i) & 15); in->offset[i] = (int8_t)(v >= 8 ? v - 16 : v); }
            break;
        case 2: in->res_dim = (uint8_t)(e >> 6 & 31), in->res_stride = e >> 11 & 0xFFF; break;
        case 3: for (int i = 0; i < 4; i++) in->res_ret[i] = (uint8_t)(e >> (6 + 4 * i) & 15); break;
        }
        ext = e >> 31;
    }
    int ops = 0, extra = 0;                    /* operands, then dwords of their own */
    switch (op) {
    case DXBC_DCL_GLOBAL_FLAGS: case DXBC_DCL_GS_INPUT_PRIMITIVE: case DXBC_DCL_GS_OUTPUT_TOPOLOGY:
    case DXBC_DCL_INPUT_CP_COUNT: case DXBC_DCL_OUTPUT_CP_COUNT: case DXBC_DCL_TESS_DOMAIN: case DXBC_DCL_TESS_PARTITIONING:
    case DXBC_DCL_TESS_OUTPUT_PRIMITIVE:
        break;
    case DXBC_DCL_TEMPS: case DXBC_DCL_MAX_OUTPUT_VERTEX_COUNT: case DXBC_DCL_HS_MAX_TESSFACTOR:
    case DXBC_DCL_HS_FORK_INSTANCE_COUNT: case DXBC_DCL_HS_JOIN_INSTANCE_COUNT: case DXBC_DCL_GS_INSTANCE_COUNT:
        extra = 1; break;
    case DXBC_DCL_INDEXABLE_TEMP: case DXBC_DCL_THREAD_GROUP: extra = 3; break;
    case DXBC_DCL_RESOURCE: case DXBC_DCL_UAV_TYPED: ops = 1, extra = 1; break;     /* the return types */
    case DXBC_DCL_CONSTANT_BUFFER: case DXBC_DCL_SAMPLER: case DXBC_DCL_INPUT: case DXBC_DCL_INPUT_PS: case DXBC_DCL_OUTPUT:
    case DXBC_DCL_STREAM: case DXBC_DCL_UAV_RAW: case DXBC_DCL_RESOURCE_RAW: case DXBC_DCL_FUNCTION_BODY:
        ops = 1; break;
    case DXBC_DCL_INPUT_SGV: case DXBC_DCL_INPUT_SIV: case DXBC_DCL_INPUT_PS_SGV: case DXBC_DCL_INPUT_PS_SIV:
    case DXBC_DCL_OUTPUT_SGV: case DXBC_DCL_OUTPUT_SIV: case DXBC_DCL_INDEX_RANGE: case DXBC_DCL_UAV_STRUCTURED:
    case DXBC_DCL_RESOURCE_STRUCTURED: case DXBC_DCL_TGSM_RAW:
        ops = 1, extra = 1; break;
    case DXBC_DCL_TGSM_STRUCTURED: ops = 1, extra = 2; break;
    case DXBC_DCL_FUNCTION_TABLE: case DXBC_DCL_INTERFACE:
        in->len = in->len;                     /* bodies and tables: kept as dwords only */
        return in->len;
    default:
        ops = nsrc(op);
    }
    for (int i = 0; i < ops; i++) {
        int k = operand(&r, in);
        if (k < 0) return 0;
        /* the instruction's own operands come first in the list: move this one to slot i */
        if (k != i) {
            dxbc_operand tmp = in->op[k];
            memmove(&in->op[i + 1], &in->op[i], (size_t)(k - i) * sizeof in->op[0]);
            in->op[i] = tmp;
            /* relative indices pointed at slots that have moved up by one */
            for (int j = 0; j < in->nall; j++)
                for (int d = 0; d < 3; d++) {
                    int *rel = &in->op[j].idx[d].rel;
                    if (*rel == k) *rel = i;
                    else if (*rel >= i && *rel < k) (*rel)++;
                }
        }
        in->nops = i + 1;
    }
    for (int i = 0; i < extra && i < 4; i++) in->dcl[i] = next(&r);
    if ((op == DXBC_DCL_RESOURCE || op == DXBC_DCL_UAV_TYPED)) in->ret_token = in->dcl[0];
    if (r.bad) return 0;
    return in->len;
}

/* ---- the listing, fxc's words ---- */
static const char *const g_names[DXBC_OPCODE_COUNT] = {
    "add", "and", "break", "breakc", "call", "callc", "case", "continue", "continuec", "cut", "default", "deriv_rtx",
    "deriv_rty", "discard", "div", "dp2", "dp3", "dp4", "else", "emit", "emit_then_cut", "endif", "endloop", "endswitch",
    "eq", "exp", "frc", "ftoi", "ftou", "ge", "iadd", "if", "ieq", "ige", "ilt", "imad", "imax", "imin", "imul", "ine",
    "ineg", "ishl", "ishr", "itof", "label", "ld", "ldms", "log", "loop", "lt", "mad", "min", "max", "customdata", "mov",
    "movc", "mul", "ne", "nop", "not", "or", "resinfo", "ret", "retc", "round_ne", "round_ni", "round_pi", "round_z",
    "rsq", "sample", "sample_c", "sample_c_lz", "sample_l", "sample_d", "sample_b", "sqrt", "switch", "sincos", "udiv",
    "ult", "uge", "umul", "umad", "umax", "umin", "ushr", "utof", "xor", "dcl_resource", "dcl_constantbuffer",
    "dcl_sampler", "dcl_indexrange", "dcl_outputtopology", "dcl_inputprimitive", "dcl_maxout", "dcl_input",
    "dcl_input_sgv", "dcl_input_siv", "dcl_input_ps", "dcl_input_ps_sgv", "dcl_input_ps_siv", "dcl_output",
    "dcl_output_sgv", "dcl_output_siv", "dcl_temps", "dcl_indexableTemp", "dcl_globalFlags", NULL, "lod", "gather4",
    "samplepos", "sampleinfo", NULL, "hs_decls", "hs_control_point_phase", "hs_fork_phase", "hs_join_phase",
    "emit_stream", "cut_stream", "emit_then_cut_stream", "fcall", "bufinfo", "deriv_rtx_coarse", "deriv_rtx_fine",
    "deriv_rty_coarse", "deriv_rty_fine", "gather4_c", "gather4_po", "gather4_po_c", "rcp", "f32tof16", "f16tof32",
    "uaddc", "usubb", "countbits", "firstbit_hi", "firstbit_lo", "firstbit_shi", "ubfe", "ibfe", "bfi", "bfrev", "swapc",
    "dcl_stream", "dcl_function_body", "dcl_function_table", "dcl_interface", "dcl_input_control_point_count",
    "dcl_output_control_point_count", "dcl_tessellator_domain", "dcl_tessellator_partitioning",
    "dcl_tessellator_output_primitive", "dcl_hs_max_tessfactor", "dcl_hs_fork_phase_instance_count",
    "dcl_hs_join_phase_instance_count", "dcl_thread_group", "dcl_uav_typed", "dcl_uav_raw", "dcl_uav_structured",
    "dcl_tgsm_raw", "dcl_tgsm_structured", "dcl_resource_raw", "dcl_resource_structured", "ld_uav_typed",
    "store_uav_typed", "ld_raw", "store_raw", "ld_structured", "store_structured", "atomic_and", "atomic_or",
    "atomic_xor", "atomic_cmp_store", "atomic_iadd", "atomic_imax", "atomic_imin", "atomic_umax", "atomic_umin",
    "imm_atomic_alloc", "imm_atomic_consume", "imm_atomic_iadd", "imm_atomic_and", "imm_atomic_or", "imm_atomic_xor",
    "imm_atomic_exch", "imm_atomic_cmp_exch", "imm_atomic_imax", "imm_atomic_imin", "imm_atomic_umax", "imm_atomic_umin",
    "sync", "dadd", "dmax", "dmin", "dmul", "deq", "dge", "dlt", "dne", "dmov", "dmovc", "dtof", "ftod", "eval_snapped",
    "eval_sample_index", "eval_centroid", "dcl_gsinstances", "abort", "debug_break", NULL, "ddiv", "dfma", "drcp", "msad",
    "dtoi", "dtou", "itod", "utod",
};
const char *dxbc_opcode_name(uint32_t op) { return op < DXBC_OPCODE_COUNT ? g_names[op] : NULL; }

typedef struct { char *s; size_t n, cap; } out_t;
static void put(out_t *o, const char *fmt, ...) {
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int k = vsnprintf(o->s + o->n, o->cap - o->n, fmt, ap);
        va_end(ap);
        if (k >= 0 && (size_t)k < o->cap - o->n) { o->n += (size_t)k; return; }
        size_t cap = o->cap * 2 + (size_t)(k > 0 ? k : 0) + 256;
        char *s = realloc(o->s, cap);
        if (!s) return;
        o->s = s, o->cap = cap;
    }
}

static const char *const g_dims[] = { "unknown", "buffer", "texture1d", "texture2d", "texture2dms", "texture3d", "texturecube",
                                      "texture1darray", "texture2darray", "texture2dmsarray", "texturecubearray", "raw_buffer",
                                      "structured_buffer" };
static const char *const g_rets[] = { "?", "unorm", "snorm", "sint", "uint", "float", "mixed", "double", "continued", "unused" };
static const char *const g_sysvals[] = {
    "undefined", "position", "clip_distance", "cull_distance", "rendertarget_array_index", "viewport_array_index",
    "vertex_id", "primitive_id", "instance_id", "is_front_face", "sampleIndex", "finalQuadUeq0EdgeTessFactor",
    "finalQuadVeq0EdgeTessFactor", "finalQuadUeq1EdgeTessFactor", "finalQuadVeq1EdgeTessFactor", "finalQuadUInsideTessFactor",
    "finalQuadVInsideTessFactor", "finalTriUeq0EdgeTessFactor", "finalTriVeq0EdgeTessFactor", "finalTriWeq0EdgeTessFactor",
    "finalTriInsideTessFactor", "finalLineDetailTessFactor", "finalLineDensityTessFactor",
};
static const char *const g_interp[] = { "", "constant", "linear", "linear centroid", "linear noperspective",
                                        "linear noperspective centroid", "linear sample", "linear noperspective sample" };

static void put_operand(out_t *o, const dxbc_inst *in, int k);
static void put_index(out_t *o, const dxbc_inst *in, const dxbc_operand *op, int d) {
    if (op->idx[d].rel >= 0) {
        put_operand(o, in, op->idx[d].rel);
        put(o, " + %u", op->idx[d].imm);
    } else put(o, "%u", op->idx[d].imm);
}
static void put_operand(out_t *o, const dxbc_inst *in, int k) {
    const dxbc_operand *op = &in->op[k];
    static const char comp[4] = { 'x', 'y', 'z', 'w' };
    if (op->mod & DXBC_MOD_NEG) put(o, "-");
    if (op->mod & DXBC_MOD_ABS) put(o, "|");
    if (op->type == DXBC_OT_IMM32) {
        put(o, "l(");
        for (int i = 0; i < (op->ncomp == 4 ? 4 : 1); i++) put(o, "%s0x%08x", i ? "," : "", op->imm[i]);
        put(o, ")");
    } else if (op->type == DXBC_OT_IMM64) {
        put(o, "d(");
        for (int i = 0; i < (op->ncomp == 1 ? 1 : 2); i++) put(o, "%s0x%08x%08x", i ? "," : "", op->imm[2 * i + 1], op->imm[2 * i]);
        put(o, ")");
    } else {
        static const char *const pre[DXBC_OT_COUNT] = {
            "r", "v", "o", "x", "l", "d", "s", "t", "cb", "icb", "label", "vPrim", "oDepth", "null", "rasterizer", "oMask",
            "m", "fb", "ft", "fp", "fi", "fo", "vOutputControlPointID", "vForkInstanceID", "vJoinInstanceID", "vicp", "vocp",
            "vpc", "vDomain", "this", "u", "g", "vThreadID", "vThreadGroupID", "vThreadIDInGroup", "vCoverage",
            "vThreadIDInGroupFlattened", "vGSInstanceID", "oDepthGE", "oDepthLE", "vCycleCounter", "oStencilRef",
            "vInnerCoverage",
        };
        put(o, "%s", op->type < DXBC_OT_COUNT ? pre[op->type] : "?");
        /* A register's number follows its name, and further dimensions go in
         * brackets (r0, vpc3, cb0[3], x0[r1.x + 0]); the per-vertex arrays
         * bracket all of theirs (v[1][0], vicp[2][1]), and so does a relative
         * first index and the immediate constant buffer (icb[r0.x + 0]). */
        int d = 0;
        if (op->dims >= 1) {
            int bracket_all = op->type == DXBC_OT_ICB || op->idx[0].rel >= 0 ||
                              ((op->type == DXBC_OT_INPUT || op->type == DXBC_OT_OUTPUT || op->type == DXBC_OT_INPUT_CP ||
                                op->type == DXBC_OT_OUTPUT_CP) && op->dims > 1);
            if (bracket_all) { put(o, "["); put_index(o, in, op, 0); put(o, "]"); }
            else put(o, "%u", op->idx[0].imm);
            d = 1;
        }
        for (; d < op->dims; d++) { put(o, "["); put_index(o, in, op, d); put(o, "]"); }
        if (op->ncomp == 4) {
            if (op->sel == DXBC_SEL_MASK) {
                put(o, ".");
                for (int i = 0; i < 4; i++) if (op->mask >> i & 1) put(o, "%c", comp[i]);
            } else if (op->sel == DXBC_SEL_SWIZZLE) put(o, ".%c%c%c%c", comp[op->swz[0]], comp[op->swz[1]], comp[op->swz[2]], comp[op->swz[3]]);
            else put(o, ".%c", comp[op->swz[0]]);
        }
    }
    if (op->mod & DXBC_MOD_ABS) put(o, "|");
}

static void put_mask_reg(out_t *o, const dxbc_inst *in) { put(o, " "); put_operand(o, in, 0); }

static void put_inst(out_t *o, const dxbc_inst *in) {
    uint32_t op = in->opcode;
    const char *name = dxbc_opcode_name(op);
    if (op == DXBC_CUSTOMDATA) {
        if (in->dcl[0] == 3) {                 /* a vec4 a line, as fxc lists it */
            put(o, "dcl_immediateConstantBuffer {");
            for (uint32_t i = 0; i + 3 < in->ndata || (i == 0 && !in->ndata); i += 4) {
                if (!in->ndata) break;
                put(o, "%s{ 0x%08x, 0x%08x, 0x%08x, 0x%08x}%s", i ? "\n                              " : " ",
                    in->data[i], in->data[i + 1], in->data[i + 2], in->data[i + 3], i + 4 < in->ndata ? "," : " }");
            }
        } else put(o, "customdata %u, %u dwords", in->dcl[0], in->ndata);
        return;
    }
    if (!name) { put(o, "opcode_%u", op); return; }
    switch (op) {
    case DXBC_DCL_GLOBAL_FLAGS: {
        static const char *const f[] = { "refactoringAllowed", "enableDoublePrecisionFloatOps", "forceEarlyDepthStencil",
                                         "enableRawAndStructuredBuffers", "skipOptimization", "enableMinimumPrecision",
                                         "enable11_1DoubleExtensions", "enable11_1ShaderExtensions" };
        put(o, "%s ", name);
        int first = 1;
        for (int i = 0; i < 8; i++) if (in->controls >> i & 1) put(o, "%s%s", first ? "" : " | ", f[i]), first = 0;
        return;
    }
    case DXBC_DCL_CONSTANT_BUFFER:
        put(o, "%s CB%u[%u], %s", name, in->op[0].idx[0].imm, in->op[0].idx[1].imm, (in->controls & 1) ? "dynamicIndexed" : "immediateIndexed");
        return;
    case DXBC_DCL_SAMPLER: {
        static const char *const m[] = { "mode_default", "mode_comparison", "mode_mono" };
        put(o, "%s s%u, %s", name, in->op[0].idx[0].imm, m[in->controls & 3 ? (in->controls & 3) % 3 : 0]);
        return;
    }
    case DXBC_DCL_RESOURCE: case DXBC_DCL_UAV_TYPED: {
        uint32_t dim = in->controls & 31;
        put(o, "%s_%s", op == DXBC_DCL_RESOURCE ? "dcl_resource" : "dcl_uav_typed", dim < 13 ? g_dims[dim] : "?");
        if (dim == 4 || dim == 9) put(o, "(%u)", in->controls >> 5 & 0x7F);         /* the samples */
        put(o, " (");
        for (int i = 0; i < 4; i++) { uint32_t rt = in->ret_token >> (4 * i) & 15; put(o, "%s%s", i ? "," : "", rt < 10 ? g_rets[rt] : "?"); }
        put(o, ")");
        put_mask_reg(o, in);
        return;
    }
    case DXBC_DCL_INPUT_PS: case DXBC_DCL_INPUT_PS_SGV: case DXBC_DCL_INPUT_PS_SIV: {
        uint32_t m = in->controls & 15;
        put(o, "%s %s", name, m < 8 ? g_interp[m] : "?");
        put_mask_reg(o, in);
        if (op != DXBC_DCL_INPUT_PS) put(o, ", %s", in->dcl[0] < 23 ? g_sysvals[in->dcl[0]] : "?");
        return;
    }
    case DXBC_DCL_INPUT_SGV: case DXBC_DCL_INPUT_SIV: case DXBC_DCL_OUTPUT_SGV: case DXBC_DCL_OUTPUT_SIV:
        put(o, "%s", name);
        put_mask_reg(o, in);
        put(o, ", %s", in->dcl[0] < 23 ? g_sysvals[in->dcl[0]] : "?");
        return;
    case DXBC_DCL_TEMPS: case DXBC_DCL_MAX_OUTPUT_VERTEX_COUNT: case DXBC_DCL_HS_FORK_INSTANCE_COUNT:
    case DXBC_DCL_HS_JOIN_INSTANCE_COUNT: case DXBC_DCL_GS_INSTANCE_COUNT:
        put(o, "%s %u", name, in->dcl[0]);
        return;
    case DXBC_DCL_INDEXABLE_TEMP: put(o, "%s x%u[%u], %u", name, in->dcl[0], in->dcl[1], in->dcl[2]); return;
    case DXBC_DCL_THREAD_GROUP: put(o, "%s %u, %u, %u", name, in->dcl[0], in->dcl[1], in->dcl[2]); return;
    case DXBC_DCL_GS_INPUT_PRIMITIVE: {
        static const char *const p[] = { "undefined", "point", "line", "triangle", "?", "?", "lineadj", "triangleadj" };
        uint32_t v = in->controls & 63;
        if (v >= 8) put(o, "%s patch%u", name, v - 7);
        else put(o, "%s %s", name, p[v]);
        return;
    }
    case DXBC_DCL_GS_OUTPUT_TOPOLOGY: {
        static const char *const p[] = { "undefined", "pointlist", "linelist", "linestrip", "trianglelist", "trianglestrip" };
        uint32_t v = in->controls & 127;
        put(o, "%s %s", name, v < 6 ? p[v] : "?");
        return;
    }
    case DXBC_DCL_UAV_RAW: case DXBC_DCL_RESOURCE_RAW: case DXBC_DCL_STREAM: case DXBC_DCL_INPUT: case DXBC_DCL_OUTPUT:
        put(o, "%s", name);
        put_mask_reg(o, in);
        return;
    case DXBC_DCL_UAV_STRUCTURED: case DXBC_DCL_RESOURCE_STRUCTURED: case DXBC_DCL_TGSM_RAW: case DXBC_DCL_INDEX_RANGE:
        put(o, "%s", name);
        put_mask_reg(o, in);
        put(o, op == DXBC_DCL_INDEX_RANGE ? " %u" : ", %u", in->dcl[0]);
        return;
    case DXBC_DCL_TGSM_STRUCTURED:
        put(o, "%s", name);
        put_mask_reg(o, in);
        put(o, ", %u, %u", in->dcl[0], in->dcl[1]);
        return;
    case DXBC_DCL_INPUT_CP_COUNT: case DXBC_DCL_OUTPUT_CP_COUNT:
        put(o, "%s %u", name, in->controls & 63);
        return;
    case DXBC_DCL_TESS_DOMAIN: {
        static const char *const d[] = { "domain_undefined", "domain_isoline", "domain_tri", "domain_quad" };
        put(o, "%s %s", name, d[in->controls & 3]);
        return;
    }
    case DXBC_DCL_TESS_PARTITIONING: {
        static const char *const d[] = { "partitioning_undefined", "partitioning_integer", "partitioning_pow2",
                                         "partitioning_fractional_odd", "partitioning_fractional_even", "?", "?", "?" };
        put(o, "%s %s", name, d[in->controls & 7]);
        return;
    }
    case DXBC_DCL_TESS_OUTPUT_PRIMITIVE: {
        static const char *const d[] = { "output_undefined", "output_point", "output_line", "output_triangle_cw",
                                         "output_triangle_ccw", "?", "?", "?" };
        put(o, "%s %s", name, d[in->controls & 7]);
        return;
    }
    case DXBC_DCL_HS_MAX_TESSFACTOR: put(o, "%s l(0x%08x)", name, in->dcl[0]); return;
    case DXBC_DCL_FUNCTION_BODY: case DXBC_DCL_FUNCTION_TABLE: case DXBC_DCL_INTERFACE:
        put(o, "%s", name);
        return;
    }
    /* an instruction */
    put(o, "%s", name);
    if (op == DXBC_SYNC) {
        if (in->controls & 8) put(o, "_uglobal");
        if (in->controls & 4) put(o, "_ugroup");
        if (in->controls & 2) put(o, "_g");
        if (in->controls & 1) put(o, "_t");
    }
    switch (op) {
    case DXBC_BREAKC: case DXBC_CALLC: case DXBC_CONTINUEC: case DXBC_DISCARD: case DXBC_IF: case DXBC_RETC:
        put(o, in->test_nz ? "_nz" : "_z");
    }
    if (in->saturate) put(o, "_sat");
    /* sample_aoffimmi_indexable(1,-2,0)(texture2d)(float,float,float,float) */
    if (in->has_offset) put(o, "_aoffimmi");
    if (in->res_dim) put(o, "_indexable");
    if (in->has_offset) put(o, "(%d,%d,%d)", in->offset[0], in->offset[1], in->offset[2]);
    if (in->res_dim) {
        put(o, "(%s", in->res_dim < 13 ? g_dims[in->res_dim] : "?");
        if (in->res_dim == 12) put(o, ", stride=%u", in->res_stride);
        put(o, ")");
    }
    if (in->res_ret[0]) {
        put(o, "(");
        for (int i = 0; i < 4; i++) put(o, "%s%s", i ? "," : "", in->res_ret[i] < 10 ? g_rets[in->res_ret[i]] : "?");
        put(o, ")");
    }
    if (op == DXBC_RESINFO) { static const char *const r[] = { "", "_rcpFloat", "_uint" }; put(o, "%s", r[in->controls & 3 ? (in->controls & 3) % 3 : 0]); }
    if (op == DXBC_SAMPLE_INFO && (in->controls & 1)) put(o, "_uint");
    for (int i = 0; i < in->nops; i++) {
        put(o, i ? ", " : " ");
        put_operand(o, in, i);
    }
    if (!in->nops) put(o, " ");
}

char *dxbc_disassemble(const dxbc_shader *s) {
    static const char *const kind[] = { "ps", "vs", "gs", "hs", "ds", "cs" };
    out_t o = { 0 };
    put(&o, "%s_%d_%d\n", s->type <= DXBC_CS ? kind[s->type] : "?", s->major, s->minor);
    int depth = 0;
    for (size_t at = 0; at < s->ncode;) {
        dxbc_inst in;
        uint32_t n = dxbc_decode(s->code + at, s->ncode - at, &in);
        if (!n) { put(&o, "(undecodable at dword %zu: 0x%08x)\n", at, s->code[at]); break; }
        uint32_t op = in.opcode;
        if (op == DXBC_ENDIF || op == DXBC_ENDLOOP || op == DXBC_ENDSWITCH || op == DXBC_ELSE) depth--;
        for (int i = 0; i < depth; i++) put(&o, "  ");
        put_inst(&o, &in);
        put(&o, "\n");
        if (op == DXBC_IF || op == DXBC_LOOP || op == DXBC_SWITCH || op == DXBC_ELSE) depth++;
        at += n;
    }
    return o.s;
}
