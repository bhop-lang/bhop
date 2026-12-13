/* Target-independent Low IR (LIR) between KIR and native machine-code emitters.
 * See docs/native-backend.md. */
#ifndef BHOPC_LIR_H
#define BHOPC_LIR_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "kir.h"
#include "target.h"

typedef uint32_t LirVReg;   /* virtual register ID; 0 means unused/void */
typedef uint32_t LirBlockId;
typedef uint32_t LirSlotId;
typedef uint32_t LirFuncId;

typedef enum LirType {
    LT_VOID = 0,
    LT_I8,
    LT_I16,
    LT_I32,
    LT_I64,
    LT_F32,
    LT_F64,
    LT_PTR,
    LT_V128,            /* 128-bit SIMD vector value (ARM64 Q / V register) */
} LirType;

/* Flag OR'd into LirFunc.call_arg_tys[] entries for the low half of a 16-byte
 * aligned C ABI argument (e.g. __int128 / bhop_i128), which AAPCS64 Linux aligns
 * to an even GPR pair (x2n, x2n+1) and 16-byte stack boundary. */
enum {
    LARG_ALIGN16 = 0x80u, LARG_SYSV_STACK_STR = 0x40u,
    LARG_STACK8 = 0x20u,    /* Darwin ARM64 unnamed argument, in an eight-byte stack slot */
    LARG_GPR = 0x10u,       /* Windows ARM64 variadic call, including named FP arguments */
    LARG_TYPE_MASK = 0x0Fu,
};

typedef enum LirCond {
    LC_EQ = 0,
    LC_NE,
    LC_SLT,
    LC_SLE,
    LC_SGT,
    LC_SGE,
    LC_ULT,
    LC_ULE,
    LC_UGT,
    LC_UGE,
} LirCond;

