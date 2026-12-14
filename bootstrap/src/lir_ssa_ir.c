/* Real SSA (`LI_PHI`) promotion (`mem2reg`), SSA-native unified interval +
 * difference-bound range prover & dominator-tree GVN, and phi destruction. */
#include "lir_opt_internal.h"

/* ---- Shared CFG & Dominator Tree Construction ---- */

typedef struct SsaCfg {
    uint32_t nb;
    bool *reach;
    uint32_t *rpo;
    uint32_t *rpo_num;
    uint32_t nrpo;
    uint32_t *poff;
    uint32_t *preds;
    int32_t *idom;
    uint32_t *dom_first;
    uint32_t *dom_next;
} SsaCfg;

static void ssa_cfg_build(Arena *arena, const LirFunc *f, SsaCfg *cfg)
{
    uint32_t nb = f->blocks.len;
    cfg->nb = nb;
    cfg->reach = arena_alloc(arena, (nb + 1) * sizeof *cfg->reach);
    cfg->rpo = arena_alloc(arena, (nb + 1) * sizeof *cfg->rpo);
    cfg->rpo_num = arena_alloc(arena, (nb + 1) * sizeof *cfg->rpo_num);
    memset(cfg->reach, 0, (nb + 1) * sizeof *cfg->reach);
    for (uint32_t b = 0; b <= nb; b++) cfg->rpo_num[b] = UINT32_MAX;
    cfg->nrpo = 0;
    if (nb == 0) return;

    /* Iterative DFS postorder -> RPO. */
    uint32_t *stk_b = arena_alloc(arena, (nb + 1) * sizeof *stk_b);
    uint8_t *stk_s = arena_alloc(arena, (nb + 1) * sizeof *stk_s);
    uint32_t *po = arena_alloc(arena, (nb + 1) * sizeof *po);
    uint32_t sp = 0, npo = 0;
    cfg->reach[0] = true;
    stk_b[sp] = 0; stk_s[sp] = 0; sp++;
    while (sp > 0) {
        uint32_t b = stk_b[sp - 1];
        uint8_t st = stk_s[sp - 1]++;
        const LirTerm *t = &f->blocks.items[b].term;
        uint32_t nx = UINT32_MAX;
        if (st == 0) {
            if ((t->kind == LTERM_JMP || t->kind == LTERM_BR) && t->target < nb) nx = t->target;
        } else if (st == 1) {
            if (t->kind == LTERM_BR && t->other < nb) nx = t->other;
        } else {
            po[npo++] = b;
            sp--;
            continue;
        }
        if (nx != UINT32_MAX && !cfg->reach[nx]) {
            cfg->reach[nx] = true;
            stk_b[sp] = nx; stk_s[sp] = 0; sp++;
        }
    }
    cfg->nrpo = npo;
    for (uint32_t i = 0; i < npo; i++) {
        uint32_t b = po[npo - 1 - i];
        cfg->rpo[i] = b;
        cfg->rpo_num[b] = i;
    }

    /* Predecessor lists (reachable predecessors only, deduplicated per block). */
    uint32_t *pcnt = arena_alloc(arena, (nb + 1) * sizeof *pcnt);
    memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
    for (uint32_t i = 0; i < npo; i++) {
        uint32_t b = cfg->rpo[i];
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
        else if (t->kind == LTERM_BR) {
            if (t->target < nb) pcnt[t->target]++;
            if (t->other < nb && t->other != t->target) pcnt[t->other]++;
        }
    }
    cfg->poff = arena_alloc(arena, (nb + 1) * sizeof *cfg->poff);
    cfg->poff[0] = 0;
    for (uint32_t b = 0; b < nb; b++) cfg->poff[b + 1] = cfg->poff[b] + pcnt[b];
    cfg->preds = arena_alloc(arena, (cfg->poff[nb] + 1) * sizeof *cfg->preds);
    uint32_t *pcur = arena_alloc(arena, (nb + 1) * sizeof *pcur);
    memcpy(pcur, cfg->poff, nb * sizeof *pcur);
    for (uint32_t i = 0; i < npo; i++) {
        uint32_t b = cfg->rpo[i];
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_JMP && t->target < nb) cfg->preds[pcur[t->target]++] = b;
        else if (t->kind == LTERM_BR) {
            if (t->target < nb) cfg->preds[pcur[t->target]++] = b;
            if (t->other < nb && t->other != t->target) cfg->preds[pcur[t->other]++] = b;
        }
    }

    /* Cooper-Harvey-Kennedy immediate dominators. */
    cfg->idom = arena_alloc(arena, (nb + 1) * sizeof *cfg->idom);
    for (uint32_t b = 0; b <= nb; b++) cfg->idom[b] = -1;
    cfg->idom[0] = 0;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t i = 1; i < npo; i++) {
            uint32_t b = cfg->rpo[i];
            int32_t new_id = -1;
            for (uint32_t pi = cfg->poff[b]; pi < cfg->poff[b + 1]; pi++) {
                uint32_t p = cfg->preds[pi];
                if (cfg->idom[p] < 0) continue;
                if (new_id < 0) {
                    new_id = (int32_t)p;
                } else {
                    int32_t f1 = (int32_t)p, f2 = new_id;
                    while (f1 != f2) {
                        while (cfg->rpo_num[f1] > cfg->rpo_num[f2]) f1 = cfg->idom[f1];
                        while (cfg->rpo_num[f2] > cfg->rpo_num[f1]) f2 = cfg->idom[f2];
                    }
                    new_id = f1;
                }
            }
            if (new_id != cfg->idom[b]) { cfg->idom[b] = new_id; changed = true; }
        }
    }

    cfg->dom_first = arena_alloc(arena, (nb + 1) * sizeof *cfg->dom_first);
    cfg->dom_next = arena_alloc(arena, (nb + 1) * sizeof *cfg->dom_next);
    for (uint32_t b = 0; b <= nb; b++) { cfg->dom_first[b] = UINT32_MAX; cfg->dom_next[b] = UINT32_MAX; }
    for (uint32_t i = npo; i-- > 1;) {
        uint32_t b = cfg->rpo[i];
        int32_t id = cfg->idom[b];
        if (id >= 0 && (uint32_t)id != b) {
            cfg->dom_next[b] = cfg->dom_first[id];
            cfg->dom_first[id] = b;
        }
    }
}

static inline LirVReg ssa_resolve(LirVReg *repl, uint32_t cap, LirVReg v)
{
    if (!v || v > cap || !repl[v]) return v;
    LirVReg r = v;
    while (r && r <= cap && repl[r] && repl[r] != r) r = repl[r];
    LirVReg c = v;
    while (c != r && c && c <= cap && repl[c]) {
        LirVReg nx = repl[c];
        repl[c] = r;
        c = nx;
    }
    return r;
}

static void ssa_apply_remap(LirFunc *f, LirVReg *repl, uint32_t cap)
{
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirInst *in = &bb->insts.items[ii];
            if (in->a) in->a = ssa_resolve(repl, cap, in->a);
            if (in->b) in->b = ssa_resolve(repl, cap, in->b);
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av) f->call_args.items[in->first_arg + k] = ssa_resolve(repl, cap, av);
                }
            } else if (in->op == LI_PHI) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg pv = f->phi_args.items[in->first_arg + k].val;
                    if (pv) f->phi_args.items[in->first_arg + k].val = ssa_resolve(repl, cap, pv);
                }
            }
        }
        if (bb->term.val) bb->term.val = ssa_resolve(repl, cap, bb->term.val);
        if (bb->term.val2) bb->term.val2 = ssa_resolve(repl, cap, bb->term.val2);
    }
}

/* ---- 1. Real SSA Promotion (`mem2reg` -> `LI_PHI`) ---- */

