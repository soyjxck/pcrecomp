/*
 * dxbc.h - Direct3D 10/11 shader bytecode (DXBC, shader models 4.0 to 5.0):
 * the container, its signatures, the instruction stream decoded, and a
 * listing in fxc's words (for traces and for checking the decoder against
 * fxc's own /Fc listings).
 *
 * Pure: no guest, no graphics API. The translation to GLSL is dxbc_glsl.c.
 */
#ifndef DXBC_H
#define DXBC_H

#include <stddef.h>
#include <stdint.h>

enum { DXBC_PS = 0, DXBC_VS, DXBC_GS, DXBC_HS, DXBC_DS, DXBC_CS };

/* A signature element (ISGN/OSGN/PCSG and their 1/5 forms). */
typedef struct {
    char name[32];
    uint32_t index;             /* the semantic's number */
    uint32_t sysval;            /* D3D_NAME */
    uint32_t comptype;          /* 1 uint, 2 int, 3 float */
    uint32_t reg;
    uint8_t mask, rwmask;       /* the components there; those written (outputs: never written) or read (inputs) */
    uint32_t stream;
} dxbc_sig;

#define DXBC_MAX_SIG 64
typedef struct {
    int type;                   /* DXBC_* */
    int major, minor;
    const uint32_t *code;       /* the instructions (SHDR/SHEX), after the version and length tokens */
    size_t ncode;               /* their dwords */
    dxbc_sig in[DXBC_MAX_SIG], out[DXBC_MAX_SIG], pc[DXBC_MAX_SIG];
    int nin, nout, npc;
    char why[128];              /* what was wrong, when parsing fails */
} dxbc_shader;

/* The container: 0 if it holds a shader of a model this reads. */
int dxbc_parse(const void *blob, size_t size, dxbc_shader *s);

/* ---- instructions ---- */
enum {                          /* operand types (D3D10_SB_OPERAND_TYPE) */
    DXBC_OT_TEMP = 0, DXBC_OT_INPUT, DXBC_OT_OUTPUT, DXBC_OT_INDEXABLE_TEMP, DXBC_OT_IMM32, DXBC_OT_IMM64, DXBC_OT_SAMPLER,
    DXBC_OT_RESOURCE, DXBC_OT_CB, DXBC_OT_ICB, DXBC_OT_LABEL, DXBC_OT_PRIMITIVE_ID, DXBC_OT_DEPTH, DXBC_OT_NULL,
    DXBC_OT_RASTERIZER, DXBC_OT_COVERAGE_OUT, DXBC_OT_STREAM, DXBC_OT_FUNCTION_BODY, DXBC_OT_FUNCTION_TABLE,
    DXBC_OT_INTERFACE, DXBC_OT_FUNCTION_INPUT, DXBC_OT_FUNCTION_OUTPUT, DXBC_OT_OUTPUT_CP_ID, DXBC_OT_FORK_INSTANCE_ID,
    DXBC_OT_JOIN_INSTANCE_ID, DXBC_OT_INPUT_CP, DXBC_OT_OUTPUT_CP, DXBC_OT_INPUT_PATCH_CONSTANT, DXBC_OT_DOMAIN_POINT,
    DXBC_OT_THIS, DXBC_OT_UAV, DXBC_OT_TGSM, DXBC_OT_THREAD_ID, DXBC_OT_THREAD_GROUP_ID, DXBC_OT_THREAD_ID_IN_GROUP,
    DXBC_OT_COVERAGE_IN, DXBC_OT_THREAD_ID_IN_GROUP_FLAT, DXBC_OT_GS_INSTANCE_ID, DXBC_OT_DEPTH_GE, DXBC_OT_DEPTH_LE,
    DXBC_OT_CYCLE_COUNTER, DXBC_OT_STENCIL_REF, DXBC_OT_INNER_COVERAGE, DXBC_OT_COUNT
};
enum { DXBC_SEL_MASK = 0, DXBC_SEL_SWIZZLE, DXBC_SEL_SELECT1 };
enum { DXBC_MOD_NEG = 1, DXBC_MOD_ABS = 2 };

typedef struct dxbc_operand {
    uint8_t type;               /* DXBC_OT_* */
    uint8_t ncomp;              /* 0, 1 or 4 */
    uint8_t sel;                /* DXBC_SEL_* (4 components) */
    uint8_t mask;               /* DXBC_SEL_MASK: x 1, y 2, z 4, w 8 */
    uint8_t swz[4];             /* SWIZZLE: each component's source; SELECT1: swz[0] */
    uint8_t mod;                /* DXBC_MOD_* */
    uint8_t dims;               /* index dimensions, 0 to 3 */
    struct {
        uint32_t imm;           /* the immediate part (0 when only relative) */
        int rel;                /* the relative part: an index into the instruction's operands, or -1 */
    } idx[3];
    uint32_t imm[4];            /* an immediate's values (IMM32: ncomp of them; IMM64: two doubles) */
} dxbc_operand;