typedef enum LirOp {
    LI_CONST = 0,       /* dst = imm64 */
    LI_RODATA_ADDR,     /* dst = &rodata[imm64] */
    LI_DATA_ADDR,       /* dst = &data[imm64] */
    LI_SYM_ADDR,        /* dst = &symbol(callee) */
    LI_FRAME_ADDR,      /* dst = frame pointer (x29 / rbp) */
    LI_SLOT_ADDR,       /* dst = &slot[slot] + imm64 */
    LI_LOAD,            /* dst = *(ty *)a */
    LI_STORE,           /* *(ty *)a = b */
    LI_ADD,             /* dst = a + b */
    LI_SUB,             /* dst = a - b */
    LI_MUL,             /* dst = a * b */
    LI_SMULH,           /* dst = (int128(a) * int128(b)) >> 64 (signed 64-bit high mul) */
    LI_UMULH,           /* dst = (uint128(a) * uint128(b)) >> 64 (unsigned 64-bit high mul) */
    LI_SDIV,            /* dst = a / b (signed, traps on div0/overflow) */
    LI_UDIV,            /* dst = a / b (unsigned, traps on div0) */
    LI_SREM,            /* dst = a % b (signed, traps on div0/overflow) */
    LI_UREM,            /* dst = a % b (unsigned, traps on div0) */
    LI_ADD_OVF,         /* dst = a + b (traps on overflow; cond: 1=signed, 0=unsigned) */
    LI_SUB_OVF,         /* dst = a - b (traps on overflow; cond: 1=signed, 0=unsigned) */
    LI_MUL_OVF,         /* dst = a * b (traps on overflow; cond: 1=signed, 0=unsigned) */
    LI_AND,             /* dst = a & b */
    LI_OR,              /* dst = a | b */
    LI_XOR,             /* dst = a ^ b */
    LI_SHL,             /* dst = a << b */
    LI_ASHR,            /* dst = a >> b (arithmetic) */
    LI_LSHR,            /* dst = a >> b (logical) */
    LI_NEG,             /* dst = -a (cond: 1=checked overflow) */
    LI_NOT,             /* dst = ~a */
    LI_CLZ,             /* dst(i32) = leading zeros of a (of width src_ty) */
    LI_CTZ,             /* dst(i32) = trailing zeros of a (of width src_ty) */
    LI_ICMP,            /* dst(i8) = (a <cond> b) of type ty */
    LI_SEXT,            /* dst(ty) = sign-extend a (from src_ty) */
    LI_ZEXT,            /* dst(ty) = zero-extend a (from src_ty) */
    LI_TRUNC,           /* dst(ty) = truncate a */
    LI_FADD,            /* dst(f32/f64) = a + b */
    LI_FSUB,            /* dst(f32/f64) = a - b */
    LI_FMUL,            /* dst(f32/f64) = a * b */
    LI_FDIV,            /* dst(f32/f64) = a / b */
    LI_FNEG,            /* dst(f32/f64) = -a */
    LI_FSQRT,           /* dst(f32/f64) = sqrt(a) */
    LI_FRINT,           /* dst(f32/f64) = round(a) (cond: 0=floor, 1=ceil, 2=trunc, 3=round) */
    LI_FABS,            /* dst(f32/f64) = fabs(a) (clears sign bit, incl. NaN) */
    LI_FMIN,            /* dst(f32/f64) = IEEE 754-2019 minimum(a, b) */
    LI_FMAX,            /* dst(f32/f64) = IEEE 754-2019 maximum(a, b) */
    LI_FMA,             /* dst(f32/f64) = fma(a, b, call_args[first_arg]) (nargs = 1) */
    LI_FCMP,            /* dst(i8) = (a <cond> b) of float src_ty */
    LI_ITOF,            /* dst(ty=f32/f64) = int-to-float(a of src_ty, cond: 1=signed) */
    LI_FTOI,            /* dst(ty=int) = float-to-int(a of src_ty, cond: 1=signed) */
    LI_FEXT,            /* dst(f64) = (f64)a(f32) */
    LI_FTRUNC,          /* dst(f32) = (f32)a(f64) */
    LI_F16_TO_F32,      /* dst(f32) = f16_to_f32(a(i16)) */
    LI_F32_TO_F16,      /* dst(i16) = f32_to_f16(a(f32)) */
    LI_BF16_TO_F32,     /* dst(f32) = bf16_to_f32(a(i16)) */
    LI_F32_TO_BF16,     /* dst(i16) = f32_to_bf16(a(f32)) */
    LI_BITCAST,         /* dst(ty) = bitcast(a(src_ty)) between int and float of same width */
    LI_CALL,            /* dst = call sym(args[0..nargs-1]); optional b = C ABI x8 sret ptr */
    LI_CALL_INDIRECT,   /* dst = (*a)(args[0..nargs-1]); optional b = C ABI x8 sret ptr */
    LI_GET_RET1,        /* dst = x1 (second 64-bit return register, immediately after LI_CALL) */
    LI_MEMCPY,          /* memcpy(dst_ptr=a, src_ptr=b, len=imm64) */
    LI_MEMZERO,         /* memset(dst_ptr=a, 0, len=imm64) */
    LI_V16_BINOP,       /* *(u8[imm]*)a = op(*(u8[imm]*)b, call_args[first_arg]); src_ty=1 if arg2 scalar */
    LI_VF_BINOP,        /* *(f32/f64[imm]*)a = op(*(f32/f64[imm]*)b, call_args[first_arg]); ty=LT_F32/LT_F64, cond=0..3(add/sub/mul/div), src_ty=1 if arg2 scalar */
    LI_VDUP,            /* dst(v128) = broadcast(a(src_ty=f32/f64)) */
    LI_VFADD,           /* dst(v128) = a(v128) + b(v128) (lane src_ty=f32/f64) */
    LI_VFSUB,           /* dst(v128) = a(v128) - b(v128) (lane src_ty=f32/f64) */
    LI_VFMUL,           /* dst(v128) = a(v128) * b(v128) (lane src_ty=f32/f64) */
    LI_VFDIV,           /* dst(v128) = a(v128) / b(v128) (lane src_ty=f32/f64) */
    LI_VZIP1,           /* dst(v128) = zip1(a(v128), b(v128)) (lane src_ty=f32/f64) */
    LI_VZIP2,           /* dst(v128) = zip2(a(v128), b(v128)) (lane src_ty=f32/f64) */
    LI_VFSQRT,          /* dst(v128) = fsqrt(a(v128)) (lane src_ty=f32/f64) */
    LI_VFABS,           /* dst(v128) = fabs(a(v128)) (lane src_ty=f32/f64) */
    LI_VFFLOOR,         /* dst(v128) = floor(a(v128)) (lane src_ty=f32/f64) */
    LI_VFMIN,           /* dst(v128) = fmin(a(v128), b(v128)) (lane src_ty=f32/f64) */
    LI_VFMAX,           /* dst(v128) = fmax(a(v128), b(v128)) (lane src_ty=f32/f64) */
    LI_VFMLA,           /* dst(v128) = call_args[first_arg] + a * b (lane src_ty=f32/f64, nargs=1) */
    LI_VFMLS,           /* dst(v128) = call_args[first_arg] - a * b (lane src_ty=f32/f64, nargs=1) */
    LI_VZERO,           /* dst(v128) = 0 */
    LI_VADD,            /* dst(v128) = a(v128) + b(v128) (wrapping int lane src_ty=i8/i16/i32/i64) */
    LI_VSUB,            /* dst(v128) = a(v128) - b(v128) (wrapping int lane src_ty=i8/i16/i32/i64) */
    LI_VMUL,            /* dst(v128) = a(v128) * b(v128) (wrapping int lane src_ty=i8/i16/i32) */
    LI_VAND,            /* dst(v128) = a(v128) & b(v128) */
    LI_VOR,             /* dst(v128) = a(v128) | b(v128) */
    LI_VXOR,            /* dst(v128) = a(v128) ^ b(v128) */
    LI_VADDV,           /* dst(ty=i8/i16/i32/i64) = horizontal wrapping sum of a(v128) */
    LI_V16_ANY,         /* dst(i8) = any(*(bool[imm]*)a) (imm=16 or 32) */
    LI_V16_ALL,         /* dst(i8) = all(*(bool[imm]*)a) (imm=16 or 32) */
    LI_V16_BITMASK,     /* dst(i64) = bitmask(*(bool[imm]*)a) (imm=16 or 32) */
    LI_CHECK_BOUNDS,    /* trap if (uint64_t)a >= (uint64_t)b (no block split!) */
    LI_CHECK_SOME,      /* trap if (uint8_t)a == 0 (no block split!) */
    LI_SELECT,          /* dst = (call_args[first_arg] != 0) ? a : b (nargs = 1) */
    LI_TRAP,            /* unconditional trap */
    LI_VSMIN,           /* dst(v128) = smin(a(v128), b(v128)) (signed i32x4 lane) */
    LI_VSMAX,           /* dst(v128) = smax(a(v128), b(v128)) (signed i32x4 lane) */
    LI_VADD_OVF,        /* dst(v128) = a(v128) +_ovf b(v128) (checked signed i32x4; traps on any lane overflow) */
    LI_VCMEQ_U8,        /* dst(v128) = (a.16b == b.16b) ? 1 : 0 per byte (cond=1 for !=) */
    LI_ROR_IMM,         /* dst(i32/i64) = rotate a right by imm bits */
    LI_BSWAP,           /* dst(i32/i64) = byte-swap a */
    LI_ROL,             /* dst(i32/i64) = rotate a left by (b & (bits-1)) bits */
    LI_ROR,             /* dst(i32/i64) = rotate a right by (b & (bits-1)) bits */
    /* Packed integer operations used by the x86-64 late loop vectorizer. */
    LI_VSHL_BYTES, LI_VSHR_BYTES, /* shift a by imm bytes, filling with zero */
    LI_VPACK_I32_I16,   /* pack a then b, saturating signed lanes */
    LI_VEQ_I32,         /* all-ones mask for equal lanes */
    LI_VSIGN_MASK_I32,  /* scalar low four bits are the lane sign bits */
    LI_VANDNOT,         /* (~a) & b */
    LI_VMAX_I16,        /* signed maximum of eight pairs */
    LI_VLSHR_I32,       /* logical lane-wise right shift by imm bits */
    LI_VSHL_I32,        /* lane-wise left shift by imm bits */
    LI_VZIP_LO_I16, LI_VZIP_HI_I16, /* interleave low or high halves */
    LI_VLAST_U16,       /* zero-extend the last lane into a scalar */
    LI_VDUP_LAST_I16,   /* broadcast the last word to all lanes */
    LI_VSMINV,          /* dst(i32) = horizontal signed min (cond=0) or max (cond=1) of a(v128) */
    LI_VGATHER4_I32,    /* dst(v128) = [*(i32*)(a + 0), *(i32*)(a + imm), *(i32*)(a + 2*imm), *(i32*)(a + 3*imm)] */
    /* ARMv8 hardware SHA-256 / SHA-512 vector intrinsics (128-bit LT_V128). */
    LI_SHA256H,         /* dst(v128) = sha256h(a, b, call_args[first_arg]) (nargs=1) */
    LI_SHA256H2,        /* dst(v128) = sha256h2(a, b, call_args[first_arg]) (nargs=1) */
    LI_SHA256SU0,       /* dst(v128) = sha256su0(a, b) */
    LI_SHA256SU1,       /* dst(v128) = sha256su1(a, b, call_args[first_arg]) (nargs=1) */
    LI_SHA512H,         /* dst(v128) = sha512h(a, b, call_args[first_arg]) (nargs=1) */
    LI_SHA512H2,        /* dst(v128) = sha512h2(a, b, call_args[first_arg]) (nargs=1) */
    LI_SHA512SU0,       /* dst(v128) = sha512su0(a, b) */
    LI_SHA512SU1,       /* dst(v128) = sha512su1(a, b, call_args[first_arg]) (nargs=1) */
    LI_VEXT8,           /* dst(v128) = {a[1], b[0]} (NEON EXT.16B #8) */
    /* x86-64 SHA-NI + SSSE3 vector intrinsics (128-bit LT_V128). */
    LI_X86_SHA256RNDS2, /* dst(v128) = sha256rnds2(a, b, call_args[first_arg]) (nargs=1) */
    LI_X86_SHA256MSG1,  /* dst(v128) = sha256msg1(a, b) */
    LI_X86_SHA256MSG2,  /* dst(v128) = sha256msg2(a, b) */
    LI_X86_PALIGNR4,    /* dst(v128) = palignr(a, b, 4) */
    LI_PHI,             /* dst(ty) = phi(phi_args[first_arg .. first_arg + nargs]) */
} LirOp;

