/* Internal shared definitions and pass entry points for the LIR optimizer
 * (`lir_opt.c`, `lir_opt_ssa.c`, and upcoming split modules). */
#ifndef BHOP_LIR_OPT_INTERNAL_H
#define BHOP_LIR_OPT_INTERNAL_H

#include "lir.h"

#include <assert.h>
#include <string.h>

/* If `in` is an LCF_ARG_SHALLOW call whose EVERY LT_PTR argument (and optional `in->b` sret)
 * is a known local stack slot `s` (`s >= first_temp_slot` so it cannot alias incoming parameter
 * pointers), writes those slot IDs to `out_slots[0..*out_n-1]` and returns true. */
static inline bool lir_call_shallow_local_slots(const LirFunc *f, const LirInst *in,
                                                const uint32_t *v_def_slot,
                                                uint32_t nv, uint32_t nslots,
                                                uint32_t first_temp_slot,
                                                uint32_t *out_slots, uint32_t *out_n, uint32_t max_out)
{
    if (in->op != LI_CALL || !(in->cond & LCF_ARG_SHALLOW)) return false;
    uint32_t n = 0;
    if (in->b) {
        if (in->b > nv) return false;
        uint32_t s = v_def_slot[in->b];
        if (s == UINT32_MAX || s >= nslots || s < first_temp_slot) return false;
        if (n >= max_out) return false;
        out_slots[n++] = s;
    }
    for (uint32_t k = 0; k < in->nargs; k++) {
        uint8_t aty = (in->first_arg + k < f->call_arg_tys.len)
            ? (uint8_t)(f->call_arg_tys.items[in->first_arg + k] & LARG_TYPE_MASK) : LT_PTR;
        if (aty != LT_PTR) continue;
        LirVReg av = f->call_args.items[in->first_arg + k];
        if (!av || av > nv) return false;
        uint32_t s = v_def_slot[av];
        if (s == UINT32_MAX || s >= nslots || s < first_temp_slot) return false;
        if (n >= max_out) return false;
        out_slots[n++] = s;
    }
    *out_n = n;
    return true;
}

static inline uint32_t lir_type_size(uint8_t ty)
{
    switch (ty) {
    case LT_I8:  return 1;
    case LT_I16: return 2;
    case LT_I32:
    case LT_F32: return 4;
    case LT_I64:
    case LT_F64:
    case LT_PTR: return 8;
    case LT_V128: return 16;
    default:     return 8;
    }
}

/* Shared conservative effect queries used across LICM, DomLoad/Prove, CSE, and DCE.
 * `lir_inst_may_trap` is intentionally separate from `lir_inst_may_write_unknown_mem`:
 * a read-only call or heap load may still trap and cannot be speculated or DCE'd. */
static inline bool lir_inst_may_trap(const LirInst *in)
{
    switch (in->op) {
    case LI_CALL:
    case LI_CALL_INDIRECT:
    case LI_CHECK_BOUNDS:
    case LI_CHECK_SOME:
    case LI_ADD_OVF:
    case LI_SUB_OVF:
    case LI_MUL_OVF:
    case LI_SDIV:
    case LI_UDIV:
    case LI_SREM:
    case LI_UREM:
    case LI_FTOI:
    case LI_TRAP:
    case LI_LOAD:
    case LI_STORE:
    case LI_MEMCPY:
    case LI_MEMZERO:
    case LI_V16_BINOP:
    case LI_VF_BINOP:
    case LI_VADD_OVF:
        return true;
    case LI_NEG:
        return in->cond != 0;
    default:
        return false;
    }
}

/* Returns true if `in` may write arbitrary memory (heap or escaped local slots).
 * LCF_READONLY calls do not write memory. For LCF_RO_SRET calls, callers that track
 * per-slot writes may query `lir_call_ro_sret_slot` first; otherwise this conservatively
 * returns true. */
static inline bool lir_inst_may_write_unknown_mem(const LirInst *in)
{
    switch (in->op) {
    case LI_CALL:
        return !(in->cond & LCF_READONLY);
    case LI_CALL_INDIRECT:
    case LI_MEMCPY:
    case LI_MEMZERO:
    case LI_V16_BINOP:
    case LI_VF_BINOP:
    case LI_VADD_OVF:
        return true;
    default:
        return false;
    }
}