void lir_ssa_mem2reg(Arena *arena, LirFunc *f, uint32_t first_temp_slot)
{
    uint32_t nb = f->blocks.len;
    uint32_t nslots = f->slots.len;
    if (nb == 0 || nslots == 0) return;

    SsaCfg cfg;
    ssa_cfg_build(arena, f, &cfg);
    if (cfg.nrpo == 0) return;

    /* Identify promotable non-escaping scalar & LT_V128 slots. */
    SlotAccessInfo sa = lir_scan_slot_accesses(arena, f, true);
    bool *prom = arena_alloc(arena, (nslots + 1) * sizeof *prom);
    bool *is_param_slot = arena_alloc(arena, (nslots + 1) * sizeof *is_param_slot);
    uint8_t *sty = arena_alloc(arena, (nslots + 1) * sizeof *sty);
    bool *has_load = arena_alloc(arena, (nslots + 1) * sizeof *has_load);
    bool *has_store = arena_alloc(arena, (nslots + 1) * sizeof *has_store);
    memset(prom, 0, (nslots + 1) * sizeof *prom);
    memset(is_param_slot, 0, (nslots + 1) * sizeof *is_param_slot);
    memset(sty, 0, (nslots + 1) * sizeof *sty);
    memset(has_load, 0, (nslots + 1) * sizeof *has_load);
    memset(has_store, 0, (nslots + 1) * sizeof *has_store);

    for (uint32_t s = first_temp_slot; s < nslots; s++) {
        if (!sa.eligible[s] || (sa.type[s] != LT_I64 && sa.type[s] != LT_I32)) continue;
        prom[s] = true;
        sty[s] = sa.type[s];
    }

    /* Verify exact type uniformity across all reachable loads/stores and collect def blocks. */
    uint32_t nv = f->nvregs;
    /* Count per-slot stores so high-pressure multi-update accumulator banks
     * (>12 GPR phis or >4 V128 phis at a join) stay in in-place slot_reg/slot_freg
     * while all loop counters, indices, and intra-block temps promote to SSA. */
    uint32_t *store_cnt = arena_alloc(arena, (nslots + 1) * sizeof *store_cnt);
    memset(store_cnt, 0, (nslots + 1) * sizeof *store_cnt);
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        uint32_t bi = cfg.rpo[ri];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if ((in->op == LI_LOAD || in->op == LI_STORE) && in->a && in->a <= nv) {
                uint32_t s = sa.address[in->a];
                if (s != UINT32_MAX && s < nslots && prom[s]) {
                    if (in->ty != sty[s]) { prom[s] = false; continue; }
                    if (in->op == LI_LOAD) has_load[s] = true;
                    else { has_store[s] = true; store_cnt[s]++; }
                }
            }
        }
    }

    uint32_t nprom = 0;
    uint32_t *prom_list = arena_alloc(arena, (nslots + 1) * sizeof *prom_list);
    int32_t *slot_to_pi = arena_alloc(arena, (nslots + 1) * sizeof *slot_to_pi);
    for (uint32_t s = 0; s <= nslots; s++) slot_to_pi[s] = -1;
    for (uint32_t s = 0; s < nslots; s++) {
        if (!prom[s] || (!has_load[s] && !has_store[s])) { prom[s] = false; continue; }
        slot_to_pi[s] = (int32_t)nprom;
        prom_list[nprom++] = s;
    }
    if (nprom == 0) return;

    /* Compute dominance frontiers for reachable blocks. */
    typedef Vec(uint32_t) U32Vec;
    U32Vec *df = arena_alloc(arena, (nb + 1) * sizeof *df);
    memset(df, 0, (nb + 1) * sizeof *df);
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        uint32_t b = cfg.rpo[ri];
        if (cfg.poff[b + 1] - cfg.poff[b] < 2) continue;
        for (uint32_t pi = cfg.poff[b]; pi < cfg.poff[b + 1]; pi++) {
            uint32_t runner = cfg.preds[pi];
            while ((int32_t)runner != cfg.idom[b] && cfg.idom[runner] >= 0) {
                bool dup = false;
                for (uint32_t k = 0; k < df[runner].len; k++)
                    if (df[runner].items[k] == b) { dup = true; break; }
                if (!dup) vec_push(arena, &df[runner], b);
                if ((uint32_t)cfg.idom[runner] == runner) break;
                runner = (uint32_t)cfg.idom[runner];
            }
        }
    }

    /* Collect defining blocks per promoted slot. */
    U32Vec *def_blks = arena_alloc(arena, (nprom + 1) * sizeof *def_blks);
    memset(def_blks, 0, (nprom + 1) * sizeof *def_blks);
    uint32_t *seen_blk = arena_alloc(arena, (nb + 1) * sizeof *seen_blk);
    memset(seen_blk, 0, (nb + 1) * sizeof *seen_blk);
    uint32_t stamp = 1;
    for (uint32_t pi = 0; pi < nprom; pi++) {
        if (is_param_slot[prom_list[pi]]) vec_push(arena, &def_blks[pi], 0);
    }
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        uint32_t bi = cfg.rpo[ri];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_STORE && in->a && in->a <= nv) {
                uint32_t s = sa.address[in->a];
                if (s != UINT32_MAX && s < nslots && slot_to_pi[s] >= 0) {
                    uint32_t pi = (uint32_t)slot_to_pi[s];
                    if (def_blks[pi].len == 0 || def_blks[pi].items[def_blks[pi].len - 1] != bi)
                        vec_push(arena, &def_blks[pi], bi);
                }
            }
        }
    }

    /* Pre-check phi pressure per join block: if a join has >12 GPR phis or >4 V128 phis,
     * keep high-update accumulator slots in their in-place slots so backend slot_reg/slot_freg
     * coalescing avoids spilling the entire accumulator bank. */
    uint32_t *blk_gpr_phis = arena_alloc(arena, (nb + 1) * sizeof *blk_gpr_phis);
    uint32_t *blk_v128_phis = arena_alloc(arena, (nb + 1) * sizeof *blk_v128_phis);
    memset(blk_gpr_phis, 0, (nb + 1) * sizeof *blk_gpr_phis);
    memset(blk_v128_phis, 0, (nb + 1) * sizeof *blk_v128_phis);
    bool *slot_needs_phi = arena_alloc(arena, (nslots + 1) * sizeof *slot_needs_phi);
    memset(slot_needs_phi, 0, (nslots + 1) * sizeof *slot_needs_phi);
    uint32_t *wq = arena_alloc(arena, (nb + 1) * sizeof *wq);
    uint32_t *has_phi_stamp = arena_alloc(arena, (nb + 1) * sizeof *has_phi_stamp);
    memset(has_phi_stamp, 0, (nb + 1) * sizeof *has_phi_stamp);
    for (uint32_t pi = 0; pi < nprom; pi++) {
        uint32_t s = prom_list[pi];
        if (!has_load[s] || (def_blks[pi].len <= 1 && !has_store[s])) continue;
        stamp++;
        uint32_t qh = 0, qt = 0;
        for (uint32_t k = 0; k < def_blks[pi].len; k++) {
            uint32_t b = def_blks[pi].items[k];
            if (seen_blk[b] != stamp) { seen_blk[b] = stamp; wq[qt++] = b; }
        }
        while (qh < qt) {
            uint32_t b = wq[qh++];
            for (uint32_t k = 0; k < df[b].len; k++) {
                uint32_t y = df[b].items[k];
                if (has_phi_stamp[y] != stamp) {
                    has_phi_stamp[y] = stamp;
                    slot_needs_phi[s] = true;
                    if (sty[s] == LT_V128) blk_v128_phis[y]++;
                    else if (sty[s] != LT_F32 && sty[s] != LT_F64) blk_gpr_phis[y]++;
                    if (seen_blk[y] != stamp) { seen_blk[y] = stamp; wq[qt++] = y; }
                }
            }
        }
    }
    bool high_gpr_pressure = false, med_gpr_pressure = false, high_v128_pressure = false;
    for (uint32_t b = 0; b < nb; b++) {
        if (blk_gpr_phis[b] > 12) high_gpr_pressure = true;
        if (blk_gpr_phis[b] > 4) med_gpr_pressure = true;
        if (blk_v128_phis[b] > 4) high_v128_pressure = true;
    }
    if (high_gpr_pressure || med_gpr_pressure || high_v128_pressure) {
        for (uint32_t pi = 0; pi < nprom; pi++) {
            uint32_t s = prom_list[pi];
            if (high_v128_pressure && sty[s] == LT_V128 && slot_needs_phi[s]) {
                prom[s] = false;
            } else if (sty[s] != LT_V128 && sty[s] != LT_F32 && sty[s] != LT_F64 && slot_needs_phi[s]) {
                if ((high_gpr_pressure && store_cnt[s] > 2) || (med_gpr_pressure && store_cnt[s] > 4))
                    prom[s] = false;
            }
        }
    }

    /* Place LI_PHI nodes at iterated dominance frontiers. */
    typedef struct PlacedPhi {
        uint32_t slot;
        LirVReg dst;
        uint8_t ty;
        uint32_t first_arg;
        uint32_t nargs;
        uint32_t next_in_blk;
    } PlacedPhi;
    Vec(PlacedPhi) pphis = { 0 };
    uint32_t *b_phi_head = arena_alloc(arena, (nb + 1) * sizeof *b_phi_head);
    for (uint32_t b = 0; b <= nb; b++) b_phi_head[b] = UINT32_MAX;

    for (uint32_t pi = 0; pi < nprom; pi++) {
        uint32_t s = prom_list[pi];
        if (!prom[s] || !has_load[s]) continue; /* write-only or deferred accumulator slot needs no phis! */
        if (def_blks[pi].len <= 1 && !has_store[s]) continue;
        stamp++;
        uint32_t qh = 0, qt = 0;
        for (uint32_t k = 0; k < def_blks[pi].len; k++) {
            uint32_t b = def_blks[pi].items[k];
            if (seen_blk[b] != stamp) { seen_blk[b] = stamp; wq[qt++] = b; }
        }
        while (qh < qt) {
            uint32_t b = wq[qh++];
            for (uint32_t k = 0; k < df[b].len; k++) {
                uint32_t y = df[b].items[k];
                if (has_phi_stamp[y] != stamp) {
                    has_phi_stamp[y] = stamp;
                    uint32_t pid = pphis.len;
                    uint32_t np = cfg.poff[y + 1] - cfg.poff[y];
                    uint32_t fa = f->phi_args.len;
                    for (uint32_t j = 0; j < np; j++) {
                        vec_push(arena, &f->phi_args, ((LirPhiArg){ .pred = cfg.preds[cfg.poff[y] + j], .val = 0 }));
                    }
                    vec_push(arena, &pphis, ((PlacedPhi){
                        .slot = s, .dst = ++f->nvregs, .ty = sty[s],
                        .first_arg = fa, .nargs = np, .next_in_blk = b_phi_head[y],
                    }));
                    b_phi_head[y] = pid;
                    if (seen_blk[y] != stamp) { seen_blk[y] = stamp; wq[qt++] = y; }
                }
            }
        }
    }

    /* Seed bb0 with initial LI_LOAD for each promoted parameter slot. */
    Vec(LirInst) bb0_prefix = { 0 };
    LirVReg *cur_val = arena_alloc(arena, (nslots + 1) * sizeof *cur_val);
    memset(cur_val, 0, (nslots + 1) * sizeof *cur_val);
    for (uint32_t pi = 0; pi < nprom; pi++) {
        uint32_t s = prom_list[pi];
        if (!prom[s] || !is_param_slot[s] || !has_load[s]) continue;
        LirVReg pa = ++f->nvregs;
        LirVReg pv = ++f->nvregs;
        vec_push(arena, &bb0_prefix, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = s }));
        vec_push(arena, &bb0_prefix, ((LirInst){ .op = LI_LOAD, .ty = sty[s], .dst = pv, .a = pa }));
        cur_val[s] = pv;
    }

    /* Dominator-tree preorder renaming. */
    uint32_t vcap = f->nvregs + nprom * 4u + 64u;
    LirVReg *v_repl = arena_alloc(arena, (vcap + 1) * sizeof *v_repl);
    memset(v_repl, 0, (vcap + 1) * sizeof *v_repl);

    typedef struct UndoEnt { uint32_t slot; LirVReg prev; } UndoEnt;
    Vec(UndoEnt) undo = { 0 };
    typedef struct DomFrame { uint32_t bi; uint32_t undo_mark; uint32_t next_child; } DomFrame;
    Vec(DomFrame) dstack = { 0 };
    vec_push(arena, &dstack, ((DomFrame){ .bi = 0, .undo_mark = 0, .next_child = cfg.dom_first[0] }));

    /* Track extra zero-init instructions needed at end of a block for uninitialized phi args. */
    Vec(LirInst) *extra_end = arena_alloc(arena, (nb + 1) * sizeof *extra_end);
    memset(extra_end, 0, (nb + 1) * sizeof *extra_end);

    while (dstack.len > 0) {
        DomFrame *fr = &dstack.items[dstack.len - 1];
        uint32_t bi = fr->bi;
        if (fr->next_child == cfg.dom_first[bi]) {
            /* First entry to `bi`. */
            fr->undo_mark = undo.len;
            for (uint32_t pid = b_phi_head[bi]; pid != UINT32_MAX; pid = pphis.items[pid].next_in_blk) {
                uint32_t s = pphis.items[pid].slot;
                vec_push(arena, &undo, ((UndoEnt){ .slot = s, .prev = cur_val[s] }));
                cur_val[s] = pphis.items[pid].dst;
            }
            LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst *in = &bb->insts.items[ii];
                if (in->a) in->a = ssa_resolve(v_repl, vcap, in->a);
                if (in->b) in->b = ssa_resolve(v_repl, vcap, in->b);
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av) f->call_args.items[in->first_arg + k] = ssa_resolve(v_repl, vcap, av);
                    }
                }
                if (in->op == LI_LOAD && in->a && in->a <= nv) {
                    uint32_t s = sa.address[in->a];
                    if (s != UINT32_MAX && s < nslots && prom[s]) {
                        if (cur_val[s]) {
                            if (in->dst <= vcap) v_repl[in->dst] = cur_val[s];
                            in->op = 255;
                        } else {
                            /* Uninitialized read: materialize zero. */
                            if (sty[s] == LT_V128) {
                                in->op = LI_VZERO; in->a = 0; in->b = 0; in->imm = 0;
                            } else {
                                in->op = LI_CONST; in->a = 0; in->b = 0; in->imm = 0;
                            }
                            vec_push(arena, &undo, ((UndoEnt){ .slot = s, .prev = cur_val[s] }));
                            cur_val[s] = in->dst;
                        }
                        continue;
                    }
                }
                if (in->op == LI_STORE && in->a && in->a <= nv) {
                    uint32_t s = sa.address[in->a];
                    if (s != UINT32_MAX && s < nslots && prom[s]) {
                        vec_push(arena, &undo, ((UndoEnt){ .slot = s, .prev = cur_val[s] }));
                        cur_val[s] = in->b;
                        in->op = 255;
                        continue;
                    }
                }
            }
            if (bb->term.val) bb->term.val = ssa_resolve(v_repl, vcap, bb->term.val);
            if (bb->term.val2) bb->term.val2 = ssa_resolve(v_repl, vcap, bb->term.val2);

            /* Populate phi incoming arguments in successors of `bi`. */
            uint32_t succs[2]; uint32_t nsucc = 0;
            if (bb->term.kind == LTERM_JMP && bb->term.target < nb) succs[nsucc++] = bb->term.target;
            else if (bb->term.kind == LTERM_BR) {
                if (bb->term.target < nb) succs[nsucc++] = bb->term.target;
                if (bb->term.other < nb && bb->term.other != bb->term.target) succs[nsucc++] = bb->term.other;
            }
            for (uint32_t si = 0; si < nsucc; si++) {
                uint32_t sb = succs[si];
                for (uint32_t pid = b_phi_head[sb]; pid != UINT32_MAX; pid = pphis.items[pid].next_in_blk) {
                    const PlacedPhi *pp = &pphis.items[pid];
                    LirVReg val = cur_val[pp->slot];
                    if (!val) {
                        val = ++f->nvregs;
                        LirInst zi = (pp->ty == LT_V128)
                            ? (LirInst){ .op = LI_VZERO, .ty = LT_V128, .dst = val }
                            : (LirInst){ .op = LI_CONST, .ty = pp->ty, .dst = val, .imm = 0 };
                        vec_push(arena, &extra_end[bi], zi);
                    }
                    for (uint32_t k = 0; k < pp->nargs; k++) {
                        if (f->phi_args.items[pp->first_arg + k].pred == bi) {
                            f->phi_args.items[pp->first_arg + k].val = val;
                            break;
                        }
                    }
                }
            }
        }
        uint32_t ch = fr->next_child;
        if (ch != UINT32_MAX) {
            fr->next_child = cfg.dom_next[ch];
            vec_push(arena, &dstack, ((DomFrame){ .bi = ch, .undo_mark = 0, .next_child = cfg.dom_first[ch] }));
        } else {
            while (undo.len > fr->undo_mark) {
                UndoEnt u = undo.items[--undo.len];
                cur_val[u.slot] = u.prev;
            }
            dstack.len--;
        }
    }

    /* Rebuild block instruction lists: prepending LI_PHIs (+ bb0 param seed loads),
     * dropping op==255 tombstones, and appending any extra_end zero-inits. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        if (!cfg.reach[bi]) continue;
        Vec(LirInst) out = { 0 };
        for (uint32_t pid = b_phi_head[bi]; pid != UINT32_MAX; pid = pphis.items[pid].next_in_blk) {
            const PlacedPhi *pp = &pphis.items[pid];
            vec_push(arena, &out, ((LirInst){
                .op = LI_PHI, .ty = pp->ty, .dst = pp->dst, .slot = pp->slot,
                .first_arg = pp->first_arg, .nargs = pp->nargs,
            }));
        }
        if (bi == 0) {
            for (uint32_t k = 0; k < bb0_prefix.len; k++) vec_push(arena, &out, bb0_prefix.items[k]);
        }
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            if (bb->insts.items[ii].op != 255) vec_push(arena, &out, bb->insts.items[ii]);
        }
        for (uint32_t k = 0; k < extra_end[bi].len; k++) vec_push(arena, &out, extra_end[bi].items[k]);
        bb->insts.items = out.items;
        bb->insts.len = out.len;
        bb->insts.cap = out.cap;
    }

    /* Simplify trivial LI_PHIs (`phi(x, x)` or `phi(x, self)` -> `x`) and dead LI_PHIs. */
    uint32_t nv2 = f->nvregs;
    LirVReg *p_repl = arena_alloc(arena, (nv2 + 1) * sizeof *p_repl);
    memset(p_repl, 0, (nv2 + 1) * sizeof *p_repl);
    bool any_triv = false;
    for (int iter = 0; iter < 6; iter++) {
        bool ch = false;
        for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
            LirBlock *bb = &f->blocks.items[cfg.rpo[ri]];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst *in = &bb->insts.items[ii];
                if (in->op != LI_PHI) break;
                if (p_repl[in->dst]) continue;
                LirVReg unique = 0;
                bool ok = true;
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg v = ssa_resolve(p_repl, nv2, f->phi_args.items[in->first_arg + k].val);
                    if (v == in->dst) continue;
                    if (!unique) unique = v;
                    else if (unique != v) { ok = false; break; }
                }
                if (ok && unique) {
                    p_repl[in->dst] = unique;
                    in->op = 255;
                    ch = true;
                    any_triv = true;
                }
            }
        }
        if (!ch) break;
    }
    if (any_triv) {
        ssa_apply_remap(f, p_repl, nv2);
        for (uint32_t bi = 0; bi < nb; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            uint32_t w = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                if (bb->insts.items[ii].op != 255) bb->insts.items[w++] = bb->insts.items[ii];
            }
            bb->insts.len = w;
        }
    }

    /* Prune dead LI_PHIs (mark-and-sweep over phis only so unused IDF phis vanish before phi_destruct). */
    bool *v_used = arena_alloc(arena, (nv2 + 1) * sizeof *v_used);
    memset(v_used, 0, (nv2 + 1) * sizeof *v_used);
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        const LirBlock *bb = &f->blocks.items[cfg.rpo[ri]];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_PHI) continue;
            if (in->a && in->a <= nv2) v_used[in->a] = true;
            if (in->b && in->b <= nv2) v_used[in->b] = true;
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && av <= nv2) v_used[av] = true;
                }
            }
        }
        if (bb->term.val && bb->term.val <= nv2) v_used[bb->term.val] = true;
        if (bb->term.val2 && bb->term.val2 <= nv2) v_used[bb->term.val2] = true;
    }
    /* Propagate liveness backward through LI_PHI args until fixpoint. */
    for (;;) {
        bool ch = false;
        for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
            const LirBlock *bb = &f->blocks.items[cfg.rpo[ri]];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op != LI_PHI) break;
                if (!v_used[in->dst]) continue;
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg pv = f->phi_args.items[in->first_arg + k].val;
                    if (pv && pv <= nv2 && !v_used[pv]) { v_used[pv] = true; ch = true; }
                }
            }
        }
        if (!ch) break;
    }
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        LirBlock *bb = &f->blocks.items[cfg.rpo[ri]];
        uint32_t w = 0;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            if (bb->insts.items[ii].op == LI_PHI && !v_used[bb->insts.items[ii].dst]) continue;
            bb->insts.items[w++] = bb->insts.items[ii];
        }
        bb->insts.len = w;
    }
}