enum {
    LCF_READONLY     = 1,
    LCF_RO_SRET      = 2,
    LCF_ARG_MEM_ONLY = 4, /* writes only through pointer args / fresh allocations (no globals/external) */
    LCF_ARG_SHALLOW  = 8, /* writes only direct fields of pointer args (no nested deref/index/heap writes) */
    LCF_TASK_LOCAL_BASE = 16, /* resolves this compilation unit's initializer image in the current task */
    LCF_RECENT_BYTE_COPY = 32, /* x86 selection hint for unit-size bhop_buf_copy */
}; /* LI_CALL flags in LirInst.cond */

static inline bool lir_has_call_args(uint8_t op)
{
    return op == LI_CALL || op == LI_CALL_INDIRECT ||
           op == LI_V16_BINOP || op == LI_VF_BINOP ||
           op == LI_SELECT || op == LI_FMA ||
           op == LI_VFMLA || op == LI_VFMLS ||
           op == LI_SHA256H || op == LI_SHA256H2 || op == LI_SHA256SU1 ||
           op == LI_SHA512H || op == LI_SHA512H2 || op == LI_SHA512SU1 ||
           op == LI_X86_SHA256RNDS2;
}

/* C aggregate operands remain addresses in the LIR. The SysV boundary
 * marshals them by value from the original source layout. Index zero is
 * the LIR result buffer when result is nonzero. */