#define DXBC_MAX_OPERANDS 16
typedef struct {
    uint32_t opcode;
    uint32_t len;               /* dwords, the opcode token included */
    uint32_t controls;          /* the opcode token's bits 11..23 */
    uint8_t saturate, test_nz, precise;
    /* extended opcode tokens */
    int8_t offset[3];           /* texel offsets (aoffimmi) */
    uint8_t has_offset, res_dim, res_ret[4];
    uint32_t res_stride;        /* a structured buffer's, from the extended token */
    int nops;                   /* the instruction's operands (relative ones follow, past nops) */
    int nall;
    dxbc_operand op[DXBC_MAX_OPERANDS];
    /* what a declaration carries besides its operand */
    uint32_t dcl[4];            /* counts, strides, system value names, ... */
    uint32_t ret_token;         /* a resource declaration's return types */
    const uint32_t *data;       /* customdata (an immediate constant buffer): its dwords */
    uint32_t ndata;
} dxbc_inst;

enum {                          /* opcodes (D3D10_SB_OPCODE / D3D11_SB_OPCODE) */
    DXBC_ADD = 0, DXBC_AND, DXBC_BREAK, DXBC_BREAKC, DXBC_CALL, DXBC_CALLC, DXBC_CASE, DXBC_CONTINUE, DXBC_CONTINUEC,
    DXBC_CUT, DXBC_DEFAULT, DXBC_DERIV_RTX, DXBC_DERIV_RTY, DXBC_DISCARD, DXBC_DIV, DXBC_DP2, DXBC_DP3, DXBC_DP4,
    DXBC_ELSE, DXBC_EMIT, DXBC_EMITTHENCUT, DXBC_ENDIF, DXBC_ENDLOOP, DXBC_ENDSWITCH, DXBC_EQ, DXBC_EXP, DXBC_FRC,
    DXBC_FTOI, DXBC_FTOU, DXBC_GE, DXBC_IADD, DXBC_IF, DXBC_IEQ, DXBC_IGE, DXBC_ILT, DXBC_IMAD, DXBC_IMAX, DXBC_IMIN,
    DXBC_IMUL, DXBC_INE, DXBC_INEG, DXBC_ISHL, DXBC_ISHR, DXBC_ITOF, DXBC_LABEL, DXBC_LD, DXBC_LD_MS, DXBC_LOG,
    DXBC_LOOP, DXBC_LT, DXBC_MAD, DXBC_MIN, DXBC_MAX, DXBC_CUSTOMDATA, DXBC_MOV, DXBC_MOVC, DXBC_MUL, DXBC_NE,
    DXBC_NOP, DXBC_NOT, DXBC_OR, DXBC_RESINFO, DXBC_RET, DXBC_RETC, DXBC_ROUND_NE, DXBC_ROUND_NI, DXBC_ROUND_PI,
    DXBC_ROUND_Z, DXBC_RSQ, DXBC_SAMPLE, DXBC_SAMPLE_C, DXBC_SAMPLE_C_LZ, DXBC_SAMPLE_L, DXBC_SAMPLE_D, DXBC_SAMPLE_B,
    DXBC_SQRT, DXBC_SWITCH, DXBC_SINCOS, DXBC_UDIV, DXBC_ULT, DXBC_UGE, DXBC_UMUL, DXBC_UMAD, DXBC_UMAX, DXBC_UMIN,
    DXBC_USHR, DXBC_UTOF, DXBC_XOR, DXBC_DCL_RESOURCE, DXBC_DCL_CONSTANT_BUFFER, DXBC_DCL_SAMPLER,
    DXBC_DCL_INDEX_RANGE, DXBC_DCL_GS_OUTPUT_TOPOLOGY, DXBC_DCL_GS_INPUT_PRIMITIVE, DXBC_DCL_MAX_OUTPUT_VERTEX_COUNT,
    DXBC_DCL_INPUT, DXBC_DCL_INPUT_SGV, DXBC_DCL_INPUT_SIV, DXBC_DCL_INPUT_PS, DXBC_DCL_INPUT_PS_SGV,
    DXBC_DCL_INPUT_PS_SIV, DXBC_DCL_OUTPUT, DXBC_DCL_OUTPUT_SGV, DXBC_DCL_OUTPUT_SIV, DXBC_DCL_TEMPS,
    DXBC_DCL_INDEXABLE_TEMP, DXBC_DCL_GLOBAL_FLAGS,
    DXBC_LOD = 108, DXBC_GATHER4, DXBC_SAMPLE_POS, DXBC_SAMPLE_INFO,
    DXBC_HS_DECLS = 113, DXBC_HS_CONTROL_POINT_PHASE, DXBC_HS_FORK_PHASE, DXBC_HS_JOIN_PHASE, DXBC_EMIT_STREAM,
    DXBC_CUT_STREAM, DXBC_EMITTHENCUT_STREAM, DXBC_INTERFACE_CALL, DXBC_BUFINFO, DXBC_DERIV_RTX_COARSE,
    DXBC_DERIV_RTX_FINE, DXBC_DERIV_RTY_COARSE, DXBC_DERIV_RTY_FINE, DXBC_GATHER4_C, DXBC_GATHER4_PO, DXBC_GATHER4_PO_C,
    DXBC_RCP, DXBC_F32TOF16, DXBC_F16TOF32, DXBC_UADDC, DXBC_USUBB, DXBC_COUNTBITS, DXBC_FIRSTBIT_HI, DXBC_FIRSTBIT_LO,
    DXBC_FIRSTBIT_SHI, DXBC_UBFE, DXBC_IBFE, DXBC_BFI, DXBC_BFREV, DXBC_SWAPC, DXBC_DCL_STREAM, DXBC_DCL_FUNCTION_BODY,
    DXBC_DCL_FUNCTION_TABLE, DXBC_DCL_INTERFACE, DXBC_DCL_INPUT_CP_COUNT, DXBC_DCL_OUTPUT_CP_COUNT, DXBC_DCL_TESS_DOMAIN,
    DXBC_DCL_TESS_PARTITIONING, DXBC_DCL_TESS_OUTPUT_PRIMITIVE, DXBC_DCL_HS_MAX_TESSFACTOR,
    DXBC_DCL_HS_FORK_INSTANCE_COUNT, DXBC_DCL_HS_JOIN_INSTANCE_COUNT, DXBC_DCL_THREAD_GROUP, DXBC_DCL_UAV_TYPED,
    DXBC_DCL_UAV_RAW, DXBC_DCL_UAV_STRUCTURED, DXBC_DCL_TGSM_RAW, DXBC_DCL_TGSM_STRUCTURED, DXBC_DCL_RESOURCE_RAW,
    DXBC_DCL_RESOURCE_STRUCTURED, DXBC_LD_UAV_TYPED, DXBC_STORE_UAV_TYPED, DXBC_LD_RAW, DXBC_STORE_RAW,
    DXBC_LD_STRUCTURED, DXBC_STORE_STRUCTURED, DXBC_ATOMIC_AND, DXBC_ATOMIC_OR, DXBC_ATOMIC_XOR, DXBC_ATOMIC_CMP_STORE,
    DXBC_ATOMIC_IADD, DXBC_ATOMIC_IMAX, DXBC_ATOMIC_IMIN, DXBC_ATOMIC_UMAX, DXBC_ATOMIC_UMIN, DXBC_IMM_ATOMIC_ALLOC,
    DXBC_IMM_ATOMIC_CONSUME, DXBC_IMM_ATOMIC_IADD, DXBC_IMM_ATOMIC_AND, DXBC_IMM_ATOMIC_OR, DXBC_IMM_ATOMIC_XOR,
    DXBC_IMM_ATOMIC_EXCH, DXBC_IMM_ATOMIC_CMP_EXCH, DXBC_IMM_ATOMIC_IMAX, DXBC_IMM_ATOMIC_IMIN, DXBC_IMM_ATOMIC_UMAX,
    DXBC_IMM_ATOMIC_UMIN, DXBC_SYNC, DXBC_DADD, DXBC_DMAX, DXBC_DMIN, DXBC_DMUL, DXBC_DEQ, DXBC_DGE, DXBC_DLT, DXBC_DNE,
    DXBC_DMOV, DXBC_DMOVC, DXBC_DTOF, DXBC_FTOD, DXBC_EVAL_SNAPPED, DXBC_EVAL_SAMPLE_INDEX, DXBC_EVAL_CENTROID,
    DXBC_DCL_GS_INSTANCE_COUNT, DXBC_ABORT, DXBC_DEBUG_BREAK,
    DXBC_DDIV = 210, DXBC_DFMA, DXBC_DRCP, DXBC_MSAD, DXBC_DTOI, DXBC_DTOU, DXBC_ITOD, DXBC_UTOD,
    DXBC_OPCODE_COUNT = 218
};

/* The instruction at tok (avail dwords there): its length in dwords, 0 if it is not one. */
uint32_t dxbc_decode(const uint32_t *tok, size_t avail, dxbc_inst *in);
/* fxc's name for an opcode, or NULL. */
const char *dxbc_opcode_name(uint32_t opcode);
/* The listing of a shader, fxc's words (malloc'd; NULL if it could not be decoded). */
char *dxbc_disassemble(const dxbc_shader *s);

#endif /* DXBC_H */