/* ---- 2. Unified SSA Interval [lb, ub] + Difference-Bound Prover & Dominator GVN ---- */

typedef struct SsaDiffFact {
    LirVReg lo;
    LirVReg hi;
    uint64_t delta; /* lo + delta <= hi (unsigned, no wrap) */
} SsaDiffFact;

typedef struct SsaGvnEnt {
    uint8_t op, ty, src_ty, cond;
    uint8_t depth;
    bool a_const, b_const;
    uint64_t a_key, b_key;
    uint64_t imm;
    uint32_t slot;
    LirVReg dst;
} SsaGvnEnt;

static bool ssa_gvn_pure(const LirInst *in)
{
    switch (in->op) {
    case LI_ADD: case LI_SUB: case LI_MUL:
    case LI_AND: case LI_OR: case LI_XOR:
    case LI_SHL: case LI_LSHR: case LI_ASHR:
    case LI_ZEXT: case LI_SEXT: case LI_TRUNC:
    case LI_NOT: case LI_ROR_IMM: case LI_BSWAP:
    case LI_ROL: case LI_ROR:
        return true;
    case LI_NEG:
        return in->cond == 0;
    default:
        return false;
    }
}

static uint32_t ssa_gvn_hash(const SsaGvnEnt *e)
{
    uint64_t h = (uint64_t)e->op * 0x9E3779B97F4A7C15ULL;
    h ^= ((uint64_t)e->ty << 8) | ((uint64_t)e->src_ty << 16) | ((uint64_t)e->cond << 24)
       | ((uint64_t)e->a_const << 32) | ((uint64_t)e->b_const << 33);
    h ^= e->a_key * 0xBF58476D1CE4E5B9ULL;
    h ^= e->b_key * 0x94D049BB133111EBULL;
    h ^= e->imm ^ ((uint64_t)e->slot << 32);
    h ^= h >> 33; h *= 0xFF51AFD7ED558CCDULL; h ^= h >> 33;
    return (uint32_t)h;
}