typedef struct LirCSignature {
    TypeId result;
    TypeId args[];
} LirCSignature;

/* AAPCS64 homogeneous floating-point aggregates are kept in addressable
 * BunnyHopper storage and marshalled to SIMD registers or the caller stack. */
typedef struct Arm64Hfa {
    uint8_t width, count, align;
} Arm64Hfa;
typedef struct Arm64HfaSignature {
    Arm64Hfa result;
    Arm64Hfa args[];
} Arm64HfaSignature;

typedef struct LirInst {
    uint8_t op;         /* LirOp */
    uint8_t ty;         /* LirType (result / operand width) */
    uint8_t src_ty;     /* LirType (for SEXT/ZEXT/ICMP operand width) */
    uint8_t cond;       /* LirCond, signed flag, or LCF_* for LI_CALL */
    LirVReg dst;
    LirVReg a;
    LirVReg b;
    LirSlotId slot;
    uint64_t imm;
    const LirCSignature *c_signature;
    Arm64HfaSignature *arm64_hfas;
    const char *callee; /* LI_CALL target symbol name (without leading '_') */
    uint32_t first_arg; /* index into LirFunc.call_args */
    uint32_t nargs;
    uint32_t file_id;   /* 1-based index into LirProgram.debug_files, or 0 */
    uint32_t line;      /* 1-based source line, or 0 */
    uint32_t col;       /* 1-based source column, or 0 */
} LirInst;

