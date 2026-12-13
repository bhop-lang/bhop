/* ARM64 scalar/vector slot promotion and linear-scan register allocation. */
#include "arm64_internal.h"

/* ---- M5: Scalar slot promotion + linear-scan register allocation ---- */

void arm64_regalloc_func(Arm64Cx *cx, LirFunc *f, uint32_t *out_saved, uint32_t *out_nsaved)
{
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;

    cx->slot_reg = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *cx->slot_reg);
    memset(cx->slot_reg, 0, (nslots + 1) * sizeof *cx->slot_reg);
    cx->slot_freg = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *cx->slot_freg);
    memset(cx->slot_freg, 0, (nslots + 1) * sizeof *cx->slot_freg);
    cx->vreg_reg = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_reg);
    memset(cx->vreg_reg, 0, (nv + 1) * sizeof *cx->vreg_reg);
    cx->vreg_freg = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_freg);
    memset(cx->vreg_freg, 0, (nv + 1) * sizeof *cx->vreg_freg);
    cx->nsaved_fregs = 0;
    cx->vreg_slot_alias = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_slot_alias);
    for (uint32_t v = 0; v <= nv; v++) cx->vreg_slot_alias[v] = UINT32_MAX;
    cx->vreg_off = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_off);
    memset(cx->vreg_off, 0, (nv + 1) * sizeof *cx->vreg_off);
    cx->vreg_is_remat_fp = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_is_remat_fp);
    memset(cx->vreg_is_remat_fp, 0, (nv + 1) * sizeof *cx->vreg_is_remat_fp);
    cx->vreg_remat_fp_off = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_remat_fp_off);
    memset(cx->vreg_remat_fp_off, 0, (nv + 1) * sizeof *cx->vreg_remat_fp_off);
    cx->vreg_is_remat_const = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_is_remat_const);
    memset(cx->vreg_is_remat_const, 0, (nv + 1) * sizeof *cx->vreg_is_remat_const);
    cx->vreg_remat_const_val = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_remat_const_val);
    memset(cx->vreg_remat_const_val, 0, (nv + 1) * sizeof *cx->vreg_remat_const_val);
    cx->vreg_is_remat_add = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_is_remat_add);
    memset(cx->vreg_is_remat_add, 0, (nv + 1) * sizeof *cx->vreg_is_remat_add);
    cx->vreg_remat_add_reg = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_remat_add_reg);
    memset(cx->vreg_remat_add_reg, 0, (nv + 1) * sizeof *cx->vreg_remat_add_reg);
    cx->vreg_remat_add_imm = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cx->vreg_remat_add_imm);
    memset(cx->vreg_remat_add_imm, 0, (nv + 1) * sizeof *cx->vreg_remat_add_imm);

    /* Phase 1: identify non-address-taken scalar slots eligible for callee-saved GPRs. */
    bool *slot_ok = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *slot_ok);
    uint8_t *slot_ty = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *slot_ty);
    uint32_t *slot_wt = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *slot_wt);
    uint32_t *v_def_slot = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_def_slot);
    for (uint32_t s = 0; s < nslots; s++) {
        uint32_t sz = f->slots.items[s].size;
        slot_ok[s] = (sz == 1 || sz == 2 || sz == 4 || sz == 8 || sz == 16);
        slot_ty[s] = 0;
        slot_wt[s] = 0;
    }
    for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;

    /* Record incoming parameter types on their slots so widths match. */
    bool *slot_used = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *slot_used);
    memset(slot_used, 0, (nslots + 1) * sizeof *slot_used);
    {
        uint32_t ps = (f->ret_ty != LT_VOID ? 1u : 0u);
        if (f->ret_ty != LT_VOID && nslots > 0) {
            slot_ty[0] = f->ret_ty;
            slot_wt[0] += 2;
            slot_used[0] = true;
        }
        for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
            uint8_t pt = f->param_tys.items[pi];
            if (pt == LT_VOID) continue;
            if (ps < nslots) {
                slot_ty[ps] = pt;
                slot_wt[ps] += 2;
                slot_used[ps] = true;
                ps++;
            }
        }
    }

    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_SLOT_ADDR) {
                if (in->slot < nslots) slot_used[in->slot] = true;
                if (in->imm == 0 && in->slot < nslots) {
                    v_def_slot[in->dst] = in->slot;
                } else if (in->slot < nslots) {
                    slot_ok[in->slot] = false;
                }
            }
        }
    }

    /* Compute exact loop nesting depth via natural loop discovery + cold-block detection
     * (blocks that only lead to LI_TRAP / LTERM_UNREACHABLE get weight 1 even inside loops). */
    uint32_t nblks = f->blocks.len;
    uint8_t *loop_depth = lir_loop_depths(&cx->c->arena, f, NULL, &cx->loop_headers);
    cx->loop_depth = loop_depth;
    bool *is_cold = arena_alloc(&cx->c->arena, (nblks + 1) * sizeof *is_cold);
    memset(is_cold, 0, (nblks + 1) * sizeof *is_cold);
    {
        for (uint32_t bi = 0; bi < nblks; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            if (bb->term.kind == LTERM_UNREACHABLE) { is_cold[bi] = true; continue; }
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_TRAP || (in->op == LI_CALL && lir_is_cold_callee(in->callee))) {
                    is_cold[bi] = true;
                    break;
                }
            }
        }
        for (int pass = 0; pass < 4; pass++) {
            bool ch = false;
            for (uint32_t bi = 0; bi < nblks; bi++) {
                if (is_cold[bi]) continue;
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nblks && is_cold[t->target]) {
                    is_cold[bi] = true; ch = true;
                } else if (t->kind == LTERM_BR &&
                           t->target < nblks && is_cold[t->target] &&
                           t->other < nblks && is_cold[t->other]) {
                    is_cold[bi] = true; ch = true;
                }
            }
            if (!ch) break;
        }
    }
    static const uint32_t depth_wt[4] = { 1u, 16u, 256u, 4096u };
    /* Track each slot's deepest non-cold enclosing loop so that at nesting depth > 3,
     * outer-loop init/exit accesses (depth k-1) are still discounted relative to the
     * slot's own loop body (depth k) instead of saturating to the same weight. */
    uint8_t *slot_max_d = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *slot_max_d);
    memset(slot_max_d, 0, (nslots + 1) * sizeof *slot_max_d);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        if (is_cold[bi]) continue;
        uint8_t bd = loop_depth[bi];
        if (!bd) continue;
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if ((in->op == LI_LOAD || in->op == LI_STORE) && in->a && v_def_slot[in->a] != UINT32_MAX) {
                uint32_t s = v_def_slot[in->a];
                if (bd > slot_max_d[s]) slot_max_d[s] = bd;
            }
        }
    }

    /* Any use of a slot-addr vreg other than as address of LI_LOAD/LI_STORE disqualifies that slot. */
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        uint8_t bd = loop_depth[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_LOAD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                uint32_t s = v_def_slot[in->a];
                if (slot_ty[s] && arm64_lir_type_size(slot_ty[s]) != arm64_lir_type_size(in->ty))
                    slot_ok[s] = false;
                else {
                    uint8_t cap_max = slot_max_d[s] > 3 ? 3 : slot_max_d[s];
                    uint8_t diff = slot_max_d[s] > bd ? (uint8_t)(slot_max_d[s] - bd) : 0;
                    uint8_t eff_d = diff < cap_max ? (uint8_t)(cap_max - diff) : 0;
                    uint32_t w = is_cold[bi] ? 1u : depth_wt[eff_d];
                    slot_ty[s] = in->ty;
                    slot_wt[s] += (in->ty == LT_I8 ? w : w * 2u);
                }
                continue;
            }
            if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX) {
                uint32_t s = v_def_slot[in->a];
                if (slot_ty[s] && arm64_lir_type_size(slot_ty[s]) != arm64_lir_type_size(in->ty))
                    slot_ok[s] = false;
                else {
                    uint8_t cap_max = slot_max_d[s] > 3 ? 3 : slot_max_d[s];
                    uint8_t diff = slot_max_d[s] > bd ? (uint8_t)(slot_max_d[s] - bd) : 0;
                    uint8_t eff_d = diff < cap_max ? (uint8_t)(cap_max - diff) : 0;
                    uint32_t w = is_cold[bi] ? 1u : depth_wt[eff_d];
                    slot_ty[s] = in->ty;
                    slot_wt[s] += (in->ty == LT_I8 ? w : w * 2u);
                }
                if (in->b && v_def_slot[in->b] != UINT32_MAX)
                    slot_ok[v_def_slot[in->b]] = false;
                continue;
            }
            if (in->a && v_def_slot[in->a] != UINT32_MAX) slot_ok[v_def_slot[in->a]] = false;
            if (in->b && v_def_slot[in->b] != UINT32_MAX) slot_ok[v_def_slot[in->b]] = false;
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && v_def_slot[av] != UINT32_MAX)
                        slot_ok[v_def_slot[av]] = false;
                }
            }
        }
        if (bb->term.val && v_def_slot[bb->term.val] != UINT32_MAX)
            slot_ok[v_def_slot[bb->term.val]] = false;
    }

    /* If return slot 0 is only written immediately before LTERM_RET (no calls after store),
     * promote it to caller-saved x8 to free a callee-saved register (e.g. x19 in fib)! */
    if (f->ret_ty != LT_VOID && nslots > 0 && slot_ok[0]) {
        bool ret_x8_ok = true;
        for (uint32_t bi = 0; bi < f->blocks.len && ret_x8_ok; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            bool stored_s0 = false;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a && v_def_slot[in->a] == 0)
                    stored_s0 = true;
                else if (stored_s0 && (in->op == LI_CALL || in->op == LI_CALL_INDIRECT))
                    ret_x8_ok = false;
            }
            if (stored_s0) {
                if (bb->term.kind == LTERM_RET) {
                    /* ok */
                } else if (bb->term.kind == LTERM_JMP) {
                    const LirBlock *tb = &f->blocks.items[bb->term.target];
                    if (tb->term.kind != LTERM_RET) ret_x8_ok = false;
                    for (uint32_t j = 0; j < tb->insts.len; j++) {
                        if (tb->insts.items[j].op == LI_CALL || tb->insts.items[j].op == LI_CALL_INDIRECT)
                            ret_x8_ok = false;
                    }
                } else {
                    ret_x8_ok = false;
                }
            }
        }
        if (ret_x8_ok) cx->slot_reg[0] = 8;
    }

    /* CFG liveness analysis + priority-ordered interference-graph coloring over scalar slots!
     * Lets non-interfering locals (e.g. disjoint loops or sequential short-circuit temps)
     * share physical registers, and lets call-free locals in ANY function use caller-saved x1..x7. */
    uint32_t ngpr_in = 0;
    for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
        uint8_t pt = f->param_tys.items[pi];
        if (pt != LT_VOID && pt != LT_F32 && pt != LT_F64 && ngpr_in < 8) ngpr_in++;
    }
    uint32_t p_first = (f->ret_ty != LT_VOID ? 1u : 0u);
    uint32_t p_count = 0;
    for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
        if (f->param_tys.items[pi] != LT_VOID) p_count++;
    }
    uint32_t p_last = p_first + p_count; /* exclusive */

    /* Collect up to 256 hottest candidate scalar slots (sorted by slot_wt descending). */
    enum { MAX_CSLOTS = 256, CS_WORDS = 4 };
    uint32_t c_slot[MAX_CSLOTS];
    uint32_t ncand = 0;
    int32_t *slot_to_c = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *slot_to_c);
    for (uint32_t s = 0; s <= nslots; s++) slot_to_c[s] = -1;
    bool has_v16 = false;
    bool has_v128 = false;
    bool fn_has_call_ra = false;
    bool *v_is_fp = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_is_fp);
    memset(v_is_fp, 0, (nv + 1) * sizeof *v_is_fp);
    bool *v_is_v128 = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_is_v128);
    memset(v_is_v128, 0, (nv + 1) * sizeof *v_is_v128);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_V16_BINOP || in->op == LI_V16_ANY || in->op == LI_V16_ALL || in->op == LI_V16_BITMASK)
                has_v16 = true;
            if (!is_cold[bi] && (in->op == LI_CALL || in->op == LI_CALL_INDIRECT))
                fn_has_call_ra = true;
            if (in->dst && (in->ty == LT_F32 || in->ty == LT_F64))
                v_is_fp[in->dst] = true;
            if (in->dst && in->ty == LT_V128) {
                v_is_v128[in->dst] = true;
                has_v128 = true;
            }
        }
    }

    for (uint32_t s = 0; s < nslots; s++) {
        if (!slot_ok[s] || cx->slot_reg[s] || slot_wt[s] <= 1) continue;
        if (slot_ty[s] == LT_F32 || slot_ty[s] == LT_F64 || slot_ty[s] == LT_V128 || f->slots.items[s].size == 16) continue; /* promoted into FP/Q regs below */
        if (ncand < MAX_CSLOTS) {
            c_slot[ncand++] = s;
        } else {
            /* Replace lowest-weight entry if s is hotter. */
            uint32_t min_i = 0;
            for (uint32_t k = 1; k < MAX_CSLOTS; k++) {
                if (slot_wt[c_slot[k]] < slot_wt[c_slot[min_i]]) min_i = k;
            }
            if (slot_wt[s] > slot_wt[c_slot[min_i]]) c_slot[min_i] = s;
        }
    }
    /* Sort candidates by slot_wt descending (insertion sort; ncand <= 256). */
    for (uint32_t i = 1; i < ncand; i++) {
        uint32_t key = c_slot[i];
        uint32_t kw = slot_wt[key];
        uint32_t j = i;
        while (j > 0 && slot_wt[c_slot[j - 1]] < kw) {
            c_slot[j] = c_slot[j - 1];
            j--;
        }
        c_slot[j] = key;
    }
    for (uint32_t c = 0; c < ncand; c++) slot_to_c[c_slot[c]] = (int32_t)c;

    uint32_t next_callee = 19;
    cx->call_saves = NULL;
    cx->ncall_saves = 0;
    memset(cx->csave_off, 0, sizeof cx->csave_off);
    uint8_t csave_used_mask = 0;
    if (ncand > 0) {
        uint64_t *b_use = arena_alloc(&cx->c->arena, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        uint64_t *b_def = arena_alloc(&cx->c->arena, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        uint64_t *b_in  = arena_alloc(&cx->c->arena, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        uint64_t *b_out = arena_alloc(&cx->c->arena, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        memset(b_use, 0, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        memset(b_def, 0, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        memset(b_in,  0, (size_t)nblks * CS_WORDS * sizeof(uint64_t));
        memset(b_out, 0, (size_t)nblks * CS_WORDS * sizeof(uint64_t));

        for (uint32_t bi = 0; bi < nblks; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            uint64_t *u = b_use + (size_t)bi * CS_WORDS;
            uint64_t *d = b_def + (size_t)bi * CS_WORDS;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    int32_t c = slot_to_c[v_def_slot[in->a]];
                    if (c >= 0) {
                        uint64_t bit = 1ULL << (c & 63);
                        if (!(d[c >> 6] & bit)) u[c >> 6] |= bit;
                    }
                } else if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    int32_t c = slot_to_c[v_def_slot[in->a]];
                    if (c >= 0) d[c >> 6] |= (1ULL << (c & 63));
                }
            }
        }

        /* Backward dataflow fixed-point for live_in / live_out. */
        for (int iter = 0; iter < 64; iter++) {
            bool changed = false;
            for (int32_t bi = (int32_t)nblks - 1; bi >= 0; bi--) {
                const LirTerm *t = &f->blocks.items[bi].term;
                uint64_t outw[CS_WORDS] = { 0, 0, 0, 0 };
                if (t->kind == LTERM_JMP && t->target < nblks) {
                    const uint64_t *ti = b_in + (size_t)t->target * CS_WORDS;
                    for (int w = 0; w < CS_WORDS; w++) outw[w] |= ti[w];
                } else if (t->kind == LTERM_BR) {
                    if (t->target < nblks) {
                        const uint64_t *ti = b_in + (size_t)t->target * CS_WORDS;
                        for (int w = 0; w < CS_WORDS; w++) outw[w] |= ti[w];
                    }
                    if (t->other < nblks) {
                        const uint64_t *oi = b_in + (size_t)t->other * CS_WORDS;
                        for (int w = 0; w < CS_WORDS; w++) outw[w] |= oi[w];
                    }
                }
                uint64_t *bo = b_out + (size_t)bi * CS_WORDS;
                uint64_t *bi_in = b_in + (size_t)bi * CS_WORDS;
                const uint64_t *bu = b_use + (size_t)bi * CS_WORDS;
                const uint64_t *bd = b_def + (size_t)bi * CS_WORDS;
                for (int w = 0; w < CS_WORDS; w++) {
                    bo[w] = outw[w];
                    uint64_t nw = bu[w] | (outw[w] & ~bd[w]);
                    if (nw != bi_in[w]) { bi_in[w] = nw; changed = true; }
                }
            }
            if (!changed) break;
        }

        /* Build exact instruction-level interference graph + weighted call-crossing costs. */
        uint64_t *interf = arena_alloc(&cx->c->arena, (size_t)ncand * CS_WORDS * sizeof(uint64_t));
        memset(interf, 0, (size_t)ncand * CS_WORDS * sizeof(uint64_t));
        bool *c_xcall = arena_alloc(&cx->c->arena, ncand * sizeof *c_xcall);
        memset(c_xcall, 0, ncand * sizeof *c_xcall);
        uint32_t *c_call_wt = arena_alloc(&cx->c->arena, ncand * sizeof *c_call_wt);
        memset(c_call_wt, 0, ncand * sizeof *c_call_wt);
        typedef struct RawCallLive { uint32_t bi; uint32_t ii; uint64_t live[CS_WORDS]; } RawCallLive;
        Vec(RawCallLive) raw_calls = { 0 };

        for (uint32_t bi = 0; bi < nblks; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            uint8_t cd = loop_depth[bi] > 3 ? 3 : loop_depth[bi];
            uint32_t call_w = is_cold[bi] ? 1u : depth_wt[cd];
            uint32_t rc_start = raw_calls.len;
            uint64_t live[CS_WORDS];
            memcpy(live, b_out + (size_t)bi * CS_WORDS, sizeof live);
            for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) {
                    bool call_is_cold = is_cold[bi];
                    if (!call_is_cold && in->op == LI_CALL && in->callee) {
                        if (strcmp(in->callee, "bhop_buf_resize") == 0 ||
                            strcmp(in->callee, "bhop_panic_str") == 0 ||
                            strcmp(in->callee, "bhop_panic") == 0 ||
                            strcmp(in->callee, "bhop_errbox_new") == 0) {
                            call_is_cold = true;
                        }
                    }
                    RawCallLive rc;
                    rc.bi = bi;
                    rc.ii = (uint32_t)ii;
                    for (int w = 0; w < CS_WORDS; w++) {
                        rc.live[w] = live[w];
                        uint64_t m = live[w];
                        while (m) {
                            uint32_t b = (uint32_t)__builtin_ctzll(m);
                            uint32_t ci = (w << 6) + b;
                            c_xcall[ci] = true;
                            c_call_wt[ci] += 2u * (call_is_cold ? 1u : call_w);
                            m &= m - 1;
                        }
                    }
                    vec_push(&cx->c->arena, &raw_calls, rc);
                } else if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    int32_t c = slot_to_c[v_def_slot[in->a]];
                    if (c >= 0) {
                        uint64_t *ic = interf + (size_t)c * CS_WORDS;
                        for (int w = 0; w < CS_WORDS; w++) {
                            ic[w] |= live[w];
                            uint64_t m = live[w];
                            while (m) {
                                uint32_t b = (uint32_t)__builtin_ctzll(m);
                                uint32_t d = (w << 6) + b;
                                interf[(size_t)d * CS_WORDS + (c >> 6)] |= (1ULL << (c & 63));
                                m &= m - 1;
                            }
                        }
                        live[c >> 6] &= ~(1ULL << (c & 63));
                    }
                } else if (in->op == LI_LOAD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    int32_t c = slot_to_c[v_def_slot[in->a]];
                    if (c >= 0) live[c >> 6] |= (1ULL << (c & 63));
                }
            }
            /* Reverse raw_calls pushed in this block so raw_calls is in ascending (bi, ii) order. */
            for (uint32_t ra = rc_start, rb = raw_calls.len; ra + 1 < rb; ra++, rb--) {
                RawCallLive tmp = raw_calls.items[ra];
                raw_calls.items[ra] = raw_calls.items[rb - 1];
                raw_calls.items[rb - 1] = tmp;
            }
            /* All slots live at block entry mutually interfere. */
            for (int w = 0; w < CS_WORDS; w++) {
                uint64_t m = live[w];
                while (m) {
                    uint32_t b = (uint32_t)__builtin_ctzll(m);
                    uint32_t c = (w << 6) + b;
                    uint64_t *ic = interf + (size_t)c * CS_WORDS;
                    for (int w2 = 0; w2 < CS_WORDS; w2++) ic[w2] |= live[w2];
                    m &= m - 1;
                }
            }
        }
        /* Incoming parameter slots are all written in the prologue before bb0:
         * they mutually interfere with each other and with live_in[0]. */
        uint64_t pmask[CS_WORDS] = { 0, 0, 0, 0 };
        for (uint32_t c = 0; c < ncand; c++) {
            uint32_t s = c_slot[c];
            if (s >= p_first && s < p_last) pmask[c >> 6] |= (1ULL << (c & 63));
        }
        for (uint32_t c = 0; c < ncand; c++) {
            uint32_t s = c_slot[c];
            if (s >= p_first && s < p_last) {
                uint64_t *ic = interf + (size_t)c * CS_WORDS;
                const uint64_t *in0 = b_in;
                for (int w = 0; w < CS_WORDS; w++) {
                    uint64_t add = pmask[w] | in0[w];
                    ic[w] |= add;
                    uint64_t m = add;
                    while (m) {
                        uint32_t b = (uint32_t)__builtin_ctzll(m);
                        uint32_t d = (w << 6) + b;
                        interf[(size_t)d * CS_WORDS + (c >> 6)] |= (1ULL << (c & 63));
                        m &= m - 1;
                    }
                }
            }
        }

        /* Collect slot-to-slot copy coalescing hints (`LI_STORE(dst, LI_LOAD(src))`). */
        int32_t *v_load_c = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_load_c);
        for (uint32_t v = 0; v <= nv; v++) v_load_c[v] = -1;
        uint64_t *coal_mask = arena_alloc(&cx->c->arena, (size_t)ncand * CS_WORDS * sizeof(uint64_t));
        memset(coal_mask, 0, (size_t)ncand * CS_WORDS * sizeof(uint64_t));
        for (uint32_t bi = 0; bi < nblks; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD && in->dst && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    int32_t c = slot_to_c[v_def_slot[in->a]];
                    if (c >= 0) v_load_c[in->dst] = c;
                } else if (in->op == LI_STORE && in->a && in->b && v_def_slot[in->a] != UINT32_MAX) {
                    int32_t dc = slot_to_c[v_def_slot[in->a]];
                    int32_t sc = v_load_c[in->b];
                    if (dc >= 0 && sc >= 0 && dc != sc) {
                        coal_mask[(size_t)dc * CS_WORDS + (sc >> 6)] |= (1ULL << (sc & 63));
                        coal_mask[(size_t)sc * CS_WORDS + (dc >> 6)] |= (1ULL << (dc & 63));
                    }
                }
            }
        }

        /* Priority-ordered greedy coloring (hottest slots first) with coalescing preference! */
        for (uint32_t c = 0; c < ncand; c++) {
            uint32_t s = c_slot[c];
            bool is_param = (s >= p_first && s < p_last);
            uint32_t forbidden = 0;
            const uint64_t *ic = interf + (size_t)c * CS_WORDS;
            for (int w = 0; w < CS_WORDS; w++) {
                uint64_t m = ic[w];
                if (w == (int)(c >> 6)) m &= ~(1ULL << (c & 63));
                while (m) {
                    uint32_t b = (uint32_t)__builtin_ctzll(m);
                    uint8_t r = cx->slot_reg[c_slot[(w << 6) + b]];
                    if (r) forbidden |= (1u << r);
                    m &= m - 1;
                }
            }
            uint8_t chosen = 0;
            uint32_t min_caller = is_param ? (ngpr_in >= 1 ? ngpr_in : 1) : 1;
            /* First try to coalesce with an already-colored non-interfering copy partner! */
            const uint64_t *cm = coal_mask + (size_t)c * CS_WORDS;
            for (int w = 0; w < CS_WORDS && !chosen; w++) {
                uint64_t m = cm[w] & ~ic[w];
                while (m) {
                    uint32_t b = (uint32_t)__builtin_ctzll(m);
                    uint8_t r = cx->slot_reg[c_slot[(w << 6) + b]];
                    if (r && !(forbidden & (1u << r))) {
                        bool ok_r = (r >= 19) || (!c_xcall[c] && r >= min_caller && r <= 7);
                        if (ok_r) { chosen = r; break; }
                    }
                    m &= m - 1;
                }
            }
            if (!chosen && !c_xcall[c]) {
                for (int r = 7; r >= (int)min_caller; r--) {
                    if (!(forbidden & (1u << r))) { chosen = (uint8_t)r; break; }
                }
            }
            if (!chosen) {
                for (uint32_t r = 19; r <= 28; r++) {
                    if (!(forbidden & (1u << r))) { chosen = (uint8_t)r; break; }
                }
            }
            /* Cold-call caller-saved fallback: if all callee-saved x19..x28 are occupied,
             * use a caller-saved x1..x7 when saving/reloading around crossed calls is cheaper
             * than spilling this slot to the stack across its uses! */
            if (!chosen && c_xcall[c] && c_call_wt[c] < slot_wt[s]) {
                for (int r = 7; r >= (int)min_caller; r--) {
                    if (!(forbidden & (1u << r))) {
                        chosen = (uint8_t)r;
                        csave_used_mask |= (uint8_t)(1u << r);
                        break;
                    }
                }
            }
            if (chosen && !cx->c->opt_debug) {
                cx->slot_reg[s] = chosen;
                if (chosen >= 19 && (uint32_t)chosen + 1 > next_callee)
                    next_callee = (uint32_t)chosen + 1;
            }
        }
        if (csave_used_mask && raw_calls.len > 0) {
            cx->call_saves = arena_alloc(&cx->c->arena, raw_calls.len * sizeof *cx->call_saves);
            uint32_t ncs = 0;
            for (uint32_t ci = 0; ci < raw_calls.len; ci++) {
                uint8_t rmask = 0;
                for (int w = 0; w < CS_WORDS; w++) {
                    uint64_t m = raw_calls.items[ci].live[w];
                    while (m) {
                        uint32_t b = (uint32_t)__builtin_ctzll(m);
                        uint8_t r = cx->slot_reg[c_slot[(w << 6) + b]];
                        if (r >= 1 && r <= 7) rmask |= (uint8_t)(1u << r);
                        m &= m - 1;
                    }
                }
                if (rmask) {
                    cx->call_saves[ncs++] = (CallSaveInfo){
                        .bi = raw_calls.items[ci].bi,
                        .ii = raw_calls.items[ci].ii,
                        .reg_mask = rmask,
                    };
                }
            }
            cx->ncall_saves = ncs;
        }
    }
    /* Promote hottest scalar FP slots (LT_F32/LT_F64) into ARM64 FP registers:
     * d16..d31 (caller-saved, when leaf & !has_v16) and d8..d15 (callee-saved). */
    uint32_t used_callee_fmask = 0;
    {
        uint32_t fp_cand[64];
        uint32_t nfp_cand = 0;
        for (uint32_t s = 0; s < nslots; s++) {
            if (!slot_ok[s] || slot_wt[s] <= 1) continue;
            if (slot_ty[s] != LT_F32 && slot_ty[s] != LT_F64) continue;
            if (nfp_cand < 64) {
                fp_cand[nfp_cand++] = s;
            } else {
                uint32_t mi = 0;
                for (uint32_t k = 1; k < 64; k++)
                    if (slot_wt[fp_cand[k]] < slot_wt[fp_cand[mi]]) mi = k;
                if (slot_wt[s] > slot_wt[fp_cand[mi]]) fp_cand[mi] = s;
            }
        }
        for (uint32_t i = 1; i < nfp_cand; i++) {
            uint32_t key = fp_cand[i], kw = slot_wt[key], j = i;
            while (j > 0 && slot_wt[fp_cand[j - 1]] < kw) { fp_cand[j] = fp_cand[j - 1]; j--; }
            fp_cand[j] = key;
        }
        uint32_t next_caller_f = 16;
        uint32_t next_callee_f = 8;
        for (uint32_t i = 0; !cx->c->opt_debug && i < nfp_cand; i++) {
            uint32_t s = fp_cand[i];
            if (has_v128) {
                /* When LT_V128 is present, keep scalar FP slots in d8..d15 only so:
                 * 1) all 20 Q-registers (v16..v31, v4..v7) stay free for 128-bit vectors, and
                 * 2) f32 scalar-element FMUL/FMLA/FMLS (Vm.S[0], m < 16) needs zero DUP! */
                if (next_callee_f <= 15) {
                    uint32_t r = next_callee_f++;
                    cx->slot_freg[s] = (uint8_t)(1u + r);
                    used_callee_fmask |= (1u << r);
                }
            } else if (!has_v16 && !fn_has_call_ra && next_caller_f <= 31) {
                cx->slot_freg[s] = (uint8_t)(1u + next_caller_f++);
            } else if (next_callee_f <= 15) {
                uint32_t r = next_callee_f++;
                cx->slot_freg[s] = (uint8_t)(1u + r);
                used_callee_fmask |= (1u << r);
            }
        }
        /* Promote hottest non-escaping LT_V128 accumulator slots into caller-saved Q-regs
         * v16..v27 (leaving v28..v31 + v4..v7 = 8 Q-regs for temps). In non-leaf functions,
         * only promote LT_V128 slots confined to a call-free block range [min_bi..max_bi]
         * whose entry block initializes the slot before any load. */
        if (has_v128 && !has_v16) {
            bool *blk_has_call = NULL;
            if (fn_has_call_ra) {
                blk_has_call = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *blk_has_call);
                for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
                    bool hc = false;
                    const LirBlock *bb = &f->blocks.items[bi];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        uint8_t op = bb->insts.items[ii].op;
                        if (op == LI_CALL || op == LI_CALL_INDIRECT) { hc = true; break; }
                    }
                    blk_has_call[bi] = hc;
                }
            }
            uint32_t vq_cand[32];
            uint32_t nvq_cand = 0;
            for (uint32_t s = 0; s < nslots; s++) {
                if (!slot_ok[s] || slot_wt[s] <= 1 || slot_ty[s] != LT_V128) continue;
                if (fn_has_call_ra) {
                    uint32_t min_bi = UINT32_MAX, max_bi = 0;
                    bool safe_s = true;
                    for (uint32_t bi = 0; bi < f->blocks.len && safe_s; bi++) {
                        const LirBlock *bb = &f->blocks.items[bi];
                        bool ref = false;
                        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                            const LirInst *in = &bb->insts.items[ii];
                            if ((in->op == LI_LOAD || in->op == LI_STORE) && in->a && v_def_slot[in->a] == s) {
                                ref = true;
                                break;
                            }
                        }
                        if (ref) {
                            if (blk_has_call[bi]) { safe_s = false; break; }
                            if (bi < min_bi) min_bi = bi;
                            if (bi > max_bi) max_bi = bi;
                        }
                    }
                    if (!safe_s || min_bi == UINT32_MAX) continue;
                    for (uint32_t bi = min_bi; bi <= max_bi; bi++) {
                        if (is_cold[bi]) continue;
                        if (blk_has_call[bi]) { safe_s = false; break; }
                        const LirTerm *t = &f->blocks.items[bi].term;
                        if (bi < max_bi) {
                            if (t->kind == LTERM_JMP && (t->target < min_bi || t->target > max_bi) &&
                                !(t->target < f->blocks.len && is_cold[t->target]))
                                safe_s = false;
                            else if (t->kind == LTERM_BR) {
                                bool bad_t = (t->target < min_bi || t->target > max_bi) &&
                                             !(t->target < f->blocks.len && is_cold[t->target]);
                                bool bad_o = (t->other < min_bi || t->other > max_bi) &&
                                             !(t->other < f->blocks.len && is_cold[t->other]);
                                if (bad_t || bad_o) safe_s = false;
                            }
                        }
                    }
                    if (!safe_s) continue;
                    /* Ensure min_bi stores to s before any load of s. */
                    bool stored_first = false;
                    const LirBlock *mbb = &f->blocks.items[min_bi];
                    for (uint32_t ii = 0; ii < mbb->insts.len; ii++) {
                        const LirInst *in = &mbb->insts.items[ii];
                        if (in->op == LI_STORE && in->a && v_def_slot[in->a] == s) { stored_first = true; break; }
                        if (in->op == LI_LOAD && in->a && v_def_slot[in->a] == s) break;
                    }
                    if (!stored_first) continue;
                }
                if (nvq_cand < 32) {
                    vq_cand[nvq_cand++] = s;
                } else {
                    uint32_t mi = 0;
                    for (uint32_t k = 1; k < 32; k++)
                        if (slot_wt[vq_cand[k]] < slot_wt[vq_cand[mi]]) mi = k;
                    if (slot_wt[s] > slot_wt[vq_cand[mi]]) vq_cand[mi] = s;
                }
            }
            for (uint32_t i = 1; i < nvq_cand; i++) {
                uint32_t key = vq_cand[i], kw = slot_wt[key], j = i;
                while (j > 0 && slot_wt[vq_cand[j - 1]] < kw) { vq_cand[j] = vq_cand[j - 1]; j--; }
                vq_cand[j] = key;
            }
            uint32_t next_q = 16;
            for (uint32_t i = 0; i < nvq_cand && next_q <= 31; i++) {
                cx->slot_freg[vq_cand[i]] = (uint8_t)(1u + next_q++);
            }
        }
    }
    for (uint32_t v = 1; v <= nv; v++) {
        if (v_def_slot[v] != UINT32_MAX && (cx->slot_reg[v_def_slot[v]] || cx->slot_freg[v_def_slot[v]]))
            cx->vreg_slot_alias[v] = v_def_slot[v];
    }

    /* Phase 2: compute vreg live intervals [live_start, use_pos] & crosses_call. */
    uint32_t *def_pos = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *def_pos);
    uint32_t *live_start = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *live_start);
    uint32_t *use_pos = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *use_pos);
    uint32_t *def_bb = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *def_bb);
    uint32_t *def_ii = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *def_ii);
    bool *cross_call = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cross_call);
    bool *cross_bb = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *cross_bb);
    bool *used_at_call = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *used_at_call);
    uint32_t *b_start = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *b_start);
    uint32_t *b_end = arena_alloc(&cx->c->arena, (f->blocks.len + 1) * sizeof *b_end);
    for (uint32_t v = 0; v <= nv; v++) {
        def_pos[v] = UINT32_MAX; live_start[v] = UINT32_MAX; use_pos[v] = 0;
        def_bb[v] = UINT32_MAX; def_ii[v] = 0;
        cross_call[v] = false; cross_bb[v] = false; used_at_call[v] = false;
    }

    Vec(uint32_t) call_pos = { 0 };
    uint32_t pos = 0;
    bool any_cross_bb = false;
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        b_start[bi] = pos + 1u;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            pos++;
            if (in->a && cx->vreg_slot_alias[in->a] == UINT32_MAX) {
                if (pos > use_pos[in->a]) use_pos[in->a] = pos;
                if (def_bb[in->a] != bi) { cross_call[in->a] = true; cross_bb[in->a] = true; any_cross_bb = true; }
                if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) used_at_call[in->a] = true;
            }
            if (in->b && cx->vreg_slot_alias[in->b] == UINT32_MAX) {
                if (pos > use_pos[in->b]) use_pos[in->b] = pos;
                if (def_bb[in->b] != bi) { cross_call[in->b] = true; cross_bb[in->b] = true; any_cross_bb = true; }
                if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) used_at_call[in->b] = true;
            }
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && cx->vreg_slot_alias[av] == UINT32_MAX) {
                        if (pos > use_pos[av]) use_pos[av] = pos;
                        if (def_bb[av] != bi) { cross_call[av] = true; cross_bb[av] = true; any_cross_bb = true; }
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) used_at_call[av] = true;
                    }
                }
                if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT)
                    vec_push(&cx->c->arena, &call_pos, pos);
            }
            if (in->dst && cx->vreg_slot_alias[in->dst] == UINT32_MAX) {
                if (def_pos[in->dst] == UINT32_MAX) {
                    def_pos[in->dst] = pos; live_start[in->dst] = pos;
                    def_bb[in->dst] = bi; def_ii[in->dst] = ii;
                }
                if (pos > use_pos[in->dst]) use_pos[in->dst] = pos;
            }
        }
        pos++;
        b_end[bi] = pos;
        if (bb->term.val && cx->vreg_slot_alias[bb->term.val] == UINT32_MAX) {
            if (pos > use_pos[bb->term.val]) use_pos[bb->term.val] = pos;
            if (def_bb[bb->term.val] != bi) { cross_call[bb->term.val] = true; cross_bb[bb->term.val] = true; any_cross_bb = true; }
        }
        if (bb->term.val2 && cx->vreg_slot_alias[bb->term.val2] == UINT32_MAX) {
            if (pos > use_pos[bb->term.val2]) use_pos[bb->term.val2] = pos;
            if (def_bb[bb->term.val2] != bi) { cross_call[bb->term.val2] = true; cross_bb[bb->term.val2] = true; any_cross_bb = true; }
        }
    }

    /* Extend cross-block vreg live intervals across all CFG paths from def_bb[v] to every
     * use block (handles loop back-edges and out-of-order cold blocks like List.grow -> merge). */
    bool any_inverted = false;
    if (any_cross_bb && f->blocks.len > 1) {
        uint32_t nb = f->blocks.len;
        uint32_t *pcnt = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *pcnt);
        memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirTerm *t = &f->blocks.items[bi].term;
            if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
            else if (t->kind == LTERM_BR) {
                if (t->target < nb) pcnt[t->target]++;
                if (t->other < nb) pcnt[t->other]++;
            }
        }
        uint32_t *poff = arena_alloc(&cx->c->arena, (nb + 2) * sizeof *poff);
        poff[0] = 0;
        for (uint32_t bi = 0; bi < nb; bi++) poff[bi + 1] = poff[bi] + pcnt[bi];
        uint32_t *plist = arena_alloc(&cx->c->arena, (poff[nb] + 1) * sizeof *plist);
        uint32_t *pcur = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *pcur);
        memcpy(pcur, poff, (nb + 1) * sizeof *pcur);
        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirTerm *t = &f->blocks.items[bi].term;
            if (t->kind == LTERM_JMP && t->target < nb) plist[pcur[t->target]++] = bi;
            else if (t->kind == LTERM_BR) {
                if (t->target < nb) plist[pcur[t->target]++] = bi;
                if (t->other < nb) plist[pcur[t->other]++] = bi;
            }
        }
        /* Collect unique use-blocks for each cross-block vreg into a flat CSR. */
        uint32_t *ucnt = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *ucnt);
        uint32_t *last_ub = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *last_ub);
        for (uint32_t v = 0; v <= nv; v++) { ucnt[v] = 0; last_ub[v] = UINT32_MAX; }
        for (int pass = 0; pass < 2; pass++) {
            uint32_t *uoff = NULL;
            uint32_t *ucur = NULL;
            uint32_t *ulist = NULL;
            if (pass == 1) {
                uoff = arena_alloc(&cx->c->arena, (nv + 2) * sizeof *uoff);
                uoff[0] = 0;
                for (uint32_t v = 0; v <= nv; v++) uoff[v + 1] = uoff[v] + ucnt[v];
                ulist = arena_alloc(&cx->c->arena, (uoff[nv + 1] + 1) * sizeof *ulist);
                ucur = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *ucur);
                memcpy(ucur, uoff, (nv + 1) * sizeof *ucur);
                for (uint32_t v = 0; v <= nv; v++) last_ub[v] = UINT32_MAX;
            }
            uint32_t p2 = 0;
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    p2++;
                    LirVReg ops[2] = { in->a, in->b };
                    for (int oi = 0; oi < 2; oi++) {
                        LirVReg uv = ops[oi];
                        if (uv && uv <= nv && cross_bb[uv] && def_pos[uv] != UINT32_MAX &&
                            (def_bb[uv] != bi || p2 < def_pos[uv]) && last_ub[uv] != bi) {
                            last_ub[uv] = bi;
                            if (pass == 0) ucnt[uv]++; else ulist[ucur[uv]++] = bi;
                        }
                    }
                    if (lir_has_call_args(in->op)) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg uv = f->call_args.items[in->first_arg + k];
                            if (uv && uv <= nv && cross_bb[uv] && def_pos[uv] != UINT32_MAX &&
                                (def_bb[uv] != bi || p2 < def_pos[uv]) && last_ub[uv] != bi) {
                                last_ub[uv] = bi;
                                if (pass == 0) ucnt[uv]++; else ulist[ucur[uv]++] = bi;
                            }
                        }
                    }
                }
                p2++;
                LirVReg tops[2] = { bb->term.val, bb->term.val2 };
                for (int oi = 0; oi < 2; oi++) {
                    LirVReg uv = tops[oi];
                    if (uv && uv <= nv && cross_bb[uv] && def_pos[uv] != UINT32_MAX &&
                        (def_bb[uv] != bi || p2 < def_pos[uv]) && last_ub[uv] != bi) {
                        last_ub[uv] = bi;
                        if (pass == 0) ucnt[uv]++; else ulist[ucur[uv]++] = bi;
                    }
                }
            }
            if (pass == 1) {
                uint32_t *vis = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *vis);
                memset(vis, 0, (nb + 1) * sizeof *vis);
                uint32_t *bq = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *bq);
                uint32_t gen = 0;
                for (uint32_t v = 1; v <= nv; v++) {
                    if (uoff[v] == uoff[v + 1]) continue;
                    gen++;
                    uint32_t bh = 0, bt = 0;
                    for (uint32_t ui = uoff[v]; ui < uoff[v + 1]; ui++) {
                        uint32_t ub = ulist[ui];
                        if (b_start[ub] < live_start[v]) live_start[v] = b_start[ub];
                        for (uint32_t pi = poff[ub]; pi < poff[ub + 1]; pi++) {
                            uint32_t pb = plist[pi];
                            if (vis[pb] != gen) { vis[pb] = gen; bq[bt++] = pb; }
                        }
                    }
                    while (bh < bt) {
                        uint32_t cur = bq[bh++];
                        if (b_end[cur] > use_pos[v]) use_pos[v] = b_end[cur];
                        if (cur == def_bb[v]) continue;
                        if (b_start[cur] < live_start[v]) live_start[v] = b_start[cur];
                        for (uint32_t pi = poff[cur]; pi < poff[cur + 1]; pi++) {
                            uint32_t pb = plist[pi];
                            if (vis[pb] != gen) { vis[pb] = gen; bq[bt++] = pb; }
                        }
                    }
                    if (live_start[v] < def_pos[v]) any_inverted = true;
                }
            }
        }
    }

    /* Extend scalar FP live ranges through LI_VDUP consumers so scalar-element FMUL/FMLA/FMLS
     * can read the scalar register directly without emitting DUP. */
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_VDUP && in->a && in->dst && cx->vreg_slot_alias[in->a] == UINT32_MAX) {
                if (use_pos[in->dst] > use_pos[in->a]) use_pos[in->a] = use_pos[in->dst];
                if (live_start[in->dst] < live_start[in->a]) {
                    live_start[in->a] = live_start[in->dst];
                    if (live_start[in->a] < def_pos[in->a]) any_inverted = true;
                }
                if (cross_bb[in->dst]) { cross_bb[in->a] = true; cross_call[in->a] = true; }
            }
        }
    }

    /* Mark vregs whose live interval strictly spans a call site. */
    for (uint32_t v = 1; v <= nv; v++) {
        if (def_pos[v] == UINT32_MAX || cross_call[v]) continue;
        for (uint32_t ci = 0; ci < call_pos.len; ci++) {
            uint32_t cp = call_pos.items[ci];
            if (cp > live_start[v] && cp < use_pos[v]) { cross_call[v] = true; break; }
            if (cp >= use_pos[v]) break;
        }
    }

    /* Coalesce in-block LI_LOAD from a promoted scalar slot directly into its slot_reg
     * when the slot is not stored to between def_pos[v] and use_pos[v]. */
    {
        uint32_t p = 0;
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            uint32_t bb_start = p;
            /* Collect positions of LI_STORE to and LI_LOAD from promoted slots in this block. */
            uint32_t store_pos[128];
            uint32_t store_slot[128];
            LirVReg store_val[128];
            uint32_t nstores = 0;
            uint32_t load_pos[128];
            uint32_t load_end[128];
            uint8_t load_reg[128];
            uint32_t nloads = 0;
            uint32_t coal_lo[128];
            uint32_t coal_hi[128];
            uint8_t coal_reg[128];
            uint32_t ncoal = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                p++;
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a && cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                    if (nstores < 128) {
                        store_pos[nstores] = p;
                        store_slot[nstores] = cx->vreg_slot_alias[in->a];
                        store_val[nstores] = in->b;
                        nstores++;
                    }
                } else if (in->op == LI_LOAD && in->dst && in->a &&
                           cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                    uint32_t s = cx->vreg_slot_alias[in->a];
                    if (cx->slot_reg[s] && nloads < 128) {
                        load_pos[nloads] = p;
                        load_end[nloads] = use_pos[in->dst];
                        load_reg[nloads] = cx->slot_reg[s];
                        nloads++;
                    }
                }
            }
            p++; /* terminator */
            if (nstores >= 128 || nloads >= 128) continue;
            uint32_t q = bb_start;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                q++;
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD && in->dst && in->a && cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                    LirVReg v = in->dst;
                    if (def_pos[v] != q || def_bb[v] != bi || cross_bb[v] || use_pos[v] > p) continue;
                    /* Check cross-block uses: def_bb[v] == bi and cross_call might be true for calls,
                     * which is SAFE because slot_reg is callee-saved, UNLESS cross_call was set due
                     * to another block using v. Check if use_pos[v] <= p and no earlier block used v. */
                    uint32_t s = cx->vreg_slot_alias[in->a];
                    if (cx->slot_freg[s]) {
                        uint8_t sf = cx->slot_freg[s];
                        if ((sf - 1u) >= 16 && (cross_call[v] || used_at_call[v])) continue;
                        bool safe = true;
                        for (uint32_t k = 0; k < nstores; k++) {
                            if (cx->slot_freg[store_slot[k]] == sf &&
                                store_val[k] != v &&
                                store_pos[k] > def_pos[v] && store_pos[k] < use_pos[v]) {
                                safe = false;
                                break;
                            }
                        }
                        if (safe) cx->vreg_freg[v] = sf;
                        continue;
                    }
                    if (cx->slot_reg[s] < 19 && (cross_call[v] || used_at_call[v])) continue;
                    bool safe = true;
                    for (uint32_t k = 0; k < nstores; k++) {
                        if (cx->slot_reg[store_slot[k]] == cx->slot_reg[s] &&
                            store_val[k] != v &&
                            store_pos[k] > def_pos[v] && store_pos[k] < use_pos[v]) {
                            safe = false;
                            break;
                        }
                    }
                    if (safe) {
                        /* Verify v is not used in any other block (def_bb check). */
                        cx->vreg_reg[v] = cx->slot_reg[s];
                    }
                }
                /* Coalesce LI_ZEXT(LT_I8 -> LT_I64) from a coalesced LT_I8 promoted slot directly
                 * into its slot_reg (eliminates `mov x14, x2` before `add x3, x13, x14`!). */
                if (in->op == LI_ZEXT && in->src_ty == LT_I8 && in->dst && !cx->vreg_reg[in->dst] &&
                    ii > 0 && bb->insts.items[ii - 1].dst == in->a &&
                    bb->insts.items[ii - 1].op == LI_LOAD && bb->insts.items[ii - 1].ty == LT_I8 &&
                    cx->vreg_reg[in->a] && def_pos[in->dst] == q && def_bb[in->dst] == bi &&
                    !cross_bb[in->dst] && use_pos[in->dst] <= p &&
                    !(cx->vreg_reg[in->a] < 19 && (cross_call[in->dst] || used_at_call[in->dst]))) {
                    uint8_t sr = cx->vreg_reg[in->a];
                    bool safe = true;
                    for (uint32_t k = 0; k < nstores; k++) {
                        if (cx->slot_reg[store_slot[k]] == sr &&
                            store_pos[k] > def_pos[in->dst] && store_pos[k] < use_pos[in->dst]) {
                            safe = false; break;
                        }
                    }
                    if (safe) cx->vreg_reg[in->dst] = sr;
                }
                /* Direct destination coalescing: if an ALU/ICMP/LOAD op is immediately stored into
                 * promoted slot `s` and `slot_reg[s]` is not clobbered before `use_pos[in->dst]`,
                 * write directly into `slot_reg[s]` (eliminates `add x12, x7, #1; mov x7, x12; cmp x12, x19`)! */
                if (in->dst && !cx->vreg_reg[in->dst] && cx->vreg_slot_alias[in->dst] == UINT32_MAX &&
                    ii + 1 < bb->insts.len) {
                    bool ok_64 = (in->op == LI_ADD || in->op == LI_SUB || in->op == LI_MUL ||
                                  in->op == LI_ADD_OVF || in->op == LI_SUB_OVF ||
                                  in->op == LI_AND || in->op == LI_OR || in->op == LI_XOR ||
                                  in->op == LI_SHL || in->op == LI_LSHR || in->op == LI_ASHR ||
                                  in->op == LI_ROR_IMM || in->op == LI_BSWAP || in->op == LI_ROL || in->op == LI_ROR ||
                                  in->op == LI_LOAD || in->op == LI_SELECT) &&
                                 (in->ty == LT_I64 || in->ty == LT_PTR);
                    bool ok_32 = (in->op == LI_ADD || in->op == LI_SUB || in->op == LI_MUL ||
                                  in->op == LI_ADD_OVF || in->op == LI_SUB_OVF ||
                                  in->op == LI_AND || in->op == LI_OR || in->op == LI_XOR ||
                                  in->op == LI_SHL || in->op == LI_LSHR || in->op == LI_ASHR ||
                                  in->op == LI_ROR_IMM || in->op == LI_BSWAP || in->op == LI_ROL || in->op == LI_ROR ||
                                  in->op == LI_LOAD || in->op == LI_SELECT) &&
                                 in->ty == LT_I32;
                    bool ok_8 = (in->op == LI_ICMP || (in->op == LI_LOAD && in->ty == LT_I8));
                    if (ok_64 || ok_32 || ok_8) {
                        uint32_t st_step = 1;
                        const LirInst *nx = &bb->insts.items[ii + 1];
                        if (nx->op == LI_SLOT_ADDR && nx->dst && cx->vreg_slot_alias[nx->dst] != UINT32_MAX &&
                            ii + 2 < bb->insts.len) {
                            nx = &bb->insts.items[ii + 2];
                            st_step = 2;
                        }
                        if (nx->op == LI_STORE && nx->b == in->dst && nx->a &&
                            cx->vreg_slot_alias[nx->a] != UINT32_MAX &&
                            cx->slot_reg[cx->vreg_slot_alias[nx->a]] != 0 &&
                            ((ok_64 && (nx->ty == LT_I64 || nx->ty == LT_PTR)) ||
                             (ok_32 && nx->ty == LT_I32) ||
                             (ok_8 && nx->ty == LT_I8)) &&
                            def_pos[in->dst] == q && def_bb[in->dst] == bi &&
                            !cross_bb[in->dst] && use_pos[in->dst] <= p) {
                            uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[nx->a]];
                            bool safe = true;
                            if (use_pos[in->dst] > q + st_step) {
                                if (sr < 19 && (cross_call[in->dst] || used_at_call[in->dst]))
                                    safe = false;
                                for (uint32_t k = 0; k < nstores && safe; k++) {
                                    if (cx->slot_reg[store_slot[k]] == sr &&
                                        store_pos[k] > q + st_step && store_pos[k] < use_pos[in->dst])
                                        safe = false;
                                }
                            }
                            for (uint32_t j = 0; j < ncoal && safe; j++) {
                                if (coal_reg[j] == sr && !(use_pos[in->dst] <= coal_lo[j] || coal_hi[j] <= q))
                                    safe = false;
                            }
                            if (safe) {
                                cx->vreg_reg[in->dst] = sr;
                                if (ncoal < 128) {
                                    coal_lo[ncoal] = q;
                                    coal_hi[ncoal] = use_pos[in->dst];
                                    coal_reg[ncoal] = sr;
                                    ncoal++;
                                }
                            }
                        } else if (def_pos[in->dst] == q && def_bb[in->dst] == bi &&
                                   !cross_bb[in->dst] && use_pos[in->dst] <= p &&
                                   in->op != LI_ADD_OVF && in->op != LI_SUB_OVF &&
                                   in->op != LI_SELECT) {
                            /* General intra-block promoted-slot coalescing: if `in->dst` is
                             * stored to a promoted slot `sr` later in the same block, and `sr`
                             * is dead across `(q, store_pos[k])` and unclobbered until `use_pos`,
                             * write `in->dst` directly into `sr` to eliminate the later MOV. */
                            for (uint32_t k = 0; k < nstores; k++) {
                                if (store_val[k] != in->dst || store_pos[k] <= q) continue;
                                uint32_t ss = store_slot[k];
                                uint8_t sr = cx->slot_reg[ss];
                                if (!sr) continue;
                                uint8_t sty = slot_ty[ss];
                                bool ty_ok = (ok_64 && (sty == LT_I64 || sty == LT_PTR)) ||
                                             (ok_32 && sty == LT_I32) ||
                                             (ok_8 && sty == LT_I8);
                                if (!ty_ok) continue;
                                if (sr < 19 && (cross_call[in->dst] || used_at_call[in->dst]))
                                    continue;
                                uint32_t sp = store_pos[k];
                                uint32_t uend = use_pos[in->dst];
                                bool safe = true;
                                for (uint32_t j = 0; j < nloads && safe; j++) {
                                    if (load_reg[j] != sr) continue;
                                    if ((load_pos[j] < q && load_end[j] > q) ||
                                        (load_pos[j] > q && load_pos[j] < sp))
                                        safe = false;
                                }
                                for (uint32_t j = 0; j < nstores && safe; j++) {
                                    if (j == k || cx->slot_reg[store_slot[j]] != sr) continue;
                                    if (store_pos[j] > q && store_pos[j] < uend)
                                        safe = false;
                                }
                                for (uint32_t j = 0; j < ncoal && safe; j++) {
                                    if (coal_reg[j] == sr && !(uend <= coal_lo[j] || coal_hi[j] <= q))
                                        safe = false;
                                }
                                if (safe) {
                                    cx->vreg_reg[in->dst] = sr;
                                    if (ncoal < 128) {
                                        coal_lo[ncoal] = q;
                                        coal_hi[ncoal] = uend;
                                        coal_reg[ncoal] = sr;
                                        ncoal++;
                                    }
                                    break;
                                }
                            }
                        }
                    } else if (in->ty == LT_V128 && ii + 1 < bb->insts.len && !cx->vreg_freg[in->dst]) {
                        uint32_t st_step = 1;
                        const LirInst *nx = &bb->insts.items[ii + 1];
                        if (nx->op == LI_SLOT_ADDR && nx->dst && cx->vreg_slot_alias[nx->dst] != UINT32_MAX &&
                            ii + 2 < bb->insts.len) {
                            nx = &bb->insts.items[ii + 2];
                            st_step = 2;
                        }
                        if (nx->op == LI_STORE && nx->ty == LT_V128 && nx->b == in->dst && nx->a &&
                            cx->vreg_slot_alias[nx->a] != UINT32_MAX &&
                            cx->slot_freg[cx->vreg_slot_alias[nx->a]] &&
                            def_pos[in->dst] == q && def_bb[in->dst] == bi &&
                            !cross_bb[in->dst] && use_pos[in->dst] <= p) {
                            uint8_t sf = cx->slot_freg[cx->vreg_slot_alias[nx->a]];
                            bool safe = !cross_call[in->dst];
                            if (use_pos[in->dst] > q + st_step) {
                                for (uint32_t k = 0; k < nstores && safe; k++) {
                                    if (cx->slot_freg[store_slot[k]] == sf &&
                                        store_pos[k] > q + st_step && store_pos[k] < use_pos[in->dst])
                                        safe = false;
                                }
                            }
                            if (safe) cx->vreg_freg[in->dst] = sf;
                        }
                    }
                }
            }
        }
    }

    /* Linear-scan allocation over caller-saved x12..x15 / remaining callee-saved x19..x28,
     * and dedicated FP registers d16..d31 (caller-saved when !has_v16) + d8..d15 (callee-saved). */
    uint32_t reg_end[32];
    memset(reg_end, 0, sizeof reg_end);
    LirVReg reg_owner[32];
    memset(reg_owner, 0, sizeof reg_owner);
    uint32_t freg_end[32];
    LirVReg freg_owner[32];
    memset(freg_end, 0, sizeof freg_end);
    memset(freg_owner, 0, sizeof freg_owner);
    uint32_t spill_end[256];
    uint32_t nspills = 0;
    uint32_t *v_spill_idx = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_spill_idx);
    for (uint32_t v = 0; v <= nv; v++) v_spill_idx[v] = UINT32_MAX;
    uint32_t extra_spills = 0;
    uint32_t v128_spill_end[128];
    uint32_t n128_spills = 0;
    uint32_t *v128_spill_idx = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v128_spill_idx);
    for (uint32_t v = 0; v <= nv; v++) v128_spill_idx[v] = UINT32_MAX;
    uint32_t extra_v128_spills = 0;
    uint32_t used_callee_mask = 0;
    bool reg_is_slot[32];
    bool reg_has_slot_write[32];
    memset(reg_is_slot, 0, sizeof reg_is_slot);
    memset(reg_has_slot_write, 0, sizeof reg_has_slot_write);
    for (uint32_t s = 0; s < nslots; s++) {
        if (cx->slot_reg[s]) {
            reg_end[cx->slot_reg[s]] = UINT32_MAX;
            reg_is_slot[cx->slot_reg[s]] = true;
        }
        if (cx->slot_reg[s] >= 19) used_callee_mask |= (1u << cx->slot_reg[s]);
        if (cx->slot_freg[s]) freg_end[cx->slot_freg[s] - 1u] = UINT32_MAX;
    }
    bool *ls_is_const = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *ls_is_const);
    uint64_t *ls_const_val = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *ls_const_val);
    uint32_t *ls_fp_slot = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *ls_fp_slot);
    int32_t *ls_fp_off = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *ls_fp_off);
    memset(ls_is_const, 0, (nv + 1) * sizeof *ls_is_const);
    for (uint32_t v = 0; v <= nv; v++) { ls_fp_slot[v] = UINT32_MAX; ls_fp_off[v] = 0; }
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_CONST && in->dst && in->dst <= nv &&
                in->ty != LT_F32 && in->ty != LT_F64) {
                ls_is_const[in->dst] = true;
                ls_const_val[in->dst] = in->imm;
            } else if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= nv &&
                       in->slot < nslots && !cx->slot_reg[in->slot] && !cx->slot_freg[in->slot]) {
                ls_fp_slot[in->dst] = in->slot;
                ls_fp_off[in->dst] = (int32_t)in->imm;
            } else if (in->op == LI_ADD && in->dst && in->dst <= nv &&
                       in->a && in->a <= nv && ls_fp_slot[in->a] != UINT32_MAX &&
                       in->b && in->b <= nv && ls_is_const[in->b] && ls_const_val[in->b] <= 0x100000u) {
                ls_fp_slot[in->dst] = ls_fp_slot[in->a];
                ls_fp_off[in->dst] = ls_fp_off[in->a] + (int32_t)ls_const_val[in->b];
            }
            if (in->op == LI_STORE && in->a && in->a <= nv &&
                cx->vreg_slot_alias[in->a] != UINT32_MAX) {
                uint8_t sr = cx->slot_reg[cx->vreg_slot_alias[in->a]];
                if (sr) reg_has_slot_write[sr] = true;
            }
            if (in->dst && in->dst <= nv && cx->vreg_reg[in->dst] &&
                reg_is_slot[cx->vreg_reg[in->dst]] &&
                !(in->op == LI_LOAD && in->a && in->a <= nv &&
                  cx->vreg_slot_alias[in->a] != UINT32_MAX &&
                  cx->slot_reg[cx->vreg_slot_alias[in->a]] == cx->vreg_reg[in->dst])) {
                reg_has_slot_write[cx->vreg_reg[in->dst]] = true;
            }
        }
    }

    /* Visit vregs in non-decreasing live_start order so linear-scan reg_end[] expiration
     * is sound even with loop back-edges, out-of-order cold blocks, or inverted block order. */
    LirVReg *alloc_v = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *alloc_v);
    uint32_t nalloc = 0;
    bool *alloc_seen = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *alloc_seen);
    memset(alloc_seen, 0, (nv + 1) * sizeof *alloc_seen);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirVReg v = bb->insts.items[ii].dst;
            if (!v || alloc_seen[v] || def_pos[v] == UINT32_MAX ||
                cx->vreg_slot_alias[v] != UINT32_MAX ||
                cx->vreg_reg[v] || cx->vreg_freg[v] || v_spill_idx[v] != UINT32_MAX ||
                v128_spill_idx[v] != UINT32_MAX) continue;
            alloc_seen[v] = true;
            alloc_v[nalloc++] = v;
        }
    }
    if (any_inverted) {
        for (uint32_t i = 1; i < nalloc; i++) {
            LirVReg kv = alloc_v[i];
            uint32_t ks = live_start[kv];
            uint32_t j = i;
            while (j > 0 && live_start[alloc_v[j - 1]] > ks) {
                alloc_v[j] = alloc_v[j - 1];
                j--;
            }
            alloc_v[j] = kv;
        }
    }
    uint8_t *v_max_depth = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_max_depth);
    memset(v_max_depth, 0, (nv + 1) * sizeof *v_max_depth);
    uint32_t *v_spill_cost = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_spill_cost);
    memset(v_spill_cost, 0, (nv + 1) * sizeof *v_spill_cost);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        if (is_cold[bi]) continue;
        uint8_t bd = loop_depth[bi];
        uint32_t bw = depth_wt[bd > 3 ? 3 : bd];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->dst && in->dst <= nv) {
                if (bd > v_max_depth[in->dst]) v_max_depth[in->dst] = bd;
                if (v_spill_cost[in->dst] < UINT32_MAX - bw) v_spill_cost[in->dst] += bw;
            }
            if (in->a && in->a <= nv) {
                if (bd > v_max_depth[in->a]) v_max_depth[in->a] = bd;
                if (v_spill_cost[in->a] < UINT32_MAX - bw) v_spill_cost[in->a] += bw;
            }
            if (in->b && in->b <= nv) {
                if (bd > v_max_depth[in->b]) v_max_depth[in->b] = bd;
                if (v_spill_cost[in->b] < UINT32_MAX - bw) v_spill_cost[in->b] += bw;
            }
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && av <= nv) {
                        if (bd > v_max_depth[av]) v_max_depth[av] = bd;
                        if (v_spill_cost[av] < UINT32_MAX - bw) v_spill_cost[av] += bw;
                    }
                }
            }
        }
        if (bb->term.val && bb->term.val <= nv) {
            if (bd > v_max_depth[bb->term.val]) v_max_depth[bb->term.val] = bd;
            if (v_spill_cost[bb->term.val] < UINT32_MAX - bw) v_spill_cost[bb->term.val] += bw;
        }
        if (bb->term.val2 && bb->term.val2 <= nv) {
            if (bd > v_max_depth[bb->term.val2]) v_max_depth[bb->term.val2] = bd;
            if (v_spill_cost[bb->term.val2] < UINT32_MAX - bw) v_spill_cost[bb->term.val2] += bw;
        }
    }
    for (uint32_t ai = 0; ai < nalloc; ai++) {
        LirVReg v = alloc_v[ai];
        const LirInst *din = &f->blocks.items[def_bb[v]].insts.items[def_ii[v]];
        uint32_t d = live_start[v], u = use_pos[v];
        if (v_is_v128[v]) {
            uint8_t fchosen = 0;
            if (!cross_call[v] && !has_v16) {
                /* Coalesce LI_VFMLA/LI_VFMLS destination with dying accumulator to avoid mov.16b! */
                if ((din->op == LI_VFMLA || din->op == LI_VFMLS) && din->nargs == 1) {
                    LirVReg cv = f->call_args.items[din->first_arg];
                    if (cv && cx->vreg_freg[cv] && use_pos[cv] <= d &&
                        cx->vreg_freg[cv] != cx->vreg_freg[din->a] &&
                        cx->vreg_freg[cv] != cx->vreg_freg[din->b]) {
                        uint8_t cr = (uint8_t)(cx->vreg_freg[cv] - 1u);
                        if ((cr >= 16 || (cr >= 4 && cr <= 7)) && freg_end[cr] <= d)
                            fchosen = cr;
                    }
                }
                /* Coalesce destructive ARMv8 SHA-256/SHA-512 destination with dying `a` operand! */
                bool is_sha_op = (din->op == LI_SHA256H || din->op == LI_SHA256H2 ||
                                  din->op == LI_SHA256SU0 || din->op == LI_SHA256SU1 ||
                                  din->op == LI_SHA512H || din->op == LI_SHA512H2 ||
                                  din->op == LI_SHA512SU0 || din->op == LI_SHA512SU1);
                if (!fchosen && is_sha_op && din->a && cx->vreg_freg[din->a] && use_pos[din->a] <= d &&
                    cx->vreg_freg[din->a] != cx->vreg_freg[din->b]) {
                    LirVReg cv = (din->nargs == 1) ? f->call_args.items[din->first_arg] : 0;
                    if (!cv || cx->vreg_freg[din->a] != cx->vreg_freg[cv]) {
                        uint8_t ar = (uint8_t)(cx->vreg_freg[din->a] - 1u);
                        if ((ar >= 16 || (ar >= 4 && ar <= 7)) && freg_end[ar] <= d)
                            fchosen = ar;
                    }
                }
                uint8_t av_r = (din->a && cx->vreg_freg[din->a]) ? (uint8_t)(cx->vreg_freg[din->a] - 1u) : 255u;
                uint8_t bv_r = (din->b && cx->vreg_freg[din->b]) ? (uint8_t)(cx->vreg_freg[din->b] - 1u) : 255u;
                uint8_t cv_r = (is_sha_op && din->nargs == 1 && f->call_args.items[din->first_arg] &&
                                cx->vreg_freg[f->call_args.items[din->first_arg]])
                    ? (uint8_t)(cx->vreg_freg[f->call_args.items[din->first_arg]] - 1u) : 255u;
                bool avoid_ab = (din->op == LI_VFMLA || din->op == LI_VFMLS);
                if (!fchosen) {
                    for (uint32_t r = 16; r <= 31; r++) {
                        if (freg_end[r] <= d &&
                            (!avoid_ab || (r != av_r && r != bv_r)) &&
                            (!is_sha_op || (r != bv_r && r != cv_r))) { fchosen = (uint8_t)r; break; }
                    }
                }
                if (!fchosen) {
                    for (uint32_t r = 4; r <= 7; r++) {
                        if (freg_end[r] <= d &&
                            (!avoid_ab || (r != av_r && r != bv_r)) &&
                            (!is_sha_op || (r != bv_r && r != cv_r))) { fchosen = (uint8_t)r; break; }
                    }
                }
                if (!fchosen && (avoid_ab || is_sha_op)) {
                    for (uint32_t r = 16; r <= 31; r++) {
                        if (freg_end[r] <= d) { fchosen = (uint8_t)r; break; }
                    }
                    if (!fchosen) {
                        for (uint32_t r = 4; r <= 7; r++) {
                            if (freg_end[r] <= d) { fchosen = (uint8_t)r; break; }
                        }
                    }
                }
            }
            if (fchosen) {
                cx->vreg_freg[v] = (uint8_t)(1u + fchosen);
                freg_end[fchosen] = u;
                freg_owner[fchosen] = v;
            } else {
                uint8_t evict_f = 0;
                uint32_t best_end = u;
                if (!cross_call[v] && !has_v16) {
                    for (uint32_t r = 16; r <= 31; r++) {
                        if (freg_owner[r] && freg_end[r] > best_end) { best_end = freg_end[r]; evict_f = (uint8_t)r; }
                    }
                    for (uint32_t r = 4; r <= 7; r++) {
                        if (freg_owner[r] && freg_end[r] > best_end) { best_end = freg_end[r]; evict_f = (uint8_t)r; }
                    }
                }
                if (evict_f) {
                    LirVReg ev = freg_owner[evict_f];
                    cx->vreg_freg[ev] = 0;
                    uint32_t si;
                    if (n128_spills < 128) { si = n128_spills++; v128_spill_end[si] = freg_end[evict_f]; }
                    else si = 128u + extra_v128_spills++;
                    v128_spill_idx[ev] = si;
                    cx->vreg_freg[v] = (uint8_t)(1u + evict_f);
                    freg_end[evict_f] = u;
                    freg_owner[evict_f] = v;
                } else {
                    uint32_t si = UINT32_MAX;
                    for (uint32_t k = 0; k < n128_spills; k++) {
                        if (v128_spill_end[k] <= d) { si = k; v128_spill_end[k] = u; break; }
                    }
                    if (si == UINT32_MAX) {
                        if (n128_spills < 128) { si = n128_spills++; v128_spill_end[si] = u; }
                        else si = 128u + extra_v128_spills++;
                    }
                    v128_spill_idx[v] = si;
                }
            }
            continue;
        }
        if (v_is_fp[v]) {
            uint8_t fchosen = 0;
            if (!cross_call[v] && !has_v16) {
                for (uint32_t r = 16; r <= 31; r++) {
                    if (freg_end[r] <= d) { fchosen = (uint8_t)r; break; }
                }
            }
            if (!fchosen) {
                for (uint32_t r = 8; r <= 15; r++) {
                    if (freg_end[r] <= d) { fchosen = (uint8_t)r; break; }
                }
            }
            if (fchosen) {
                cx->vreg_freg[v] = (uint8_t)(1u + fchosen);
                freg_end[fchosen] = u;
                if (fchosen >= 8 && fchosen <= 15) used_callee_fmask |= (1u << fchosen);
            } else {
                uint32_t si = UINT32_MAX;
                for (uint32_t k = 0; k < nspills; k++) {
                    if (spill_end[k] <= d) { si = k; spill_end[k] = u; break; }
                }
                if (si == UINT32_MAX) {
                    if (nspills < 256) { si = nspills++; spill_end[si] = u; }
                    else si = 256u + extra_spills++;
                }
                v_spill_idx[v] = si;
            }
            continue;
        }
        /* Fold constant-offset pointer adds (&stack_arr[c] and &readonly_slot_ptr[c]) directly
         * into ARM64 [sp/x29/base, #imm] addressing instead of burning registers on address temps. */
        if (din->op == LI_ADD && din->ty == LT_PTR) {
            if (ls_fp_slot[v] != UINT32_MAX) {
                cx->vreg_is_remat_fp[v] = true;
                continue;
            }
            if (din->a && din->a <= nv && din->b && din->b <= nv &&
                ls_is_const[din->b] && ls_const_val[din->b] <= 4095) {
                uint8_t ar = cx->vreg_reg[din->a];
                if (ar && reg_is_slot[ar] && !reg_has_slot_write[ar] &&
                    (ar >= 19 || !cross_call[v])) {
                    cx->vreg_is_remat_add[v] = true;
                    cx->vreg_remat_add_reg[v] = ar;
                    cx->vreg_remat_add_imm[v] = (uint32_t)ls_const_val[din->b];
                    continue;
                }
            }
        }
        uint8_t chosen = 0;
        /* Dying-source / copy-coalescing hint: if source `a` dies here and sits in a legal
         * free register, reuse it to eliminate copy/zext/trunc MOVs and keep registers compact. */
        if (din->a && din->a <= nv && cx->vreg_reg[din->a]) {
            uint8_t hr = cx->vreg_reg[din->a];
            bool legal = (hr >= next_callee && hr <= 28) ||
                         (!cross_call[v] && ((hr >= 12 && hr <= 15) ||
                                             (!used_at_call[v] && hr >= 1 && hr <= 7)));
            if (legal && reg_end[hr] <= d)
                chosen = hr;
        }
        if (!chosen && !cross_call[v]) {
            for (uint32_t r = 12; r <= 15; r++) {
                if (reg_end[r] <= d) { chosen = (uint8_t)r; break; }
            }
            if (!chosen && !used_at_call[v]) {
                for (uint32_t r = 1; r <= 7; r++) {
                    if (reg_end[r] <= d) { chosen = (uint8_t)r; break; }
                }
            }
        }
        if (!chosen && !(din->op == LI_CONST && din->imm == 0 &&
                         din->ty != LT_F32 && din->ty != LT_F64 && cross_call[v])) {
            for (uint32_t r = next_callee; r <= 28; r++) {
                if (reg_end[r] <= d) { chosen = (uint8_t)r; break; }
            }
        }
        if (chosen) {
            cx->vreg_reg[v] = chosen;
            reg_end[chosen] = u;
            reg_owner[chosen] = v;
            if (chosen >= 19) used_callee_mask |= (1u << chosen);
        } else if (din->op == LI_SLOT_ADDR ||
                   (din->op == LI_ADD && ls_fp_slot[v] != UINT32_MAX)) {
            /* Rematerialize spilled LI_SLOT_ADDR or LI_ADD(slot_addr, imm) from x29 at use sites. */
            cx->vreg_is_remat_fp[v] = true;
        } else if (din->op == LI_CONST &&
                   din->ty != LT_F32 && din->ty != LT_F64) {
            /* Rematerialize spilled integer LI_CONST at use sites instead of spilling to stack. */
            cx->vreg_is_remat_const[v] = true;
            cx->vreg_remat_const_val[v] = din->imm;
        } else if (din->op == LI_ADD &&
                   (din->ty == LT_PTR || din->ty == LT_I64) &&
                   din->a && din->a <= nv &&
                   din->b && din->b <= nv &&
                   cx->vreg_reg[din->a] &&
                   reg_is_slot[cx->vreg_reg[din->a]] &&
                   !reg_has_slot_write[cx->vreg_reg[din->a]] &&
                   (cx->vreg_reg[din->a] >= 19 || !cross_call[v]) &&
                   ls_is_const[din->b] &&
                   ls_const_val[din->b] <= 4095) {
            /* Rematerialize spilled `readonly_slot_reg + imm12` at use sites (single ADD) instead of spilling. */
            cx->vreg_is_remat_add[v] = true;
            cx->vreg_remat_add_reg[v] = cx->vreg_reg[din->a];
            cx->vreg_remat_add_imm[v] = (uint32_t)ls_const_val[din->b];
        } else {
            /* Spill-cost-density eviction (Chaitin-Briggs): compare `spill_cost / remaining_len`
             * using exact 64-bit cross-multiplication so short-lived high-density temps never
             * thrash to stack while high-use values (like Keccak d0..d4) outrank low-use long ranges. */
            uint8_t evict_r = 0;
            uint32_t best_cost = v_spill_cost[v];
            uint32_t best_len = (u > d) ? (u - d) : 1u;
            uint32_t best_end = u;
            #define TRY_EVICT_GPR(r) do { \
                LirVReg _ev = reg_owner[(r)]; \
                if (_ev && v_max_depth[_ev] <= v_max_depth[v]) { \
                    uint32_t _ec = v_spill_cost[_ev]; \
                    uint32_t _el = (reg_end[(r)] > d) ? (reg_end[(r)] - d) : 1u; \
                    uint64_t _lhs = (uint64_t)_ec * (uint64_t)best_len; \
                    uint64_t _rhs = (uint64_t)best_cost * (uint64_t)_el; \
                    if (_lhs < _rhs || (_lhs == _rhs && reg_end[(r)] > best_end)) { \
                        best_cost = _ec; best_len = _el; best_end = reg_end[(r)]; evict_r = (uint8_t)(r); \
                    } \
                } \
            } while (0)
            if (!cross_call[v]) {
                for (uint32_t r = 12; r <= 15; r++) TRY_EVICT_GPR(r);
                if (!used_at_call[v]) {
                    for (uint32_t r = 1; r <= 7; r++) TRY_EVICT_GPR(r);
                }
            }
            for (uint32_t r = next_callee; r <= 28; r++) TRY_EVICT_GPR(r);
            #undef TRY_EVICT_GPR
            if (evict_r) {
                LirVReg ev = reg_owner[evict_r];
                cx->vreg_reg[ev] = 0;
                uint32_t si;
                if (nspills < 256) { si = nspills++; spill_end[si] = reg_end[evict_r]; }
                else si = 256u + extra_spills++;
                v_spill_idx[ev] = si;
                cx->vreg_reg[v] = evict_r;
                reg_end[evict_r] = u;
                reg_owner[evict_r] = v;
                if (evict_r >= 19) used_callee_mask |= (1u << evict_r);
            } else {
                uint32_t si = UINT32_MAX;
                for (uint32_t k = 0; k < nspills; k++) {
                    if (spill_end[k] <= d) { si = k; spill_end[k] = u; break; }
                }
                if (si == UINT32_MAX) {
                    if (nspills < 256) { si = nspills++; spill_end[si] = u; }
                    else si = 256u + extra_spills++;
                }
                v_spill_idx[v] = si;
            }
        }
    }

    /* Hoist hot loop-used stack-array base pointers (`LI_SLOT_ADDR(s, 0)` for non-promoted
     * slots of size > 16) into free callee-saved GPRs initialized once in the prologue. */
    cx->slot_base_reg = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *cx->slot_base_reg);
    memset(cx->slot_base_reg, 0, (nslots + 1) * sizeof *cx->slot_base_reg);
    {
        uint32_t *base_wt = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *base_wt);
        memset(base_wt, 0, (nslots + 1) * sizeof *base_wt);
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            if (is_cold[bi] || loop_depth[bi] == 0) continue;
            uint32_t w = depth_wt[loop_depth[bi] > 3 ? 3 : loop_depth[bi]];
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots &&
                    !cx->slot_reg[in->slot] && !cx->slot_freg[in->slot] &&
                    f->slots.items[in->slot].size > 16) {
                    base_wt[in->slot] += w;
                }
            }
        }
        uint32_t nhoisted = 0;
        for (uint32_t r = 19; r <= 28 && nhoisted < 3; r++) {
            if (used_callee_mask & (1u << r)) continue;
            uint32_t best_s = UINT32_MAX, best_w = 0;
            for (uint32_t s = 0; s < nslots; s++) {
                if (!cx->slot_base_reg[s] && base_wt[s] > best_w) {
                    best_w = base_wt[s];
                    best_s = s;
                }
            }
            if (best_s == UINT32_MAX) break;
            cx->slot_base_reg[best_s] = (uint8_t)r;
            used_callee_mask |= (1u << r);
            nhoisted++;
        }
        if (nhoisted > 0) {
            for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots &&
                        in->dst && cx->slot_base_reg[in->slot]) {
                        cx->vreg_reg[in->dst] = cx->slot_base_reg[in->slot];
                        cx->vreg_is_remat_fp[in->dst] = false;
                    }
                }
            }
        }
    }

    /* Collect used callee-saved GPR and FP registers for prologue/epilogue save/restore. */
    uint32_t ns = 0;
    for (uint32_t r = 19; r <= 28; r++) {
        if (used_callee_mask & (1u << r))
            out_saved[ns++] = r;
    }
    *out_nsaved = ns;
    uint32_t nfs = 0;
    for (uint32_t r = 8; r <= 15; r++) {
        if (used_callee_fmask & (1u << r))
            cx->saved_fregs[nfs++] = r;
    }
    cx->nsaved_fregs = nfs;

    /* Assign stack frame offsets: callee-saved area first, then unpromoted slots (with
     * CFG-liveness multi-block + single-block StackColoring to reuse disjoint aggregate
     * temps across match arms and sequential blocks), then recycled spill slots. */
    /* Windows pushes saved registers above the frame record. */
    uint32_t frame = cx->tgt->abi == TARGET_ABI_WINDOWS_ARM64 ? 0 : ((ns + 1u) / 2u) * 16u + ((nfs + 1u) / 2u) * 16u;
    {
        uint32_t p_first_temp = (f->ret_ty != LT_VOID ? 1u : 0u);
        for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
            if (f->param_tys.items[pi] != LT_VOID) p_first_temp++;
        }
        uint32_t nb = f->blocks.len;
        uint32_t *sb_blk = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *sb_blk);
        uint32_t *sb_lo = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *sb_lo);
        uint32_t *sb_hi = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *sb_hi);
        bool *s_escaped = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *s_escaped);
        uint32_t *v_own_slot = arena_alloc(&cx->c->arena, (nv + 1) * sizeof *v_own_slot);
        for (uint32_t s = 0; s <= nslots; s++) {
            sb_blk[s] = UINT32_MAX; sb_lo[s] = UINT32_MAX; sb_hi[s] = 0; s_escaped[s] = false;
        }
        for (uint32_t v = 0; v <= nv; v++) v_own_slot[v] = UINT32_MAX;

        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->slot < nslots) {
                    uint32_t s = in->slot;
                    if (in->dst) v_own_slot[in->dst] = s;
                    if (sb_blk[s] == UINT32_MAX) sb_blk[s] = bi;
                    else if (sb_blk[s] != bi) sb_blk[s] = UINT32_MAX - 1u;
                    if (ii < sb_lo[s]) sb_lo[s] = ii;
                    if (ii > sb_hi[s]) sb_hi[s] = ii;
                } else if (in->op == LI_ADD && in->dst && in->a && v_own_slot[in->a] != UINT32_MAX) {
                    v_own_slot[in->dst] = v_own_slot[in->a];
                }
                if (in->op == LI_STORE && in->b && v_own_slot[in->b] != UINT32_MAX)
                    s_escaped[v_own_slot[in->b]] = true;
                if (in->a && v_own_slot[in->a] != UINT32_MAX) {
                    uint32_t s = v_own_slot[in->a];
                    if (sb_blk[s] != bi) sb_blk[s] = UINT32_MAX - 1u;
                    if (ii > sb_hi[s]) sb_hi[s] = ii;
                }
                if (in->b && v_own_slot[in->b] != UINT32_MAX) {
                    uint32_t s = v_own_slot[in->b];
                    if (sb_blk[s] != bi) sb_blk[s] = UINT32_MAX - 1u;
                    if (ii > sb_hi[s]) sb_hi[s] = ii;
                }
                if (lir_has_call_args(in->op)) {
                    bool may_retain = (in->op == LI_CALL_INDIRECT ||
                                       (in->op == LI_CALL && (!in->callee ||
                                        (strncmp(in->callee, "kf_", 3) != 0 &&
                                         strncmp(in->callee, "kdrop_", 6) != 0 &&
                                         strcmp(in->callee, "bhop_errbox_new") != 0))));
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && v_own_slot[av] != UINT32_MAX) {
                            uint32_t s = v_own_slot[av];
                            if (may_retain) s_escaped[s] = true;
                            if (sb_blk[s] != bi) sb_blk[s] = UINT32_MAX - 1u;
                            if (ii > sb_hi[s]) sb_hi[s] = ii;
                        }
                    }
                }
            }
            if (bb->term.val && v_own_slot[bb->term.val] != UINT32_MAX)
                s_escaped[v_own_slot[bb->term.val]] = true;
            if (bb->term.val2 && v_own_slot[bb->term.val2] != UINT32_MAX)
                s_escaped[v_own_slot[bb->term.val2]] = true;
        }

        /* Collect colorable slots (single-block AND multi-block non-escaping temp slots when nb <= 512). */
        uint32_t *c_list = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *c_list);
        uint32_t nc = 0;
        bool do_mblk = (nb >= 2 && nb <= 512);
        for (uint32_t i = 0; i < nslots; i++) {
            if (cx->slot_reg[i] || cx->slot_freg[i] || !slot_used[i] || sb_blk[i] == UINT32_MAX) {
                f->slots.items[i].offset = 0;
                continue;
            }
            if (i >= p_first_temp && !s_escaped[i] && (sb_blk[i] < UINT32_MAX - 1u || do_mblk)) {
                c_list[nc++] = i;
                continue;
            }
            uint32_t al = f->slots.items[i].align ? f->slots.items[i].align : 1;
            uint32_t sz = f->slots.items[i].size;
            frame = (frame + al - 1) & ~(al - 1);
            frame += sz;
            f->slots.items[i].offset = -(int32_t)frame;
        }

        /* For multi-block colorable slots, compute exact conservative live block set `fwd[s] & bwd[s]`. */
        uint32_t nwords = (nb + 63u) / 64u;
        uint64_t *live_bits = NULL;
        int32_t *mb_idx = NULL;
        uint32_t nmb = 0;
        if (do_mblk) {
            mb_idx = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *mb_idx);
            for (uint32_t s = 0; s <= nslots; s++) mb_idx[s] = -1;
            for (uint32_t ci = 0; ci < nc; ci++) {
                uint32_t s = c_list[ci];
                if (sb_blk[s] == UINT32_MAX - 1u) mb_idx[s] = (int32_t)(nmb++);
            }
            if (nmb > 0) {
                /* Build predecessor lists for reverse BFS. */
                uint32_t *pcnt = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *pcnt);
                memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
                for (uint32_t bi = 0; bi < nb; bi++) {
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb) pcnt[t->target]++;
                        if (t->other < nb) pcnt[t->other]++;
                    }
                }
                uint32_t *poff = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *poff);
                poff[0] = 0;
                for (uint32_t i = 0; i < nb; i++) poff[i + 1] = poff[i] + pcnt[i];
                uint32_t *preds = arena_alloc(&cx->c->arena, (poff[nb] + 1) * sizeof *preds);
                uint32_t *pcur = arena_alloc(&cx->c->arena, nb * sizeof *pcur);
                memcpy(pcur, poff, nb * sizeof *pcur);
                for (uint32_t bi = 0; bi < nb; bi++) {
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb) preds[pcur[t->target]++] = bi;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb) preds[pcur[t->target]++] = bi;
                        if (t->other < nb) preds[pcur[t->other]++] = bi;
                    }
                }

                uint64_t *used_bits = arena_alloc(&cx->c->arena, (size_t)nmb * nwords * sizeof *used_bits);
                memset(used_bits, 0, (size_t)nmb * nwords * sizeof *used_bits);
                for (uint32_t bi = 0; bi < nb; bi++) {
                    const LirBlock *bb = &f->blocks.items[bi];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->slot < nslots && mb_idx[in->slot] >= 0)
                            used_bits[(size_t)mb_idx[in->slot] * nwords + (bi >> 6)] |= (1ull << (bi & 63u));
                    }
                }

                live_bits = arena_alloc(&cx->c->arena, (size_t)nmb * nwords * sizeof *live_bits);
                uint64_t *fwd = arena_alloc(&cx->c->arena, nwords * sizeof *fwd);
                uint64_t *bwd = arena_alloc(&cx->c->arena, nwords * sizeof *bwd);
                uint32_t *q = arena_alloc(&cx->c->arena, (nb + 1) * sizeof *q);
                for (uint32_t mi = 0; mi < nmb; mi++) {
                    const uint64_t *ub = used_bits + (size_t)mi * nwords;
                    /* Forward reachability from ub. */
                    memcpy(fwd, ub, nwords * sizeof *fwd);
                    uint32_t qh = 0, qt = 0;
                    for (uint32_t bi = 0; bi < nb; bi++) {
                        if (ub[bi >> 6] & (1ull << (bi & 63u))) q[qt++] = bi;
                    }
                    while (qh < qt) {
                        const LirTerm *t = &f->blocks.items[q[qh++]].term;
                        if (t->kind == LTERM_JMP && t->target < nb) {
                            uint32_t nx = t->target;
                            if (!(fwd[nx >> 6] & (1ull << (nx & 63u)))) {
                                fwd[nx >> 6] |= (1ull << (nx & 63u)); q[qt++] = nx;
                            }
                        } else if (t->kind == LTERM_BR) {
                            uint32_t s2[2] = { t->target, t->other };
                            for (int k = 0; k < 2; k++) {
                                uint32_t nx = s2[k];
                                if (nx < nb && !(fwd[nx >> 6] & (1ull << (nx & 63u)))) {
                                    fwd[nx >> 6] |= (1ull << (nx & 63u)); q[qt++] = nx;
                                }
                            }
                        }
                    }
                    /* Backward reachability to ub. */
                    memcpy(bwd, ub, nwords * sizeof *bwd);
                    qh = 0; qt = 0;
                    for (uint32_t bi = 0; bi < nb; bi++) {
                        if (ub[bi >> 6] & (1ull << (bi & 63u))) q[qt++] = bi;
                    }
                    while (qh < qt) {
                        uint32_t cur = q[qh++];
                        for (uint32_t pi = poff[cur]; pi < poff[cur + 1]; pi++) {
                            uint32_t pr = preds[pi];
                            if (!(bwd[pr >> 6] & (1ull << (pr & 63u)))) {
                                bwd[pr >> 6] |= (1ull << (pr & 63u)); q[qt++] = pr;
                            }
                        }
                    }
                    uint64_t *lb = live_bits + (size_t)mi * nwords;
                    for (uint32_t w = 0; w < nwords; w++) lb[w] = fwd[w] & bwd[w];
                }
            }
        }

        /* Sort colorable slots by size descending, then first-fit color into shared buckets. */
        for (uint32_t i = 1; i < nc; i++) {
            uint32_t key = c_list[i];
            uint32_t ksz = f->slots.items[key].size;
            uint32_t j = i;
            while (j > 0 && f->slots.items[c_list[j - 1]].size < ksz) {
                c_list[j] = c_list[j - 1];
                j--;
            }
            c_list[j] = key;
        }
        int32_t *s_bucket = arena_alloc(&cx->c->arena, (nslots + 1) * sizeof *s_bucket);
        for (uint32_t s = 0; s <= nslots; s++) s_bucket[s] = -1;
        typedef struct StackBucket { int32_t off; uint32_t sz; uint32_t al; } StackBucket;
        StackBucket *buckets = arena_alloc(&cx->c->arena, (nc + 1) * sizeof *buckets);
        uint32_t nbuckets = 0;
        for (uint32_t ci = 0; ci < nc; ci++) {
            uint32_t s = c_list[ci];
            uint32_t sz = f->slots.items[s].size;
            uint32_t al = f->slots.items[s].align ? f->slots.items[s].align : 1;
            int32_t ms = (mb_idx && sb_blk[s] == UINT32_MAX - 1u) ? mb_idx[s] : -1;
            int32_t found = -1;
            for (uint32_t bi = 0; bi < nbuckets; bi++) {
                if (buckets[bi].sz < sz || buckets[bi].al < al) continue;
                bool clash = false;
                for (uint32_t cj = 0; cj < ci; cj++) {
                    uint32_t o = c_list[cj];
                    if (s_bucket[o] != (int32_t)bi) continue;
                    int32_t mo = (mb_idx && sb_blk[o] == UINT32_MAX - 1u) ? mb_idx[o] : -1;
                    if (ms < 0 && mo < 0) {
                        if (sb_blk[o] == sb_blk[s] && !(sb_hi[o] < sb_lo[s] || sb_hi[s] < sb_lo[o]))
                            clash = true;
                    } else if (ms < 0 && mo >= 0) {
                        uint32_t b1 = sb_blk[s];
                        if (live_bits[(size_t)mo * nwords + (b1 >> 6)] & (1ull << (b1 & 63u)))
                            clash = true;
                    } else if (ms >= 0 && mo < 0) {
                        uint32_t b2 = sb_blk[o];
                        if (live_bits[(size_t)ms * nwords + (b2 >> 6)] & (1ull << (b2 & 63u)))
                            clash = true;
                    } else {
                        const uint64_t *ls = live_bits + (size_t)ms * nwords;
                        const uint64_t *lo = live_bits + (size_t)mo * nwords;
                        for (uint32_t w = 0; w < nwords; w++) {
                            if (ls[w] & lo[w]) { clash = true; break; }
                        }
                    }
                    if (clash) break;
                }
                if (!clash) { found = (int32_t)bi; break; }
            }
            if (found >= 0) {
                s_bucket[s] = found;
                f->slots.items[s].offset = buckets[found].off;
            } else {
                frame = (frame + al - 1) & ~(al - 1);
                frame += sz;
                int32_t off = -(int32_t)frame;
                s_bucket[s] = (int32_t)nbuckets;
                buckets[nbuckets++] = (StackBucket){ .off = off, .sz = sz, .al = al };
                f->slots.items[s].offset = off;
            }
        }
    }
    for (uint32_t v = 1; v <= nv; v++) {
        if (cx->vreg_is_remat_fp[v] && ls_fp_slot[v] != UINT32_MAX)
            cx->vreg_remat_fp_off[v] = f->slots.items[ls_fp_slot[v]].offset + ls_fp_off[v];
    }
    frame = (frame + 7u) & ~7u;
    uint32_t spill_base = frame;
    uint32_t total_spills = nspills + extra_spills;
    for (uint32_t v = 1; v <= nv; v++) {
        if (v_spill_idx[v] != UINT32_MAX)
            cx->vreg_off[v] = -(int32_t)(spill_base + (v_spill_idx[v] + 1u) * 8u);
    }
    frame = spill_base + total_spills * 8u;
    if (n128_spills + extra_v128_spills > 0) {
        frame = (frame + 15u) & ~15u;
        uint32_t v128_base = frame;
        for (uint32_t v = 1; v <= nv; v++) {
            if (v128_spill_idx[v] != UINT32_MAX)
                cx->vreg_off[v] = -(int32_t)(v128_base + (v128_spill_idx[v] + 1u) * 16u);
        }
        frame = v128_base + (n128_spills + extra_v128_spills) * 16u;
    }
    if (csave_used_mask) {
        for (uint32_t r = 1; r <= 7; r++) {
            if (csave_used_mask & (1u << r)) {
                frame += 8u;
                cx->csave_off[r] = -(int32_t)frame;
            }
        }
    }
    frame = (frame + 15u) & ~15u;
    cx->frame_size = frame;
}