static bool ssa_diff_proves_lt(const SsaDiffFact *df, uint32_t ndf,
                               LirVReg idx, LirVReg bound,
                               const LirVReg *aff_base, const uint64_t *aff_off, uint32_t nv)
{
    LirVReg ib = (idx <= nv && aff_base[idx]) ? aff_base[idx] : idx;
    uint64_t io = (idx <= nv && aff_base[idx]) ? aff_off[idx] : 0;
    for (uint32_t k = 0; k < ndf; k++) {
        if (df[k].hi == bound && df[k].lo == ib && io < df[k].delta)
            return true;
    }
    return false;
}

static bool ssa_diff_proves_no_add_ovf(const SsaDiffFact *df, uint32_t ndf,
                                       LirVReg base, uint64_t total_off)
{
    for (uint32_t k = 0; k < ndf; k++) {
        if (df[k].lo == base && total_off <= df[k].delta)
            return true;
    }
    return false;
}

void lir_ssa_range_and_gvn(Arena *arena, LirFunc *f, LirOptStats *stats)
{
    uint32_t nb = f->blocks.len;
    uint32_t nv = f->nvregs;
    if (nb == 0 || nv == 0) return;

    SsaCfg cfg;
    ssa_cfg_build(arena, f, &cfg);
    if (cfg.nrpo == 0) return;
    uint8_t *ldepth = lir_loop_depths(arena, f, NULL, NULL);

    /* Index definitions by vreg. */
    LirInst **def_in = arena_alloc(arena, (nv + 1) * sizeof *def_in);
    uint32_t *def_bi = arena_alloc(arena, (nv + 1) * sizeof *def_bi);
    memset(def_in, 0, (nv + 1) * sizeof *def_in);
    for (uint32_t v = 0; v <= nv; v++) def_bi[v] = UINT32_MAX;
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        uint32_t bi = cfg.rpo[ri];
        LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirInst *in = &bb->insts.items[ii];
            if (in->dst && in->dst <= nv) { def_in[in->dst] = in; def_bi[in->dst] = bi; }
        }
    }

    uint64_t *lb = arena_alloc(arena, (nv + 1) * sizeof *lb);
    uint64_t *ub = arena_alloc(arena, (nv + 1) * sizeof *ub);
    LirVReg *aff_base = arena_alloc(arena, (nv + 1) * sizeof *aff_base);
    uint64_t *aff_off = arena_alloc(arena, (nv + 1) * sizeof *aff_off);
    LirVReg *aff_eq_base = arena_alloc(arena, (nv + 1) * sizeof *aff_eq_base);
    uint64_t *aff_eq_off = arena_alloc(arena, (nv + 1) * sizeof *aff_eq_off);
    LirVReg *v_repl = arena_alloc(arena, (nv + 1) * sizeof *v_repl);
    for (uint32_t v = 0; v <= nv; v++) {
        lb[v] = 0ULL;
        ub[v] = UINT64_MAX;
        aff_base[v] = 0;
        aff_off[v] = 0;
        aff_eq_base[v] = 0;
        aff_eq_off[v] = 0;
        v_repl[v] = 0;
    }

    /* Identify read-only scalar slots (e.g. slice len/ptr param slots) so multiple
     * LI_LOAD(s) share the same canonical value ID for range/diff-bound facts without
     * hoisting them out of their parameter slots (preserving regalloc slot_reg/remat_add). */
    SlotAccessInfo ro_sa = lir_scan_slot_accesses(arena, f, false);
    uint32_t nslots = f->slots.len;
    bool *slot_written = arena_alloc(arena, (nslots + 1) * sizeof *slot_written);
    LirVReg *ro_canon = arena_alloc(arena, (nslots + 1) * sizeof *ro_canon);
    memset(slot_written, 0, (nslots + 1) * sizeof *slot_written);
    memset(ro_canon, 0, (nslots + 1) * sizeof *ro_canon);
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        const LirBlock *bb = &f->blocks.items[cfg.rpo[ri]];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_STORE && in->a && in->a <= nv) {
                uint32_t s = ro_sa.address[in->a];
                if (s != UINT32_MAX && s < nslots) slot_written[s] = true;
            }
        }
    }
    LirVReg *val_canon = arena_alloc(arena, (nv + 1) * sizeof *val_canon);
    for (uint32_t v = 0; v <= nv; v++) val_canon[v] = v;
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        const LirBlock *bb = &f->blocks.items[cfg.rpo[ri]];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_LOAD && (in->ty == LT_I64 || in->ty == LT_PTR) &&
                in->dst && in->dst <= nv && in->a && in->a <= nv) {
                uint32_t s = ro_sa.address[in->a];
                if (s != UINT32_MAX && s < nslots && ro_sa.eligible[s] && !slot_written[s]) {
                    if (!ro_canon[s]) ro_canon[s] = in->dst;
                    val_canon[in->dst] = ro_canon[s];
                }
            }
        }
    }

    /* Seed constants so loop-phi analysis sees constant bounds immediately. */
    for (uint32_t v = 1; v <= nv; v++) {
        if (def_in[v] && def_in[v]->op == LI_CONST) {
            uint64_t c = ssa_mask_ty(def_in[v]->imm, def_in[v]->ty);
            lb[v] = c;
            ub[v] = c;
        }
    }

    /* Pre-pass: prove [lb, ub] on counting-up and counting-down LI_PHI induction variables. */
    static const uint8_t inv_c[10] = { LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT, LC_UGE, LC_UGT, LC_ULE, LC_ULT };
    for (uint32_t ri = 0; ri < cfg.nrpo; ri++) {
        uint32_t bi = cfg.rpo[ri];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op != LI_PHI) break;
            if (in->ty != LT_I64 || in->nargs == 0) continue;
            uint64_t fwd_lo = UINT64_MAX, fwd_hi = 0;
            bool has_fwd = false, has_back = false;
            bool non_inc = true;
            bool up_ok = true;
            uint64_t up_bound = 0;
            for (uint32_t k = 0; k < in->nargs; k++) {
                LirPhiArg pa = f->phi_args.items[in->first_arg + k];
                if (pa.pred >= nb || !cfg.reach[pa.pred]) continue;
                if (cfg.rpo_num[pa.pred] < cfg.rpo_num[bi]) {
                    has_fwd = true;
                    if (lb[pa.val] < fwd_lo) fwd_lo = lb[pa.val];
                    if (ub[pa.val] > fwd_hi) fwd_hi = ub[pa.val];
                } else {
                    has_back = true;
                    /* Check non-increasing for ub propagation. */
                    const LirInst *di = (pa.val && pa.val <= nv) ? def_in[pa.val] : NULL;
                    if (!(di && di->ty == LT_I64 && di->a == in->dst &&
                          ((di->op == LI_SUB_OVF && !di->cond) || di->op == LI_UDIV || di->op == LI_LSHR || di->op == LI_AND)))
                        non_inc = false;
                    /* Check counting-up: iv = phi + step (const step >= 1). */
                    if (up_ok) {
                        uint64_t step = 0;
                        if (di && (di->op == LI_ADD || (di->op == LI_ADD_OVF && !di->cond)) && di->ty == LT_I64) {
                            if (di->a == in->dst && di->b <= nv && def_in[di->b] && def_in[di->b]->op == LI_CONST)
                                step = def_in[di->b]->imm;
                            else if (di->b == in->dst && di->a <= nv && def_in[di->a] && def_in[di->a]->op == LI_CONST)
                                step = def_in[di->a]->imm;
                        }
                        if (step == 0 || step > 0x1000000ULL) { up_ok = false; continue; }
                        bool edge_ok = false;
                        uint64_t eb = 0;
                        /* Case 1: latch branches directly on `iv < C` or `iv <= C` back to `bi`. */
                        const LirBlock *lbk = &f->blocks.items[pa.pred];
                        if (lbk->term.kind == LTERM_BR && lbk->term.val && lbk->term.val <= nv &&
                            def_in[lbk->term.val] && (lbk->term.target == bi || lbk->term.other == bi)) {
                            const LirInst *ci = def_in[lbk->term.val];
                            if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a <= nv && ci->b <= nv) {
                                uint8_t cc = (lbk->term.target == bi) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                if (cc == LC_ULT && ci->a == pa.val && lb[ci->b] == ub[ci->b] && ub[ci->b] > 0) {
                                    eb = ub[ci->b] - 1; edge_ok = true;
                                } else if (cc == LC_ULE && ci->a == pa.val && lb[ci->b] == ub[ci->b]) {
                                    eb = ub[ci->b]; edge_ok = true;
                                } else if (cc == LC_NE && ci->a == pa.val && lb[ci->b] == ub[ci->b] && step == 1 && ub[ci->b] > 0) {
                                    eb = ub[ci->b] - 1; edge_ok = true;
                                }
                            }
                        }
                        /* Case 2: latch's single predecessor `gb` branches on `phi != C` / `phi < C` into latch. */
                        if (!edge_ok && cfg.poff[pa.pred + 1] - cfg.poff[pa.pred] == 1) {
                            uint32_t gb_id = cfg.preds[cfg.poff[pa.pred]];
                            const LirBlock *gb = &f->blocks.items[gb_id];
                            if (gb->term.kind == LTERM_BR && gb->term.val && gb->term.val <= nv &&
                                def_in[gb->term.val] && (gb->term.target == pa.pred || gb->term.other == pa.pred)) {
                                const LirInst *ci = def_in[gb->term.val];
                                if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a <= nv && ci->b <= nv) {
                                    uint8_t cc = (gb->term.target == pa.pred) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                    if (cc == LC_NE && step == 1) {
                                        if (ci->a == in->dst && lb[ci->b] == ub[ci->b] && ub[ci->b] < UINT64_MAX) {
                                            eb = ub[ci->b]; edge_ok = true;
                                        } else if (ci->b == in->dst && lb[ci->a] == ub[ci->a] && ub[ci->a] < UINT64_MAX) {
                                            eb = ub[ci->a]; edge_ok = true;
                                        }
                                    } else if (cc == LC_ULT && ci->a == in->dst && lb[ci->b] == ub[ci->b] &&
                                               ub[ci->b] <= UINT64_MAX - step) {
                                        eb = ub[ci->b] - 1 + step; edge_ok = true;
                                    }
                                }
                            }
                        }
                        /* Case 3: header `bi` branches on `phi < C` into body dominating latch. */
                        if (!edge_ok && bb->term.kind == LTERM_BR && bb->term.val && bb->term.val <= nv &&
                            def_in[bb->term.val]) {
                            const LirInst *ci = def_in[bb->term.val];
                            if (ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a <= nv && ci->b <= nv) {
                                uint32_t succs[2] = { bb->term.target, bb->term.other };
                                for (int si = 0; si < 2 && !edge_ok; si++) {
                                    uint32_t body_b = succs[si];
                                    if (body_b >= nb || body_b == bi) continue;
                                    uint32_t cur_d = pa.pred;
                                    bool dom_ok = false;
                                    for (uint32_t st = 0; st < nb; st++) {
                                        if (cur_d == body_b) { dom_ok = true; break; }
                                        if (cur_d == bi || cur_d == 0 || cfg.idom[cur_d] < 0 || (uint32_t)cfg.idom[cur_d] == cur_d) break;
                                        cur_d = (uint32_t)cfg.idom[cur_d];
                                    }
                                    if (!dom_ok) continue;
                                    uint8_t cc = (si == 0) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                                    if (cc == LC_ULT && ci->a == in->dst && lb[ci->b] == ub[ci->b] &&
                                        ub[ci->b] <= UINT64_MAX - step) {
                                        eb = ub[ci->b] - 1 + step; edge_ok = true;
                                    }
                                }
                            }
                        }
                        if (!edge_ok) up_ok = false;
                        else if (eb > up_bound) up_bound = eb;
                    }
                }
            }
            if (has_fwd && !has_back) {
                lb[in->dst] = fwd_lo;
                ub[in->dst] = fwd_hi;
            } else if (has_fwd && has_back) {
                if (non_inc && fwd_hi < ub[in->dst]) ub[in->dst] = fwd_hi;
                if (up_ok && up_bound >= fwd_hi && up_bound < UINT64_MAX) {
                    ub[in->dst] = up_bound;
                    if (fwd_lo < UINT64_MAX && fwd_lo > lb[in->dst]) lb[in->dst] = fwd_lo;
                }
            }
        }
    }

    /* Dominator-tree preorder pass: scoped branch-edge refinement + interval/diff-bound
     * bounds/ovf elision + scoped dominator-tree GVN! */
    typedef struct RangeUndo { LirVReg v; uint64_t prev_lb, prev_ub; } RangeUndo;
    Vec(RangeUndo) r_undo = { 0 };
    enum { MAX_DF = 64 };
    SsaDiffFact df_stk[MAX_DF];
    uint32_t ndf = 0;

    enum { GVN_SZ = 512 };
    SsaGvnEnt gvn_tab[GVN_SZ];
    bool gvn_occ[GVN_SZ];
    memset(gvn_occ, 0, sizeof gvn_occ);
    Vec(uint32_t) gvn_undo = { 0 };

    typedef struct GvnFrame {
        uint32_t bi;
        uint32_t r_mark;
        uint32_t df_mark;
        uint32_t gvn_mark;
        uint32_t next_child;
    } GvnFrame;
    Vec(GvnFrame) dstack = { 0 };
    vec_push(arena, &dstack, ((GvnFrame){ .bi = 0, .next_child = cfg.dom_first[0] }));

    bool any_repl = false;
    bool any_br_folded = false;

    while (dstack.len > 0) {
        GvnFrame *fr = &dstack.items[dstack.len - 1];
        uint32_t bi = fr->bi;
        if (fr->next_child == cfg.dom_first[bi]) {
            fr->r_mark = r_undo.len;
            fr->df_mark = ndf;
            fr->gvn_mark = gvn_undo.len;

            /* Branch-edge predicate refinement when `bi` has a single reachable predecessor. */
            if (cfg.poff[bi + 1] - cfg.poff[bi] == 1) {
                uint32_t pb = cfg.preds[cfg.poff[bi]];
                const LirTerm *pt = &f->blocks.items[pb].term;
                if (pt->kind == LTERM_BR && pt->target != pt->other && pt->val && pt->val <= nv) {
                    LirVReg cv = ssa_resolve(v_repl, nv, pt->val);
                    const LirInst *ci = (cv <= nv) ? def_in[cv] : NULL;
                    if (ci && ci->op == LI_ICMP && ci->src_ty == LT_I64 && ci->a <= nv && ci->b <= nv) {
                        LirVReg ca = val_canon[ssa_resolve(v_repl, nv, ci->a)];
                        LirVReg cb = val_canon[ssa_resolve(v_repl, nv, ci->b)];
                        uint8_t cc = (bi == pt->target) ? ci->cond : (ci->cond < 10 ? inv_c[ci->cond] : 255);
                        if (cc == LC_ULT && ca && cb) {
                            if (ub[cb] > 0 && ub[cb] - 1 < ub[ca]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ ca, lb[ca], ub[ca] }));
                                ub[ca] = ub[cb] - 1;
                            }
                            if (lb[ca] < UINT64_MAX && lb[ca] + 1 > lb[cb]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ cb, lb[cb], ub[cb] }));
                                lb[cb] = lb[ca] + 1;
                            }
                            if (ndf < MAX_DF) df_stk[ndf++] = (SsaDiffFact){ ca, cb, 1 };
                            if (aff_eq_base[ca] && aff_eq_off[ca] < UINT64_MAX && ndf < MAX_DF)
                                df_stk[ndf++] = (SsaDiffFact){ aff_eq_base[ca], cb, aff_eq_off[ca] + 1 };
                        } else if (cc == LC_ULE && ca && cb) {
                            if (ub[cb] < ub[ca]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ ca, lb[ca], ub[ca] }));
                                ub[ca] = ub[cb];
                            }
                            if (lb[ca] > lb[cb]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ cb, lb[cb], ub[cb] }));
                                lb[cb] = lb[ca];
                            }
                            if (ndf < MAX_DF) df_stk[ndf++] = (SsaDiffFact){ ca, cb, 0 };
                            if (aff_eq_base[ca] && ndf < MAX_DF)
                                df_stk[ndf++] = (SsaDiffFact){ aff_eq_base[ca], cb, aff_eq_off[ca] };
                        } else if (cc == LC_UGE && ca && cb) {
                            if (lb[cb] > lb[ca]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ ca, lb[ca], ub[ca] }));
                                lb[ca] = lb[cb];
                            }
                            if (ub[ca] < ub[cb]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ cb, lb[cb], ub[cb] }));
                                ub[cb] = ub[ca];
                            }
                            if (ndf < MAX_DF) df_stk[ndf++] = (SsaDiffFact){ cb, ca, 0 };
                            if (aff_eq_base[cb] && ndf < MAX_DF)
                                df_stk[ndf++] = (SsaDiffFact){ aff_eq_base[cb], ca, aff_eq_off[cb] };
                        } else if (cc == LC_UGT && ca && cb) {
                            if (lb[cb] < UINT64_MAX && lb[cb] + 1 > lb[ca]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ ca, lb[ca], ub[ca] }));
                                lb[ca] = lb[cb] + 1;
                            }
                            if (ub[ca] > 0 && ub[ca] - 1 < ub[cb]) {
                                vec_push(arena, &r_undo, ((RangeUndo){ cb, lb[cb], ub[cb] }));
                                ub[cb] = ub[ca] - 1;
                            }
                            if (ndf < MAX_DF) df_stk[ndf++] = (SsaDiffFact){ cb, ca, 1 };
                            if (aff_eq_base[cb] && aff_eq_off[cb] < UINT64_MAX && ndf < MAX_DF)
                                df_stk[ndf++] = (SsaDiffFact){ aff_eq_base[cb], ca, aff_eq_off[cb] + 1 };
                        } else if (cc == LC_EQ && ca && cb) {
                            if (lb[cb] == ub[cb] && (lb[ca] != lb[cb] || ub[ca] != ub[cb])) {
                                vec_push(arena, &r_undo, ((RangeUndo){ ca, lb[ca], ub[ca] }));
                                lb[ca] = lb[cb]; ub[ca] = ub[cb];
                            } else if (lb[ca] == ub[ca] && (lb[cb] != lb[ca] || ub[cb] != ub[ca])) {
                                vec_push(arena, &r_undo, ((RangeUndo){ cb, lb[cb], ub[cb] }));
                                lb[cb] = lb[ca]; ub[cb] = ub[ca];
                            }
                        }
                    }
                }
            }

            LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_PHI) continue;
                if (in->a) in->a = ssa_resolve(v_repl, nv, in->a);
                if (in->b) in->b = ssa_resolve(v_repl, nv, in->b);
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av) f->call_args.items[in->first_arg + k] = ssa_resolve(v_repl, nv, av);
                    }
                }
                LirVReg a = (in->a <= nv) ? val_canon[in->a] : in->a;
                LirVReg b = (in->b <= nv) ? val_canon[in->b] : in->b;
                uint64_t la = (a <= nv) ? lb[a] : 0ULL, ua = (a <= nv) ? ub[a] : UINT64_MAX;
                uint64_t lbb = (b <= nv) ? lb[b] : 0ULL, ubb = (b <= nv) ? ub[b] : UINT64_MAX;
                uint64_t ty_max = ssa_mask_ty(UINT64_MAX, in->ty);

                if (in->op == LI_CHECK_BOUNDS && a <= nv && b <= nv) {
                    if (ua < lbb || ssa_diff_proves_lt(df_stk, ndf, a, b, aff_base, aff_off, nv)) {
                        in->op = 255;
                        if (stats) { stats->bounds_eliminated++; stats->ssa_bounds_elim++; }
                        continue;
                    }
                }
                if (in->op == LI_ICMP && in->src_ty == LT_I64 && a <= nv && b <= nv) {
                    int folded = -1;
                    if (in->cond == LC_ULT) {
                        if (ua < lbb || ssa_diff_proves_lt(df_stk, ndf, a, b, aff_base, aff_off, nv)) folded = 1;
                        else if (la >= ubb) folded = 0;
                    } else if (in->cond == LC_UGE) {
                        if (ua < lbb || ssa_diff_proves_lt(df_stk, ndf, a, b, aff_base, aff_off, nv)) folded = 0;
                        else if (la >= ubb) folded = 1;
                    } else if (in->cond == LC_ULE) {
                        if (ua <= lbb) folded = 1;
                        else if (la > ubb) folded = 0;
                    } else if (in->cond == LC_UGT) {
                        if (ua <= lbb) folded = 0;
                        else if (la > ubb) folded = 1;
                    } else if (in->cond == LC_EQ) {
                        if (la == ua && lbb == ubb) folded = (la == lbb) ? 1 : 0;
                        else if (ua < lbb || ubb < la) folded = 0;
                    } else if (in->cond == LC_NE) {
                        if (la == ua && lbb == ubb) folded = (la != lbb) ? 1 : 0;
                        else if (ua < lbb || ubb < la) folded = 1;
                    }
                    if (folded >= 0) {
                        in->op = LI_CONST; in->imm = (uint64_t)folded;
                        in->a = 0; in->b = 0; in->cond = 0;
                        if (in->dst <= nv) { lb[in->dst] = (uint64_t)folded; ub[in->dst] = (uint64_t)folded; }
                        if (stats) stats->ssa_consts_folded++;
                        continue;
                    }
                }
                if ((in->op == LI_ADD || (in->op == LI_ADD_OVF && !in->cond)) && in->ty == LT_I64 && a <= nv && b <= nv) {
                    bool no_ovf = (ua <= UINT64_MAX - ubb);
                    LirVReg ab = 0; uint64_t ao = 0;
                    if (ubb < UINT64_MAX) {
                        LirVReg ba = aff_base[a] ? aff_base[a] : a;
                        uint64_t oa = aff_base[a] ? aff_off[a] : 0;
                        if (oa <= UINT64_MAX - ubb) { ab = ba; ao = oa + ubb; }
                    } else if (ua < UINT64_MAX) {
                        LirVReg bb0 = aff_base[b] ? aff_base[b] : b;
                        uint64_t ob = aff_base[b] ? aff_off[b] : 0;
                        if (ob <= UINT64_MAX - ua) { ab = bb0; ao = ob + ua; }
                    }
                    if (!no_ovf && ab && ssa_diff_proves_no_add_ovf(df_stk, ndf, ab, ao))
                        no_ovf = true;
                    if (in->op == LI_ADD_OVF && no_ovf) {
                        in->op = LI_ADD; in->cond = 0;
                        if (stats) { stats->ovf_eliminated++; stats->ssa_ovf_elim++; }
                    }
                    if (in->dst <= nv) {
                        if (no_ovf) { lb[in->dst] = la + lbb; ub[in->dst] = ua + ubb; }
                        if (ab && (no_ovf || in->op == LI_ADD_OVF)) {
                            aff_base[in->dst] = ab;
                            aff_off[in->dst] = ao;
                            if (lbb == ubb) {
                                LirVReg eb0 = aff_eq_base[a] ? aff_eq_base[a] : a;
                                uint64_t eo0 = aff_eq_base[a] ? aff_eq_off[a] : 0;
                                if (eo0 <= UINT64_MAX - ubb) { aff_eq_base[in->dst] = eb0; aff_eq_off[in->dst] = eo0 + ubb; }
                            } else if (la == ua) {
                                LirVReg eb0 = aff_eq_base[b] ? aff_eq_base[b] : b;
                                uint64_t eo0 = aff_eq_base[b] ? aff_eq_off[b] : 0;
                                if (eo0 <= UINT64_MAX - ua) { aff_eq_base[in->dst] = eb0; aff_eq_off[in->dst] = eo0 + ua; }
                            }
                        }
                    }
                } else if ((in->op == LI_SUB || (in->op == LI_SUB_OVF && !in->cond)) && in->ty == LT_I64 && a <= nv && b <= nv) {
                    if (la >= ubb) {
                        if (in->op == LI_SUB_OVF) {
                            in->op = LI_SUB; in->cond = 0;
                            if (stats) { stats->ovf_eliminated++; stats->ssa_ovf_elim++; }
                        }
                        if (in->dst <= nv) {
                            lb[in->dst] = la - ubb;
                            ub[in->dst] = (ua >= lbb) ? (ua - lbb) : 0ULL;
                        }
                    } else if (in->op == LI_SUB_OVF && in->dst <= nv) {
                        ub[in->dst] = (ua >= lbb) ? (ua - lbb) : 0ULL;
                    }
                } else if ((in->op == LI_MUL || (in->op == LI_MUL_OVF && !in->cond)) && in->ty == LT_I64 && a <= nv && b <= nv) {
                    if (ubb == 0 || ua <= UINT64_MAX / ubb) {
                        if (in->op == LI_MUL_OVF) {
                            in->op = LI_MUL; in->cond = 0;
                            if (stats) { stats->ovf_eliminated++; stats->ssa_ovf_elim++; }
                        }
                        if (in->dst <= nv) { lb[in->dst] = la * lbb; ub[in->dst] = ua * ubb; }
                    }
                } else if (in->op == LI_SHL && in->ty == LT_I64 && a <= nv && b <= nv && lbb == ubb && ubb < 64) {
                    if (ua <= (UINT64_MAX >> ubb) && in->dst <= nv) {
                        lb[in->dst] = la << ubb;
                        ub[in->dst] = ua << ubb;
                    }
                } else if (in->op == LI_LSHR && a <= nv && b <= nv && lbb == ubb && in->dst <= nv) {
                    ub[in->dst] = logical_shift_bound(in->ty, ua, ubb);
                    if (ubb < ssa_bits_ty(in->ty)) lb[in->dst] = ssa_mask_ty(la, in->ty) >> ubb;
                } else if (in->op == LI_AND && a <= nv && b <= nv && in->dst <= nv) {
                    ub[in->dst] = (ua < ubb) ? ua : ubb;
                } else if (in->op == LI_ZEXT && a <= nv && in->dst <= nv) {
                    uint64_t sm = ssa_mask_ty(UINT64_MAX, in->src_ty);
                    lb[in->dst] = (la <= sm) ? la : 0ULL;
                    ub[in->dst] = (ua < sm) ? ua : sm;
                } else if (in->op == LI_LOAD && (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32) && in->dst <= nv) {
                    ub[in->dst] = ty_max;
                } else if (in->op == LI_CONST && in->dst <= nv) {
                    uint64_t c = ssa_mask_ty(in->imm, in->ty);
                    lb[in->dst] = c; ub[in->dst] = c;
                }

                /* Scoped dominator-tree GVN for pure SSA instructions. */
                if (in->dst && in->dst <= nv && ssa_gvn_pure(in)) {
                    bool ac = (in->a && in->a <= nv && lb[in->a] == ub[in->a]);
                    bool bc = (in->b && in->b <= nv && lb[in->b] == ub[in->b]);
                    uint64_t ak = ac ? lb[in->a] : (uint64_t)in->a;
                    uint64_t bk = bc ? lb[in->b] : (uint64_t)in->b;
                    if ((in->op == LI_ADD || in->op == LI_MUL || in->op == LI_AND ||
                         in->op == LI_OR || in->op == LI_XOR) &&
                        (ac > bc || (ac == bc && ak > bk))) {
                        bool tc = ac; ac = bc; bc = tc;
                        uint64_t tk = ak; ak = bk; bk = tk;
                    }
                    SsaGvnEnt key = {
                        .op = in->op, .ty = in->ty, .src_ty = in->src_ty, .cond = in->cond,
                        .depth = ldepth[bi],
                        .a_const = ac, .b_const = bc, .a_key = ak, .b_key = bk,
                        .imm = in->imm, .slot = in->slot, .dst = in->dst,
                    };
                    uint32_t h = ssa_gvn_hash(&key) & (GVN_SZ - 1u);
                    bool found = false;
                    for (uint32_t probe = 0; probe < 8; probe++) {
                        uint32_t idx = (h + probe) & (GVN_SZ - 1u);
                        if (!gvn_occ[idx]) {
                            gvn_occ[idx] = true;
                            gvn_tab[idx] = key;
                            vec_push(arena, &gvn_undo, idx);
                            break;
                        }
                        const SsaGvnEnt *e = &gvn_tab[idx];
                        if (e->op == key.op && e->ty == key.ty && e->src_ty == key.src_ty &&
                            e->cond == key.cond && e->depth == key.depth &&
                            e->a_const == key.a_const && e->b_const == key.b_const &&
                            e->a_key == key.a_key && e->b_key == key.b_key &&
                            e->imm == key.imm && e->slot == key.slot) {
                            v_repl[in->dst] = e->dst;
                            in->op = 255;
                            any_repl = true;
                            found = true;
                            if (stats) stats->cse_eliminated++;
                            break;
                        }
                    }
                    if (found) continue;
                }
            }
            if (bb->term.val) bb->term.val = ssa_resolve(v_repl, nv, bb->term.val);
            if (bb->term.val2) bb->term.val2 = ssa_resolve(v_repl, nv, bb->term.val2);
            if (bb->term.kind == LTERM_BR && bb->term.val && bb->term.val <= nv &&
                lb[bb->term.val] == ub[bb->term.val]) {
                bb->term.target = (lb[bb->term.val] != 0) ? bb->term.target : bb->term.other;
                bb->term.other = 0;
                bb->term.val = 0;
                bb->term.kind = LTERM_JMP;
                any_br_folded = true;
                if (stats) stats->ssa_branches_folded++;
            }
        }
        uint32_t ch = fr->next_child;
        if (ch != UINT32_MAX) {
            fr->next_child = cfg.dom_next[ch];
            vec_push(arena, &dstack, ((GvnFrame){ .bi = ch, .next_child = cfg.dom_first[ch] }));
        } else {
            while (r_undo.len > fr->r_mark) {
                RangeUndo u = r_undo.items[--r_undo.len];
                lb[u.v] = u.prev_lb; ub[u.v] = u.prev_ub;
            }
            ndf = fr->df_mark;
            while (gvn_undo.len > fr->gvn_mark) {
                gvn_occ[gvn_undo.items[--gvn_undo.len]] = false;
            }
            dstack.len--;
        }
    }

    if (any_repl) ssa_apply_remap(f, v_repl, nv);
    for (uint32_t bi = 0; bi < nb; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        uint32_t w = 0;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            if (bb->insts.items[ii].op != 255) bb->insts.items[w++] = bb->insts.items[ii];
        }
        bb->insts.len = w;
    }

    /* If any bounds/range branches folded, merge linear A -> B chains (updating LI_PHI preds!)
     * so downstream peepholes (like combine_byte_loads) see straight-line blocks. */
    if (any_br_folded) {
        for (int pass = 0; pass < 4; pass++) {
            uint32_t *pcnt = arena_alloc(arena, (nb + 1) * sizeof *pcnt);
            memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
            SsaCfg cfg2;
            ssa_cfg_build(arena, f, &cfg2);
            for (uint32_t ri = 0; ri < cfg2.nrpo; ri++) {
                uint32_t b = cfg2.rpo[ri];
                const LirTerm *t = &f->blocks.items[b].term;
                if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pcnt[t->target]++;
                    if (t->other < nb) pcnt[t->other]++;
                }
            }
            bool merged = false;
            for (uint32_t ri = 0; ri < cfg2.nrpo; ri++) {
                uint32_t a = cfg2.rpo[ri];
                LirBlock *ba = &f->blocks.items[a];
                if (ba->term.kind != LTERM_JMP) continue;
                uint32_t b = ba->term.target;
                if (b == a || b == 0 || b >= nb || pcnt[b] != 1) continue;
                LirBlock *bb = &f->blocks.items[b];
                /* Don't merge if B has any multi-arg LI_PHI. */
                bool has_phi = false;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    if (bb->insts.items[ii].op == LI_PHI) { has_phi = true; break; }
                }
                if (has_phi) continue;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++)
                    vec_push(arena, &ba->insts, bb->insts.items[ii]);
                ba->term = bb->term;
                bb->insts.len = 0;
                bb->term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                /* Update any LI_PHI in successors of B that referenced pred `b` -> `a`. */
                uint32_t succs[2]; uint32_t ns = 0;
                if (ba->term.kind == LTERM_JMP && ba->term.target < nb) succs[ns++] = ba->term.target;
                else if (ba->term.kind == LTERM_BR) {
                    if (ba->term.target < nb) succs[ns++] = ba->term.target;
                    if (ba->term.other < nb && ba->term.other != ba->term.target) succs[ns++] = ba->term.other;
                }
                for (uint32_t si = 0; si < ns; si++) {
                    const LirBlock *sb = &f->blocks.items[succs[si]];
                    for (uint32_t ii = 0; ii < sb->insts.len; ii++) {
                        const LirInst *in = &sb->insts.items[ii];
                        if (in->op != LI_PHI) break;
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            if (f->phi_args.items[in->first_arg + k].pred == b)
                                f->phi_args.items[in->first_arg + k].pred = a;
                        }
                    }
                }
                merged = true;
            }
            if (!merged) break;
        }
    }
}