typedef enum LirTermKind {
    LTERM_NONE = 0,
    LTERM_JMP,          /* goto target */
    LTERM_BR,           /* if (cond_reg != 0) goto target else goto other */
    LTERM_RET,          /* return val_reg (or void if 0) */
    LTERM_UNREACHABLE,  /* trap */
} LirTermKind;

typedef struct LirTerm {
    uint8_t kind;
    LirVReg val;        /* LTERM_BR condition or LTERM_RET value (x0) */
    LirVReg val2;       /* optional second LTERM_RET value (x1) for 9..16B reg-pair returns */
    LirBlockId target;
    LirBlockId other;
} LirTerm;

typedef struct LirBlock {
    Vec(LirInst) insts;
    LirTerm term;
} LirBlock;

typedef struct LirSlot {
    uint32_t size;
    uint32_t align;
    int32_t offset;     /* assigned by backend relative to frame pointer */
    bool is_phi;        /* synthetic slot created by out-of-SSA phi destruction */
} LirSlot;

typedef enum LirDebugType {
    LDT_NONE = 0,
    LDT_I8, LDT_I16, LDT_I32, LDT_I64,
    LDT_U8, LDT_U16, LDT_U32, LDT_U64,
    LDT_F32, LDT_F64, LDT_BOOL, LDT_CHAR,
    LDT_PTR, LDT_STR,
    LDT_COUNT,
} LirDebugType;

typedef enum LirDebugCompKind {
    LDTK_STRUCT = 1,
    LDTK_SLICE  = 2,
    LDTK_PTR    = 3,
} LirDebugCompKind;

typedef struct LirDebugField {
    const char *name;
    uint32_t offset;
    uint32_t dbg_type;  /* LirDebugType or >= LDT_COUNT */
} LirDebugField;

typedef struct LirDebugCompType {
    uint32_t bhop_type; /* TypeId for deduplication */
    uint8_t kind;       /* LirDebugCompKind */
    const char *name;
    uint32_t size;
    uint32_t elem_type; /* for LDTK_SLICE */
    uint32_t first_field;
    uint32_t nfields;
} LirDebugCompType;

typedef struct LirDebugVar {
    const char *name;
    LirSlotId slot;
    uint32_t dbg_type;  /* LirDebugType or >= LDT_COUNT */
    bool is_param;
    bool by_ptr;        /* slot holds a pointer to the value */
} LirDebugVar;

typedef struct LirPhiArg {
    LirBlockId pred;
    LirVReg    val;
} LirPhiArg;

