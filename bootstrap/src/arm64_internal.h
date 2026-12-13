/* Internal shared types and declarations for ARM64 (AArch64) native codegen
 * (`arm64_emit.c`, `arm64_regalloc.c`). */
#ifndef BHOP_ARM64_INTERNAL_H
#define BHOP_ARM64_INTERNAL_H

#include "native.h"

#include <string.h>

typedef struct BranchFix {
    uint32_t inst_off;
    uint32_t target_bb;
    uint8_t kind;   /* 0=B, 1=CBNZ32, 2=B.cond, 3=CBZ32, 4=CBNZ64, 5=CBZ64, 6=TBZ, 7=TBNZ */
    uint8_t reg;    /* reg for CBZ/CBNZ/TBZ/TBNZ, or ARM64 cond for B.cond */
    uint8_t bit;    /* bit index (0..63) for TBZ/TBNZ */
} BranchFix;

typedef struct CallSaveInfo {
    uint32_t bi;
    uint32_t ii;
    uint8_t reg_mask;   /* bit r (1..7) = save/restore caller-saved slot_reg x_r around this call */
} CallSaveInfo;

typedef struct Arm64Cx {
    Compiler *c;
    const TargetSpec *tgt;
    const LirProgram *lp;
    NativeObj *obj;
    NativeWinFrame *win_frame;
    int32_t *vreg_off;
    uint8_t *vreg_reg;          /* 0 = spilled, else ARM64 GPR (12..15, 19..28) */
    uint8_t *vreg_freg;         /* 0 = not in FP reg, else 1 + ARM64 FP reg (8..31) */
    bool *vreg_is_remat_fp;     /* true = rematerialize x29 + vreg_remat_fp_off at use sites */
    int32_t *vreg_remat_fp_off;
    bool *vreg_is_remat_const;  /* true = rematerialize integer constant at use sites instead of spilling */
    uint64_t *vreg_remat_const_val;
    bool *vreg_is_remat_add;    /* true = rematerialize callee_saved_reg + imm12 at use sites instead of spilling */
    uint8_t *vreg_remat_add_reg;
    uint32_t *vreg_remat_add_imm;
    uint32_t *vreg_slot_alias;  /* UINT32_MAX or promoted slot id */
    uint8_t *slot_reg;          /* 0 = on stack, else GPR (1..8, 19..28) */
    uint8_t *slot_freg;         /* 0 = not in FP reg, else 1 + ARM64 FP reg (8..31) */
    uint8_t *slot_base_reg;     /* 0 = remat from fp/sp, else callee-saved GPR holding &slot[0] */
    uint32_t saved_fregs[8];    /* callee-saved FP regs d8..d15 to save/restore */
    uint32_t nsaved_fregs;
    int32_t csave_off[8];       /* FP-relative save offsets for caller-saved slot_regs x1..x7 */
    CallSaveInfo *call_saves;   /* sorted by (bi, ii) ascending */
    uint32_t ncall_saves;
    uint32_t frame_size;
    uint32_t sp_adjust;         /* extra bytes subtracted from sp while preparing stack call args */
    bool *loop_headers;
    uint8_t *loop_depth;        /* natural loop nesting depth per block (from arm64_regalloc_func) */
} Arm64Cx;

static inline uint32_t arm64_lir_type_size(uint8_t ty)
{
    switch (ty) {
    case LT_I8:  return 1;
    case LT_I16: return 2;
    case LT_I32:
    case LT_F32: return 4;
    case LT_V128: return 16;
    default:     return 8;
    }
}

void arm64_regalloc_func(Arm64Cx *cx, LirFunc *f, uint32_t *out_saved, uint32_t *out_nsaved);
void arm64_sched_region(Arm64Cx *cx, uint32_t start_off, uint32_t end_off);

#endif /* BHOP_ARM64_INTERNAL_H */