/* ---- 3. Out-of-SSA Phi Destruction ---- */

void lir_ssa_phi_destruct(Arena *arena, LirFunc *f)
{
    uint32_t nb = f->blocks.len;
    bool any_phi = false;
    for (uint32_t bi = 0; bi < nb && !any_phi; bi++) {
        if (f->blocks.items[bi].insts.len > 0 && f->blocks.items[bi].insts.items[0].op == LI_PHI)
            any_phi = true;
    }
    if (!any_phi) { f->phi_args.len = 0; return; }

    typedef struct PhiStore {
        LirSlotId sid;
        uint8_t ty;
        LirVReg val;
        LirVReg phi_dst;
        uint32_t target_bi;
        uint32_t file_id, line;
    } PhiStore;
    Vec(PhiStore) *pred_stores = arena_alloc(arena, (nb + 1) * sizeof *pred_stores);
    memset(pred_stores, 0, (nb + 1) * sizeof *pred_stores);

    for (uint32_t bi = 0; bi < nb; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        uint32_t nphis = 0;
        while (nphis < bb->insts.len && bb->insts.items[nphis].op == LI_PHI) nphis++;
        if (nphis == 0) continue;

        Vec(LirInst) out = { 0 };
        for (uint32_t pi = 0; pi < nphis; pi++) {
            LirInst phi = bb->insts.items[pi];
            uint32_t sz = lir_type_size(phi.ty);
            LirSlotId sid = (phi.slot < f->slots.len && f->slots.items[phi.slot].size == sz)
                          ? phi.slot : f->slots.len;
            if (sid == f->slots.len)
                vec_push(arena, &f->slots, ((LirSlot){ .size = sz, .align = sz, .offset = 0, .is_phi = true }));

            LirVReg la = ++f->nvregs;
            vec_push(arena, &out, ((LirInst){
                .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = la, .slot = sid,
                .file_id = phi.file_id, .line = phi.line,
            }));
            vec_push(arena, &out, ((LirInst){
                .op = LI_LOAD, .ty = phi.ty, .dst = phi.dst, .a = la,
                .file_id = phi.file_id, .line = phi.line,
            }));

            for (uint32_t k = 0; k < phi.nargs; k++) {
                LirPhiArg pa = f->phi_args.items[phi.first_arg + k];
                if (pa.pred >= nb || !pa.val) continue;
                vec_push(arena, &pred_stores[pa.pred], ((PhiStore){
                    .sid = sid, .ty = phi.ty, .val = pa.val, .phi_dst = phi.dst,
                    .target_bi = bi, .file_id = phi.file_id, .line = phi.line,
                }));
            }
        }
        for (uint32_t ii = nphis; ii < bb->insts.len; ii++)
            vec_push(arena, &out, bb->insts.items[ii]);
        bb->insts.items = out.items;
        bb->insts.len = out.len;
        bb->insts.cap = out.cap;
    }

    /* Emit phi-copy stores in each predecessor: when `ps.val` is defined in `bi`
     * (and for self-loops, after the last use of `ps.phi_dst` in `bi`), place the
     * store right after `def(ps.val)` so backend regalloc coalesces them in-place! */
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (pred_stores[bi].len == 0) continue;
        LirBlock *bb = &f->blocks.items[bi];
        uint32_t nps = pred_stores[bi].len;
        uint32_t *insert_at = arena_alloc(arena, nps * sizeof *insert_at);
        for (uint32_t k = 0; k < nps; k++) {
            const PhiStore *ps = &pred_stores[bi].items[k];
            insert_at[k] = bb->insts.len;
            uint32_t def_idx = UINT32_MAX;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                if (bb->insts.items[ii].dst == ps->val && bb->insts.items[ii].op != LI_LOAD) {
                    def_idx = ii;
                    break;
                }
            }
            if (def_idx != UINT32_MAX) {
                bool ok = true;
                if (ps->target_bi == bi) {
                    for (uint32_t ii = def_idx + 1; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->a == ps->phi_dst || in->b == ps->phi_dst) { ok = false; break; }
                        if (lir_has_call_args(in->op)) {
                            for (uint32_t j = 0; j < in->nargs; j++)
                                if (f->call_args.items[in->first_arg + j] == ps->phi_dst) { ok = false; break; }
                        }
                        if (!ok) break;
                    }
                    if (bb->term.val == ps->phi_dst || bb->term.val2 == ps->phi_dst) ok = false;
                }
                if (ok) {
                    /* A call and LI_GET_RET1 form one definition. Capture both
                     * ABI result registers before storing either phi input. */
                    uint32_t after = def_idx + 1;
                    if (after < bb->insts.len && bb->insts.items[after].op == LI_GET_RET1)
                        after++;
                    insert_at[k] = after;
                }
            }
        }
        Vec(LirInst) out = { 0 };
        for (uint32_t ii = 0; ii <= bb->insts.len; ii++) {
            if (ii < bb->insts.len) vec_push(arena, &out, bb->insts.items[ii]);
            for (uint32_t k = 0; k < nps; k++) {
                if (insert_at[k] == (ii < bb->insts.len ? ii + 1 : bb->insts.len)) {
                    if (ii == bb->insts.len && insert_at[k] != bb->insts.len) continue;
                    if (ii < bb->insts.len && insert_at[k] == bb->insts.len) continue;
                    const PhiStore *ps = &pred_stores[bi].items[k];
                    LirVReg sa = ++f->nvregs;
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa, .slot = ps->sid,
                        .file_id = ps->file_id, .line = ps->line,
                    }));
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_STORE, .ty = ps->ty, .a = sa, .b = ps->val,
                        .file_id = ps->file_id, .line = ps->line,
                    }));
                }
            }
        }
        bb->insts.items = out.items;
        bb->insts.len = out.len;
        bb->insts.cap = out.cap;
    }
    f->phi_args.len = 0;
}