typedef struct LirFunc {
    LirCSignature *c_signature;
    Arm64HfaSignature *arm64_hfas;
    const char *name;      /* internal symbol name without platform prefix (e.g. "bhop_main", "kf_1") */
    const char *debug_sym; /* optional BunnyHopper debug symbol name for object output (NULL => use name) */
    bool arm64_indirect_result; /* incoming result address in x8 */
    bool exported;      /* global linkage if true, local if false */
    bool keep;          /* keep symbol alive under linker dead-stripping */
    uint8_t ret_ty;     /* LirType */
    Vec(uint8_t) param_tys;
    Vec(LirSlot) slots;
    Vec(LirDebugVar) debug_vars;
    Vec(LirBlock) blocks;
    Vec(LirVReg) call_args;
    Vec(uint8_t) call_arg_tys;  /* LirType per call argument (for GPR vs FP regs) */
    Vec(LirPhiArg) phi_args;    /* incoming (pred, val) pairs for LI_PHI instructions */
    uint32_t nvregs;    /* virtual registers 1 .. nvregs */
} LirFunc;

typedef struct LirDataReloc {
    uint32_t offset;    /* byte offset in LirProgram.data (8-byte pointer slot) */
    const char *symbol; /* target symbol name (NULL if is_data/is_rodata) */
    int64_t addend;     /* explicit addend (needed for ELF RELA; Mach-O also uses in-place) */
    bool is_rodata;
    bool is_data;
} LirDataReloc;

typedef struct LirProgram {
    Vec(LirFunc *) funcs;
    Vec(uint8_t) rodata;
    Vec(uint8_t) data;
    Vec(LirDataReloc) data_relocs;
    Vec(const char *) debug_files;
    Vec(LirDebugCompType) debug_types;
    Vec(LirDebugField) debug_fields;
} LirProgram;

/* Lowers a KIR program to LIR. Returns NULL and reports an error if a construct
 * outside the currently supported native-backend milestone is encountered. */
LirProgram *lir_lower_program(Compiler *c, const KirProgram *kp, const TargetSpec *tgt);

/* Per-program LIR optimization diagnostics (for `--lir-stats`). */
typedef struct LirOptStats {
    uint64_t funcs_total;
    uint64_t funcs_empty_skipped;
    uint64_t licm_loops_seen;
    uint64_t licm_hoisted;
    uint64_t licm_skipped_call;
    uint64_t licm_skipped_alias;
    uint64_t cse_eliminated;
    uint64_t cse_loads_eliminated;
    uint64_t cse_invalidated_call;
    uint64_t bounds_eliminated;
    uint64_t ovf_eliminated;
    uint64_t dce_removed;
    uint64_t loops_vectorized;
    uint64_t ssa_slots_promoted;
    uint64_t ssa_phis_inserted;
    uint64_t ssa_consts_folded;
    uint64_t ssa_branches_folded;
    uint64_t ssa_dead_stores;
    uint64_t ssa_bounds_elim;
    uint64_t ssa_ovf_elim;
} LirOptStats;

/* Target-independent per-function LIR optimizer (SROA, forwarding, SimplifyCFG, LICM, prove, CSE). */
/* Select private slots for a register class. Only direct, full-width loads
 * and stores qualify. defs maps vregs to unique definitions;
 * NULL for an unknown or multiply-defined address conservatively rejects it. */
bool *lir_private_register_slots(Arena *arena, const LirFunc *f, const LirInst *const *defs, bool vector);
static inline bool *lir_private_scalar_slots(Arena *arena, const LirFunc *f, const LirInst *const *defs)
{
    return lir_private_register_slots(arena, f, defs, false);
}
typedef struct LirSlotFlow { uint64_t gen, kill, in, out; } LirSlotFlow;

void lir_solve_slot_flow(const LirFunc *f, LirSlotFlow *flow);
/* Number of enclosing natural loops per block, saturated at 255. */
uint8_t *lir_loop_depths(Arena *arena, const LirFunc *f, int32_t **dominators, bool **headers);
bool lir_is_cold_callee(const char *sym);
/* Lay out reachable blocks starting at entry. order has room for blocks.len entries. */
uint32_t lir_layout_blocks(Arena *arena, const LirFunc *f, const uint8_t *loop_depth, uint32_t *order);
void lir_opt_func(Arena *arena, LirFunc *f, LirOptStats *stats);
void lir_opt_program(Arena *arena, LirProgram *lp, LirOptStats *stats);
void lir_opt_stats_dump(const LirOptStats *stats, FILE *out);