/* If `in` is an LCF_RO_SRET call whose sret destination is a known local slot, returns
 * that slot ID; otherwise returns UINT32_MAX. */
static inline uint32_t lir_call_ro_sret_slot(const LirFunc *f, const LirInst *in,
                                             const uint32_t *v_def_slot,
                                             uint32_t nv, uint32_t nslots)
{
    if (in->op != LI_CALL || !(in->cond & LCF_RO_SRET) || in->nargs == 0)
        return UINT32_MAX;
    LirVReg sv = f->call_args.items[in->first_arg];
    if (!sv || sv > nv) return UINT32_MAX;
    uint32_t s = v_def_slot[sv];
    return (s != UINT32_MAX && s < nslots) ? s : UINT32_MAX;
}

static inline void record_use_block(uint32_t *blocks, LirVReg value, uint32_t b)
{
    if (!value) return;
    if (!blocks[value]) blocks[value] = b + 1;
    else if (blocks[value] != b + 1) blocks[value] = UINT32_MAX;
}

typedef struct MagnitudeMask {
    LirInst *shift;
    const LirInst *flip, *rem, *magnitude;
} MagnitudeMask;

/* Shared scalar bit-width and constant-folding helpers (defined in lir_opt_ssa.c). */
uint64_t ssa_mask_ty(uint64_t v, uint8_t ty);
int64_t ssa_sext_ty(uint64_t v, uint8_t ty);
uint32_t ssa_bits_ty(uint8_t ty);
uint64_t logical_shift_bound(uint8_t ty, uint64_t bound, uint64_t shift);
bool ssa_eval_const_inst(const LirInst *in, uint64_t a, uint64_t b, uint64_t c_arg, uint64_t *out);

typedef struct SlotAccessInfo {
    bool *eligible;
    uint8_t *type;
    uint32_t *address;
} SlotAccessInfo;

/* Shared cross-module LIR optimization entry points. */
SlotAccessInfo lir_scan_slot_accesses(Arena *arena, const LirFunc *f, bool vector_slots);
bool lir_prop_slot_addr(Arena *arena, LirFunc *f, uint32_t first_temp_slot);
void lir_use_dividend_signs(Arena *arena, LirFunc *f, MagnitudeMask *masks, unsigned count);
bool lir_sroa(Arena *arena, LirFunc *f, uint32_t first_temp_slot);
void lir_scalar_ssa_opt(Arena *arena, LirFunc *f,
                        const bool *slot_ok, const uint8_t *slot_ty,
                        uint32_t first_temp_slot, LirOptStats *stats);
void lir_opt_prove(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                   bool **slot_ok_p, uint32_t **v_def_slot_p,
                   bool **v_known_c_p, uint64_t **v_known_v_p,
                   LirOptStats *stats);
void lir_opt_vec_counted_loops(Arena *arena, LirFunc *f, const bool *slot_ok, LirOptStats *stats);
void lir_opt_vec_i32_minmax(Arena *arena, LirFunc *f, LirOptStats *stats);
void lir_opt_mem_sret_sroa(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                           bool **slot_ok_p, uint8_t **slot_ty_p, uint32_t **v_def_slot_p,
                           bool **v_known_c_p, uint64_t **v_known_v_p, LirOptStats *stats);
void lir_opt_local_cse(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                       const bool *slot_ok, LirOptStats *stats);
void lir_opt_mem_post_cse_memcpy(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                                 LirOptStats *stats);
void lir_apply_vreg_remap(LirFunc *f, LirVReg *remap, uint32_t nv);
void lir_ssa_mem2reg(Arena *arena, LirFunc *f, uint32_t first_temp_slot);
void lir_ssa_range_and_gvn(Arena *arena, LirFunc *f, LirOptStats *stats);
void lir_ssa_phi_destruct(Arena *arena, LirFunc *f);

#endif /* BHOP_LIR_OPT_INTERNAL_H */