/* Exact 64-bit Granlund-Montgomery constant-division solvers (for non-power-of-2 d in [2, INT64_MAX]). */
typedef struct LirMagicU64 {
    uint64_t mul;
    uint8_t pre_shift;
    uint8_t post_shift;
    bool add_ind;
} LirMagicU64;

typedef struct LirMagicS64 {
    uint64_t mul;
    uint8_t shift;
    bool add_self;
} LirMagicS64;

static inline bool lir_magic_u64(uint64_t d, LirMagicU64 *out)
{
    if (d < 2 || d > 0x7FFFFFFFFFFFFFFFULL || (d & (d - 1u)) == 0)
        return false;
    uint8_t pre = 0;
    uint64_t d_odd = d;
    while ((d_odd & 1u) == 0) { d_odd >>= 1; pre++; }
    __uint128_t max_x = ((__uint128_t)1 << (64u - pre)) - 1u;
    for (uint8_t sh = 0; sh < 64; sh++) {
        unsigned p = 64u + (unsigned)sh;
        __uint128_t two_p = (__uint128_t)1 << p;
        __uint128_t m = (two_p + d_odd - 1u) / d_odd;
        __uint128_t delta = m * d_odd - two_p;
        if (max_x * delta < two_p) {
            if (m <= UINT64_MAX) {
                *out = (LirMagicU64){ .mul = (uint64_t)m, .pre_shift = pre, .post_shift = sh, .add_ind = false };
                return true;
            }
            if (sh > 0 && m <= ((__uint128_t)1 << 65) - 1u) {
                *out = (LirMagicU64){ .mul = (uint64_t)m, .pre_shift = pre, .post_shift = sh, .add_ind = true };
                return true;
            }
        }
    }
    return false;
}

static inline bool lir_magic_s64(uint64_t d, LirMagicS64 *out)
{
    if (d < 2 || d > 0x7FFFFFFFFFFFFFFFULL || (d & (d - 1u)) == 0)
        return false;
    __uint128_t max_abs = (__uint128_t)1 << 63;
    for (uint8_t sh = 0; sh < 64; sh++) {
        unsigned p = 64u + (unsigned)sh;
        __uint128_t two_p = (__uint128_t)1 << p;
        __uint128_t m = (two_p + d - 1u) / d;
        __uint128_t delta = m * d - two_p;
        if (max_abs * delta < two_p && m <= UINT64_MAX) {
            bool add_self = (m >= ((__uint128_t)1 << 63));
            *out = (LirMagicS64){ .mul = (uint64_t)m, .shift = sh, .add_self = add_self };
            return true;
        }
    }
    return false;
}

/* Target-independent cold-block, loop-depth, and spill-cost analysis (lir_liveness.c). */
typedef struct LirLiveness {
    uint8_t *loop_depth;    /* [nblks] natural loop nesting depth */
    bool *loop_headers;     /* [nblks] */
    bool *is_cold;          /* [nblks] trap/cold-call-only blocks */
    uint32_t *v_spill_cost; /* [nv+1] loop-weighted def+use count */
    uint8_t *v_max_depth;   /* [nv+1] max non-cold loop depth of any def/use */
} LirLiveness;

LirLiveness lir_compute_liveness_weights(Arena *arena, const LirFunc *f);

/* Target-independent stack-slot coloring for non-escaping temporary slots.
 * Assigns negative frame-pointer offsets (`f->slots.items[i].offset`) for all
 * slots where `slot_needs_frame[i]` is true, packing non-interfering slots
 * with `i >= first_temp_slot` and `align <= max_color_align` into shared frame
 * buckets. Updates `*io_frame`. Returns false on invalid alignment or overflow. */
bool lir_color_stack_slots(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                           const bool *slot_needs_frame, uint32_t max_color_align,
                           uint64_t *io_frame);

/* Prints a human-readable dump of LIR (for `--dump-lir`). */
void lir_dump(const LirProgram *lp, FILE *out);

#endif
