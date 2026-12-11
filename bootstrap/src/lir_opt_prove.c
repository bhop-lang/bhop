/* LIR Pass 4e: Cooper-Harvey-Kennedy Dominator Tree, LICM, DomLoad GVN,
 * Go-style difference-bound `prove` (bounds/overflow/null check elimination),
 * and Pass 4f Loop Rotation. */
#include "lir_opt_internal.h"

/* Difference-bound constraint (Zones domain):
 *   rel == 0: a == b (delta == 0)
 *   rel == 2: a + delta <= b  (unsigned, no wrap: a <= b && b - a >= delta)
 * Special cases: `a <= b` is (rel=2, delta=0); `a < b` is (rel=2, delta=1);
 *                `a >= C` is (a=ZERO_SLOT, b=a, rel=2, delta=C). */
typedef struct ProveFact {
    uint32_t a, b;
    uint64_t delta;
    uint8_t rel;
    bool immut;
} ProveFact;

static void add_pfact(ProveFact *facts, uint32_t *nf, uint32_t max_facts, ProveFact pf)
{
    for (uint32_t k = 0; k < *nf; k++) {
        if (facts[k].rel == pf.rel && facts[k].a == pf.a && facts[k].b == pf.b) {
            if (pf.rel == 2 && pf.delta > facts[k].delta) facts[k].delta = pf.delta;
            if (pf.rel == 3 && pf.delta < facts[k].delta) facts[k].delta = pf.delta;
            if (pf.immut) facts[k].immut = true;
            return;
        }
    }
    if (*nf < max_facts) facts[(*nf)++] = pf;
}

static bool prove_eq(const ProveFact *facts, uint32_t nf, uint32_t x, uint32_t y)
{
    if (x == y) return true;
    for (uint32_t k = 0; k < nf; k++) {
        if (facts[k].rel == 0 &&
            ((facts[k].a == x && facts[k].b == y) || (facts[k].a == y && facts[k].b == x)))
            return true;
    }
    for (uint32_t k1 = 0; k1 < nf; k1++) {
        if (facts[k1].rel != 0) continue;
        uint32_t m = UINT32_MAX;
        if (facts[k1].a == x) m = facts[k1].b;
        else if (facts[k1].b == x) m = facts[k1].a;
        if (m == UINT32_MAX) continue;
        for (uint32_t k2 = 0; k2 < nf; k2++) {
            if (facts[k2].rel == 0 &&
                ((facts[k2].a == m && facts[k2].b == y) || (facts[k2].a == y && facts[k2].b == m)))
                return true;
        }
    }
    return false;
}

/* Prove `x + req_delta <= y` (unsigned, no wrap) via bounded relaxation over difference constraints. */
static bool prove_diff(const ProveFact *facts, uint32_t nf, uint32_t x, uint32_t y, uint64_t req_delta)
{
    if (x == y) return req_delta == 0;
    for (uint32_t k = 0; k < nf; k++) {
        if (facts[k].rel == 2 && facts[k].a == x && facts[k].b == y && facts[k].delta >= req_delta)
            return true;
        if (facts[k].rel == 0 && req_delta == 0 &&
            ((facts[k].a == x && facts[k].b == y) || (facts[k].a == y && facts[k].b == x)))
            return true;
    }
    if (nf < 2) return false;
    uint32_t nodes[36];
    uint64_t dist[36];
    uint32_t nn = 1;
    nodes[0] = x; dist[0] = 0;
    for (int pass = 0; pass < 4; pass++) {
        bool changed = false;
        for (uint32_t k = 0; k < nf; k++) {
            uint32_t u = facts[k].a, v = facts[k].b;
            uint64_t w = (facts[k].rel == 2) ? facts[k].delta : 0;
            for (uint32_t i = 0; i < nn; i++) {
                if (nodes[i] == u) {
                    uint64_t nd = (dist[i] <= UINT64_MAX - w) ? (dist[i] + w) : UINT64_MAX;
                    if (v == y && nd >= req_delta) return true;
                    uint32_t j = 0;
                    for (; j < nn; j++) if (nodes[j] == v) break;
                    if (j < nn) {
                        if (nd > dist[j]) { dist[j] = nd; changed = true; }
                    } else if (nn < 36) {
                        nodes[nn] = v; dist[nn] = nd; nn++; changed = true;
                    }
                    break;
                }
            }
            if (facts[k].rel == 0) {
                for (uint32_t i = 0; i < nn; i++) {
                    if (nodes[i] == v) {
                        uint64_t nd = dist[i];
                        if (u == y && nd >= req_delta) return true;
                        uint32_t j = 0;
                        for (; j < nn; j++) if (nodes[j] == u) break;
                        if (j < nn) {
                            if (nd > dist[j]) { dist[j] = nd; changed = true; }
                        } else if (nn < 36) {
                            nodes[nn] = u; dist[nn] = nd; nn++; changed = true;
                        }
                        break;
                    }
                }
            }
        }
        if (!changed) break;
    }
    return false;
}

static bool prove_lt(const ProveFact *facts, uint32_t nf, uint32_t x, uint32_t y)
{
    return prove_diff(facts, nf, x, y, 1);
}

static bool prove_le(const ProveFact *facts, uint32_t nf, uint32_t x, uint32_t y)
{
    return prove_diff(facts, nf, x, y, 0);
}

static bool const_needs_multi_insn(uint64_t imm)
{
    uint16_t h[4] = {
        (uint16_t)(imm & 0xFFFFu),
        (uint16_t)((imm >> 16) & 0xFFFFu),
        (uint16_t)((imm >> 32) & 0xFFFFu),
        (uint16_t)((imm >> 48) & 0xFFFFu),
    };
    uint32_t nz = 0, no = 0;
    for (uint32_t i = 0; i < 4; i++) {
        if (h[i] == 0) nz++;
        else if (h[i] == 0xFFFFu) no++;
    }
    if (nz >= 3 || no >= 3) return false; /* 1-insn MOVZ or MOVN */
    if ((imm & (imm + 1u)) == 0) return false; /* (1<<k)-1 ORR bitmask */
    if ((imm & (imm - 1u)) == 0) return false; /* 1<<bit ORR bitmask */
    uint64_t inv = ~imm;
    if ((inv & (inv + 1u)) == 0) return false; /* ~((1<<k)-1) ORR bitmask */
    return true;
}

/* ---- Iteration 9: SROA + Single-pred forwarding + Read-only copy forwarding + Const branch fold ---- */
/* SROA (Scalar Replacement of Aggregates) for non-escaping 9..32-byte local slots
 * (e.g. temp Slice { ptr, len }, Option { tag, val }, Range { lo, hi }).
 * Returns true if any slot was decomposed. */
/* Constant-LI_SLOT_ADDR pointer-slot propagation:
 * When an inlined `&self`/`&mut self` method binds a local struct's address into a
 * non-escaping 8-byte pointer slot `ps` (and every store to `ps` stores the exact same
 * `(target_slot, target_off)`), rewrite all `LI_LOAD.ptr(ps)` to `LI_SLOT_ADDR(target_slot, target_off)`
 * and delete the dead stores into `ps`. This un-escapes local structs (e.g. `List[u8]` in
 * `for (b in s) out.push(b)`) so `lir_sroa` can promote their fields into registers! */
void lir_opt_prove(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                   bool **slot_ok_p, uint32_t **v_def_slot_p,
                   bool **v_known_c_p, uint64_t **v_known_v_p,
                   LirOptStats *stats)
{
    uint32_t nb = f->blocks.len;
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    bool *slot_ok = *slot_ok_p;
    uint32_t *v_def_slot = *v_def_slot_p;
    bool *v_known_c = *v_known_c_p;
    uint64_t *v_known_v = *v_known_v_p;
    (void)nslots; (void)nv;
    /* Pass 4e (Phase-ordered Prove): Cooper-Harvey-Kennedy Dominator Tree + Go-style `prove`.
     * Runs up to 2 fixed-point iterations when `prove` folds constant branches, so secondary
     * bounds/overflow eliminations cascade AND Pass 4f (Loop Rotation) sees fresh dominators! */
    if (nb >= 2 && nb <= 1536) {
        for (int p4e_iter = 0; p4e_iter < 2; p4e_iter++) {
        nb = f->blocks.len;
        bool any_licm_hoisted = false;
        /* 1. Iterative DFS for reverse postorder (RPO). */
        uint32_t *rpo = arena_alloc(arena, nb * sizeof *rpo);
        int32_t *rpo_num = arena_alloc(arena, nb * sizeof *rpo_num);
        uint8_t *vis = arena_alloc(arena, nb * sizeof *vis);
        uint32_t *dfs_b = arena_alloc(arena, nb * sizeof *dfs_b);
        uint8_t *dfs_s = arena_alloc(arena, nb * sizeof *dfs_s);
        memset(vis, 0, nb);
        for (uint32_t i = 0; i < nb; i++) rpo_num[i] = -1;
        uint32_t sp_top = 0, nrpo = 0;
        vis[0] = 1; dfs_b[sp_top] = 0; dfs_s[sp_top] = 0; sp_top++;
        while (sp_top > 0) {
            uint32_t b = dfs_b[sp_top - 1];
            uint8_t st = dfs_s[sp_top - 1]++;
            const LirTerm *t = &f->blocks.items[b].term;
            uint32_t succ = UINT32_MAX;
            if (st == 0 && (t->kind == LTERM_JMP || t->kind == LTERM_BR)) succ = t->target;
            else if (st == 1 && t->kind == LTERM_BR) succ = t->other;
            else {
                sp_top--;
                rpo[nrpo++] = b;
                continue;
            }
            if (succ < nb && !vis[succ]) {
                vis[succ] = 1;
                dfs_b[sp_top] = succ; dfs_s[sp_top] = 0; sp_top++;
            }
        }
        for (uint32_t i = 0; i < nrpo / 2; i++) {
            uint32_t tmp = rpo[i]; rpo[i] = rpo[nrpo - 1 - i]; rpo[nrpo - 1 - i] = tmp;
        }
        for (uint32_t i = 0; i < nrpo; i++) rpo_num[rpo[i]] = (int32_t)i;

        /* 2. Build predecessor lists over reachable blocks and refresh v_def_slot. */
        uint32_t *pcnt = arena_alloc(arena, (nb + 1) * sizeof *pcnt);
        memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
        for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;
        for (uint32_t ri = 0; ri < nrpo; ri++) {
            uint32_t b = rpo[ri];
            const LirBlock *bb = &f->blocks.items[b];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots)
                    v_def_slot[in->dst] = in->slot;
            }
            const LirTerm *t = &bb->term;
            if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
            else if (t->kind == LTERM_BR) {
                if (t->target < nb) pcnt[t->target]++;
                if (t->other < nb) pcnt[t->other]++;
            }
        }
        uint32_t *poff = arena_alloc(arena, (nb + 1) * sizeof *poff);
        poff[0] = 0;
        for (uint32_t i = 0; i < nb; i++) poff[i + 1] = poff[i] + pcnt[i];
        uint32_t *preds = arena_alloc(arena, (poff[nb] + 1) * sizeof *preds);
        uint32_t *pcur = arena_alloc(arena, nb * sizeof *pcur);
        memcpy(pcur, poff, nb * sizeof *pcur);
        for (uint32_t ri = 0; ri < nrpo; ri++) {
            uint32_t b = rpo[ri];
            const LirTerm *t = &f->blocks.items[b].term;
            if (t->kind == LTERM_JMP && t->target < nb) preds[pcur[t->target]++] = b;
            else if (t->kind == LTERM_BR) {
                if (t->target < nb) preds[pcur[t->target]++] = b;
                if (t->other < nb) preds[pcur[t->other]++] = b;
            }
        }

        /* 3. Cooper-Harvey-Kennedy iterative immediate dominators. */
        int32_t *idom = arena_alloc(arena, nb * sizeof *idom);
        for (uint32_t i = 0; i < nb; i++) idom[i] = -1;
        idom[0] = 0;
        for (int iter = 0; iter < 32; iter++) {
            bool changed = false;
            for (uint32_t ri = 1; ri < nrpo; ri++) {
                uint32_t b = rpo[ri];
                int32_t new_id = -1;
                for (uint32_t pi = poff[b]; pi < poff[b + 1]; pi++) {
                    uint32_t p = preds[pi];
                    if (idom[p] < 0) continue;
                    if (new_id < 0) {
                        new_id = (int32_t)p;
                    } else {
                        int32_t f1 = (int32_t)p, f2 = new_id;
                        while (f1 != f2) {
                            while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                            while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                        }
                        new_id = f1;
                    }
                }
                if (new_id >= 0 && idom[b] != new_id) { idom[b] = new_id; changed = true; }
            }
            if (!changed) break;
        }

        /* 3b. Dominator-Tree LICM: hoist loop-invariant struct/header field loads `[p + off]`
         * into loop preheaders as immutable scalar slots (exposing them to `prove` and GPR promotion!). */
        if (p4e_iter <= 1) {
            uint8_t *in_loop = arena_alloc(arena, nb * sizeof *in_loop);
            uint32_t *lq = arena_alloc(arena, nb * sizeof *lq);
            bool *s_wr = arena_alloc(arena, (nslots + 1) * sizeof *s_wr);
            bool *hdr_deref = arena_alloc(arena, (nslots + 1) * sizeof *hdr_deref);
            uint32_t *vb_slot = arena_alloc(arena, (nv + 1) * sizeof *vb_slot);
            uint64_t *vb_off = arena_alloc(arena, (nv + 1) * sizeof *vb_off);
            uint32_t vb_cap = nv + 1;
            uint32_t sl_cap = nslots + 1;
            bool any_hoisted = false;

            for (uint32_t ri = 1; ri < nrpo; ri++) {
                uint32_t h = rpo[ri];
                /* Identify backedges and unique preheader for loop header h. */
                uint32_t nback = 0, nout = 0, pre = UINT32_MAX;
                for (uint32_t pi = poff[h]; pi < poff[h + 1]; pi++) {
                    uint32_t p = preds[pi];
                    /* Check if h dominates p. */
                    bool h_dom_p = false;
                    uint32_t cur = p;
                    while (true) {
                        if (cur == h) { h_dom_p = true; break; }
                        if (cur == 0 || idom[cur] < 0 || (uint32_t)idom[cur] == cur) break;
                        cur = (uint32_t)idom[cur];
                    }
                    if (h_dom_p) nback++;
                    else { nout++; pre = p; }
                }
                if (nback == 0 || nout != 1 || pre == UINT32_MAX) continue;
                bool pre_is_jmp = (f->blocks.items[pre].term.kind == LTERM_JMP && f->blocks.items[pre].term.target == h);
                bool pre_is_br = (f->blocks.items[pre].term.kind == LTERM_BR &&
                                  (f->blocks.items[pre].term.target == h || f->blocks.items[pre].term.other == h));
                if (!pre_is_jmp && !pre_is_br) continue;

                /* Collect natural loop body via reverse-DFS from backedge tails. */
                memset(in_loop, 0, nb);
                in_loop[h] = 1;
                uint32_t ltop = 0;
                for (uint32_t pi = poff[h]; pi < poff[h + 1]; pi++) {
                    uint32_t p = preds[pi];
                    if (p == pre || in_loop[p]) continue;
                    in_loop[p] = 1;
                    lq[ltop++] = p;
                }
                while (ltop > 0) {
                    uint32_t cur = lq[--ltop];
                    for (uint32_t pi = poff[cur]; pi < poff[cur + 1]; pi++) {
                        uint32_t p = preds[pi];
                        if (!in_loop[p]) { in_loop[p] = 1; lq[ltop++] = p; }
                    }
                }
                if (in_loop[pre]) continue;

                /* 3b-i. Hoist multi-instruction 64-bit constants, rodata/data table addresses,
                 *       and general Granlund-Montgomery constant-division magic multipliers into `pre`
                 *       (safe for both LTERM_JMP and LTERM_BR preheaders!). */
                if (p4e_iter == 0) {
                    uint64_t hc_vals[3];
                    LirSlotId hc_slots[3];
                    uint32_t nhc = 0;
                    uint8_t ha_ops[3];
                    uint64_t ha_imms[3];
                    LirSlotId ha_slots[3];
                    uint32_t nha = 0;
                    typedef struct DivHoist { uint64_t d; bool sgn; LirSlotId slot; } DivHoist;
                    DivHoist dhs[4];
                    uint32_t ndh = 0;
                    for (uint32_t bi = 0; bi < nb; bi++) {
                        if (!in_loop[bi]) continue;
                        const LirBlock *bb = &f->blocks.items[bi];
                        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                            const LirInst *in = &bb->insts.items[ii];
                            if ((in->op == LI_SDIV || in->op == LI_UDIV ||
                                 in->op == LI_SREM || in->op == LI_UREM) &&
                                in->ty == LT_I64 && in->b && in->b <= nv && v_known_c[in->b]) {
                                uint64_t d = v_known_v[in->b];
                                bool sgn = (in->op == LI_SDIV || in->op == LI_SREM);
                                LirMagicU64 mu; LirMagicS64 ms;
                                bool ok_m = sgn ? lir_magic_s64(d, &ms) : lir_magic_u64(d, &mu);
                                if (ok_m && ndh < 4) {
                                    bool dup = false;
                                    for (uint32_t k = 0; k < ndh; k++)
                                        if (dhs[k].d == d && dhs[k].sgn == sgn) { dup = true; break; }
                                    if (!dup) dhs[ndh++] = (DivHoist){ .d = d, .sgn = sgn, .slot = UINT32_MAX };
                                }
                            } else if (in->op == LI_CONST && in->ty == LT_I64 &&
                                       const_needs_multi_insn(in->imm) && nhc < 2) {
                                bool dup = false;
                                for (uint32_t k = 0; k < nhc; k++)
                                    if (hc_vals[k] == in->imm) { dup = true; break; }
                                if (!dup) {
                                    hc_vals[nhc] = in->imm;
                                    hc_slots[nhc] = UINT32_MAX;
                                    nhc++;
                                }
                            } else if ((in->op == LI_RODATA_ADDR || in->op == LI_DATA_ADDR) && nha < 3) {
                                bool dup = false;
                                for (uint32_t k = 0; k < nha; k++)
                                    if (ha_ops[k] == in->op && ha_imms[k] == in->imm) { dup = true; break; }
                                if (!dup) {
                                    ha_ops[nha] = in->op;
                                    ha_imms[nha] = in->imm;
                                    ha_slots[nha] = UINT32_MAX;
                                    nha++;
                                }
                            }
                        }
                    }
                    if (ndh > 0 || nhc > 0 || nha > 0) {
                        LirBlock *pb = &f->blocks.items[pre];
                        bool keep_last = (pre_is_br && pb->insts.len > 0 &&
                                          pb->insts.items[pb->insts.len - 1].dst == pb->term.val);
                        LirInst saved_cmp = keep_last ? pb->insts.items[--pb->insts.len] : (LirInst){0};
                        for (uint32_t k = 0; k < nhc; k++) {
                            LirSlotId hs = f->slots.len;
                            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
                            hc_slots[k] = hs;
                            LirVReg vc = ++f->nvregs, va = ++f->nvregs;
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = hc_vals[k] }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = va, .slot = hs }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = va, .b = vc }));
                        }
                        for (uint32_t k = 0; k < nha; k++) {
                            LirSlotId hs = f->slots.len;
                            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
                            ha_slots[k] = hs;
                            LirVReg vr = ++f->nvregs, va = ++f->nvregs;
                            vec_push(arena, &pb->insts, ((LirInst){ .op = ha_ops[k], .ty = LT_PTR, .dst = vr, .imm = ha_imms[k] }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = va, .slot = hs }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = va, .b = vr }));
                        }
                        for (uint32_t bi = 0; bi < nb; bi++) {
                            if (!in_loop[bi]) continue;
                            LirBlock *bb = &f->blocks.items[bi];
                            Vec(LirInst) out = {0};
                            bool changed_bb = false;
                            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                LirInst in = bb->insts.items[ii];
                                if ((in.op == LI_SDIV || in.op == LI_UDIV ||
                                     in.op == LI_SREM || in.op == LI_UREM) &&
                                    in.ty == LT_I64 && in.b && in.b <= nv && v_known_c[in.b] && ndh > 0) {
                                    bool sgn = (in.op == LI_SDIV || in.op == LI_SREM);
                                    bool is_rem = (in.op == LI_SREM || in.op == LI_UREM);
                                    uint64_t div_c = v_known_v[in.b];
                                    uint32_t dhi = UINT32_MAX;
                                    for (uint32_t k = 0; k < ndh; k++)
                                        if (dhs[k].d == div_c && dhs[k].sgn == sgn) { dhi = k; break; }
                                    if (dhi != UINT32_MAX) {
                                        LirMagicU64 mu = {0}; LirMagicS64 ms = {0};
                                        if (sgn) lir_magic_s64(div_c, &ms);
                                        else lir_magic_u64(div_c, &mu);
                                        if (dhs[dhi].slot == UINT32_MAX) {
                                            dhs[dhi].slot = f->slots.len;
                                            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
                                            LirVReg vm = ++f->nvregs, vma = ++f->nvregs;
                                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vm, .imm = sgn ? ms.mul : mu.mul }));
                                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vma, .slot = dhs[dhi].slot }));
                                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vma, .b = vm }));
                                        }
                                        LirVReg ma = ++f->nvregs, mv = ++f->nvregs, mh = ++f->nvregs;
                                        vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ma, .slot = dhs[dhi].slot, .file_id = in.file_id, .line = in.line }));
                                        vec_push(arena, &out, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = mv, .a = ma, .file_id = in.file_id, .line = in.line }));
                                        LirVReg qv = is_rem ? ++f->nvregs : in.dst;
                                        if (!sgn) {
                                            LirVReg xp = in.a;
                                            if (mu.pre_shift > 0) {
                                                LirVReg cp = ++f->nvregs;
                                                xp = ++f->nvregs;
                                                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cp, .imm = mu.pre_shift, .file_id = in.file_id, .line = in.line }));
                                                vec_push(arena, &out, ((LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = xp, .a = in.a, .b = cp, .file_id = in.file_id, .line = in.line }));
                                            }
                                            vec_push(arena, &out, ((LirInst){ .op = LI_UMULH, .ty = LT_I64, .dst = mh, .a = xp, .b = mv, .file_id = in.file_id, .line = in.line }));
                                            if (mu.add_ind) {
                                                LirVReg d1 = ++f->nvregs, c1 = ++f->nvregs, h1 = ++f->nvregs, s1 = ++f->nvregs;
                                                vec_push(arena, &out, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = d1, .a = xp, .b = mh, .file_id = in.file_id, .line = in.line }));
                                                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c1, .imm = 1, .file_id = in.file_id, .line = in.line }));
                                                vec_push(arena, &out, ((LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = h1, .a = d1, .b = c1, .file_id = in.file_id, .line = in.line }));
                                                if (mu.post_shift > 1) {
                                                    LirVReg cs = ++f->nvregs;
                                                    vec_push(arena, &out, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = s1, .a = h1, .b = mh, .file_id = in.file_id, .line = in.line }));
                                                    vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cs, .imm = (uint64_t)(mu.post_shift - 1u), .file_id = in.file_id, .line = in.line }));
                                                    vec_push(arena, &out, ((LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = qv, .a = s1, .b = cs, .file_id = in.file_id, .line = in.line }));
                                                } else {
                                                    vec_push(arena, &out, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = qv, .a = h1, .b = mh, .file_id = in.file_id, .line = in.line }));
                                                }
                                            } else if (mu.post_shift > 0) {
                                                LirVReg cs = ++f->nvregs;
                                                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cs, .imm = mu.post_shift, .file_id = in.file_id, .line = in.line }));
                                                vec_push(arena, &out, ((LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = qv, .a = mh, .b = cs, .file_id = in.file_id, .line = in.line }));
                                            } else {
                                                LirVReg c0 = ++f->nvregs;
                                                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c0, .imm = 0, .file_id = in.file_id, .line = in.line }));
                                                vec_push(arena, &out, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = qv, .a = mh, .b = c0, .file_id = in.file_id, .line = in.line }));
                                            }
                                        } else {
                                            vec_push(arena, &out, ((LirInst){ .op = LI_SMULH, .ty = LT_I64, .dst = mh, .a = in.a, .b = mv, .file_id = in.file_id, .line = in.line }));
                                            LirVReg t = mh;
                                            if (ms.add_self) {
                                                t = ++f->nvregs;
                                                vec_push(arena, &out, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = t, .a = mh, .b = in.a, .file_id = in.file_id, .line = in.line }));
                                            }
                                            LirVReg q1 = t;
                                            if (ms.shift > 0) {
                                                LirVReg cs = ++f->nvregs;
                                                q1 = ++f->nvregs;
                                                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cs, .imm = ms.shift, .file_id = in.file_id, .line = in.line }));
                                                vec_push(arena, &out, ((LirInst){ .op = LI_ASHR, .ty = LT_I64, .dst = q1, .a = t, .b = cs, .file_id = in.file_id, .line = in.line }));
                                            }
                                            /* Subtract the sign mask to round toward zero. Magnitude
                                             * computations on this dividend can reuse the same mask. */
                                            LirVReg c63 = ++f->nvregs, sg = ++f->nvregs;
                                            vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c63, .imm = 63, .file_id = in.file_id, .line = in.line }));
                                            vec_push(arena, &out, ((LirInst){ .op = LI_ASHR, .ty = LT_I64, .dst = sg, .a = in.a, .b = c63, .file_id = in.file_id, .line = in.line }));
                                            vec_push(arena, &out, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = qv, .a = q1, .b = sg, .file_id = in.file_id, .line = in.line }));
                                        }
                                        if (is_rem) {
                                            LirVReg cd = ++f->nvregs, qd = ++f->nvregs;
                                            vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cd, .imm = div_c, .file_id = in.file_id, .line = in.line }));
                                            vec_push(arena, &out, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = qd, .a = qv, .b = cd, .file_id = in.file_id, .line = in.line }));
                                            vec_push(arena, &out, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = in.dst, .a = in.a, .b = qd, .file_id = in.file_id, .line = in.line }));
                                        }
                                        changed_bb = true;
                                        any_hoisted = true;
                                        continue;
                                    }
                                }
                                if (in.op == LI_CONST && in.ty == LT_I64 && nhc > 0) {
                                    LirSlotId hs = UINT32_MAX;
                                    for (uint32_t k = 0; k < nhc; k++)
                                        if (hc_vals[k] == in.imm) { hs = hc_slots[k]; break; }
                                    if (hs != UINT32_MAX) {
                                        LirVReg ha = ++f->nvregs;
                                        vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ha, .slot = hs, .file_id = in.file_id, .line = in.line }));
                                        vec_push(arena, &out, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = in.dst, .a = ha, .file_id = in.file_id, .line = in.line }));
                                        changed_bb = true;
                                        any_hoisted = true;
                                        continue;
                                    }
                                }
                                if ((in.op == LI_RODATA_ADDR || in.op == LI_DATA_ADDR) && nha > 0) {
                                    LirSlotId hs = UINT32_MAX;
                                    for (uint32_t k = 0; k < nha; k++)
                                        if (ha_ops[k] == in.op && ha_imms[k] == in.imm) { hs = ha_slots[k]; break; }
                                    if (hs != UINT32_MAX) {
                                        LirVReg ha = ++f->nvregs;
                                        vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ha, .slot = hs, .file_id = in.file_id, .line = in.line }));
                                        vec_push(arena, &out, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = in.dst, .a = ha, .file_id = in.file_id, .line = in.line }));
                                        changed_bb = true;
                                        any_hoisted = true;
                                        continue;
                                    }
                                }
                                vec_push(arena, &out, in);
                            }
                            if (changed_bb) {
                                bb->insts.items = out.items;
                                bb->insts.len = out.len;
                                bb->insts.cap = out.cap;
                            }
                        }
                        if (keep_last)
                            vec_push(arena, &pb->insts, saved_cmp);
                    }
                }
                /* Quick bailout: skip loops containing calls, memcpy/memzero, or SIMD ops.
                 * For LTERM_BR preheaders, only hoist read-only loads whose base_slot was already
                 * dereferenced in `pre` or `bb0` (so hoisting cannot fault on a null pointer). */
                if (f->slots.len + 1 > sl_cap) {
                    sl_cap = f->slots.len + 16;
                    s_wr = arena_alloc(arena, sl_cap * sizeof *s_wr);
                    hdr_deref = arena_alloc(arena, sl_cap * sizeof *hdr_deref);
                }
                memset(s_wr, 0, nslots * sizeof *s_wr);
                memset(hdr_deref, 0, nslots * sizeof *hdr_deref);
                bool *pre_deref = NULL;
                if (pre_is_br) {
                    pre_deref = arena_alloc(arena, (nslots + 1) * sizeof *pre_deref);
                    memset(pre_deref, 0, (nslots + 1) * sizeof *pre_deref);
                    uint32_t chk_b[2] = { 0, pre };
                    uint32_t nchk = (pre == 0) ? 1u : 2u;
                    if (nv + 1 > vb_cap) {
                        vb_cap = nv + 64;
                        vb_slot = arena_alloc(arena, vb_cap * sizeof *vb_slot);
                        vb_off = arena_alloc(arena, vb_cap * sizeof *vb_off);
                    }
                    for (uint32_t ci = 0; ci < nchk; ci++) {
                        memset(vb_slot, 0xff, (nv + 1) * sizeof *vb_slot);
                        const LirBlock *cb = &f->blocks.items[chk_b[ci]];
                        for (uint32_t ii = 0; ii < cb->insts.len; ii++) {
                            const LirInst *in = &cb->insts.items[ii];
                            if (in->dst && in->dst <= nv) { vb_slot[in->dst] = UINT32_MAX; vb_off[in->dst] = 0; }
                            if (in->op == LI_LOAD && in->dst && in->a && in->a <= nv) {
                                uint32_t ds = v_def_slot[in->a];
                                if (ds != UINT32_MAX && ds < nslots && slot_ok[ds] && in->ty == LT_PTR) {
                                    vb_slot[in->dst] = ds; vb_off[in->dst] = 0;
                                } else if (vb_slot[in->a] != UINT32_MAX) {
                                    pre_deref[vb_slot[in->a]] = true;
                                }
                            } else if (in->op == LI_ADD && in->dst && in->a && in->b && in->a <= nv && in->b <= nv &&
                                       vb_slot[in->a] != UINT32_MAX && v_known_c[in->b]) {
                                vb_slot[in->dst] = vb_slot[in->a];
                                vb_off[in->dst] = vb_off[in->a] + v_known_v[in->b];
                            }
                        }
                    }
                }
                if (stats) stats->licm_loops_seen++;
                bool loop_bad = false;
                bool has_ro_call = false;
                for (uint32_t bi = 0; bi < nb && !loop_bad; bi++) {
                    if (!in_loop[bi]) continue;
                    const LirBlock *bb = &f->blocks.items[bi];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_CALL && ((in->cond & LCF_READONLY) ||
                                                  (in->callee && strcmp(in->callee, "bhop_buf_resize") == 0))) {
                            has_ro_call = true;
                            continue;
                        }
                        if (in->op == LI_CALL && (in->cond & LCF_RO_SRET)) {
                            uint32_t sret_s = lir_call_ro_sret_slot(f, in, v_def_slot, nv, nslots);
                            if (sret_s == UINT32_MAX) { loop_bad = true; break; }
                            s_wr[sret_s] = true;
                            has_ro_call = true;
                            continue;
                        }
                        if (in->op == LI_CALL && (in->cond & LCF_ARG_SHALLOW)) {
                            uint32_t sh_s[8];
                            uint32_t n_sh = 0;
                            if (lir_call_shallow_local_slots(f, in, v_def_slot, nv, nslots,
                                                             first_temp_slot, sh_s, &n_sh, 8)) {
                                for (uint32_t k = 0; k < n_sh; k++) s_wr[sh_s[k]] = true;
                                has_ro_call = true;
                                continue;
                            }
                        }
                        if (lir_inst_may_write_unknown_mem(in)) {
                            loop_bad = true; break;
                        }
                        if (in->op == LI_STORE && in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX)
                            s_wr[v_def_slot[in->a]] = true;
                    }
                }
                if (loop_bad) {
                    if (stats) stats->licm_skipped_call++;
                    continue;
                }

                /* 3b-ii. Hoist loop-invariant 2D-row / indexed base addresses
                 * `slot_addr(arr, 0) + (load(inv_idx_slot) + C_off) * C` into `pre` as `LT_PTR` slots!
                 * Eliminates invariant `madd` row-address recomputation inside nested array loops
                 * (e.g. `dist[i][j]`, `dist[k][j]` in floyd-warshall; `dp[i][k]`, `dim[i]`, `dim[j+1]` in matrix-chain). */
                if (p4e_iter == 0) {
                    typedef struct RowHoist {
                        uint32_t arr_s;
                        uint32_t idx_s;
                        uint64_t idx_add;
                        uint64_t stride;
                        LirSlotId ptr_slot;
                    } RowHoist;
                    RowHoist rhs[4];
                    uint32_t nrh = 0;
                    uint32_t nv_r = f->nvregs;
                    uint32_t *r_sa = arena_alloc(arena, (nv_r + 1) * sizeof *r_sa);
                    uint32_t *r_ld = arena_alloc(arena, (nv_r + 1) * sizeof *r_ld);
                    uint64_t *r_la = arena_alloc(arena, (nv_r + 1) * sizeof *r_la);
                    uint32_t *r_ms = arena_alloc(arena, (nv_r + 1) * sizeof *r_ms);
                    uint64_t *r_ma = arena_alloc(arena, (nv_r + 1) * sizeof *r_ma);
                    uint64_t *r_mc = arena_alloc(arena, (nv_r + 1) * sizeof *r_mc);
                    bool *r_ic = arena_alloc(arena, (nv_r + 1) * sizeof *r_ic);
                    uint64_t *r_iv = arena_alloc(arena, (nv_r + 1) * sizeof *r_iv);
                    for (uint32_t v = 0; v <= nv_r; v++) {
                        r_sa[v] = UINT32_MAX; r_ld[v] = UINT32_MAX; r_la[v] = 0;
                        r_ms[v] = UINT32_MAX; r_ma[v] = 0; r_mc[v] = 0; r_ic[v] = false; r_iv[v] = 0;
                    }
                    typedef struct BndHoist {
                        uint32_t idx_s;
                        uint64_t idx_add;
                        uint64_t lim;
                        uint32_t file_id;
                        uint32_t line;
                    } BndHoist;
                    BndHoist bhs[8];
                    uint32_t nbhs = 0;
                    bool hdr_saw_ext_store = false;
                    for (uint32_t bi = 0; bi < nb; bi++) {
                        if (!in_loop[bi]) continue;
                        const LirBlock *bb = &f->blocks.items[bi];
                        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                            const LirInst *in = &bb->insts.items[ii];
                            if (bi == h && in->op == LI_STORE &&
                                !(in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX && slot_ok[v_def_slot[in->a]])) {
                                hdr_saw_ext_store = true;
                            }
                            if (bi == h && pre_is_jmp && !has_ro_call && !hdr_saw_ext_store &&
                                in->op == LI_CHECK_BOUNDS &&
                                in->a && in->a <= nv_r && r_ld[in->a] != UINT32_MAX &&
                                in->b && in->b <= nv_r && r_ic[in->b] && nbhs < 8) {
                                bool dup = false;
                                for (uint32_t k = 0; k < nbhs; k++)
                                    if (bhs[k].idx_s == r_ld[in->a] && bhs[k].idx_add == r_la[in->a] &&
                                        bhs[k].lim == r_iv[in->b]) { dup = true; break; }
                                if (!dup)
                                    bhs[nbhs++] = (BndHoist){ r_ld[in->a], r_la[in->a], r_iv[in->b], in->file_id, in->line };
                            }
                            if (!in->dst || in->dst > nv_r) continue;
                            if (in->op == LI_CONST) {
                                r_ic[in->dst] = true; r_iv[in->dst] = in->imm;
                            } else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots) {
                                r_sa[in->dst] = in->slot;
                            } else if (in->op == LI_LOAD && in->ty == LT_I64 &&
                                       in->a && in->a <= nv_r && r_sa[in->a] != UINT32_MAX &&
                                       !s_wr[r_sa[in->a]]) {
                                r_ld[in->dst] = r_sa[in->a]; r_la[in->dst] = 0;
                            } else if (in->op == LI_ADD && in->ty == LT_I64 &&
                                       in->a && in->a <= nv_r && in->b && in->b <= nv_r) {
                                if (r_ld[in->a] != UINT32_MAX && r_ic[in->b]) {
                                    r_ld[in->dst] = r_ld[in->a]; r_la[in->dst] = r_la[in->a] + r_iv[in->b];
                                } else if (r_ld[in->b] != UINT32_MAX && r_ic[in->a]) {
                                    r_ld[in->dst] = r_ld[in->b]; r_la[in->dst] = r_la[in->b] + r_iv[in->a];
                                }
                            } else if (in->op == LI_MUL && in->ty == LT_I64 &&
                                       in->a && in->a <= nv_r && in->b && in->b <= nv_r) {
                                if (r_ld[in->a] != UINT32_MAX && r_ic[in->b] && r_iv[in->b] > 0) {
                                    r_ms[in->dst] = r_ld[in->a]; r_ma[in->dst] = r_la[in->a]; r_mc[in->dst] = r_iv[in->b];
                                } else if (r_ld[in->b] != UINT32_MAX && r_ic[in->a] && r_iv[in->a] > 0) {
                                    r_ms[in->dst] = r_ld[in->b]; r_ma[in->dst] = r_la[in->b]; r_mc[in->dst] = r_iv[in->a];
                                }
                            } else if (in->op == LI_ADD && in->ty == LT_PTR &&
                                       in->a && in->a <= nv_r && in->b && in->b <= nv_r) {
                                uint32_t as = UINT32_MAX, is = UINT32_MAX;
                                uint64_t ia = 0, st = 0;
                                if (r_sa[in->a] != UINT32_MAX && r_ms[in->b] != UINT32_MAX) {
                                    as = r_sa[in->a]; is = r_ms[in->b]; ia = r_ma[in->b]; st = r_mc[in->b];
                                } else if (r_sa[in->b] != UINT32_MAX && r_ms[in->a] != UINT32_MAX) {
                                    as = r_sa[in->b]; is = r_ms[in->a]; ia = r_ma[in->a]; st = r_mc[in->a];
                                }
                                if (as != UINT32_MAX && is != UINT32_MAX && st > 0 && nrh < 4) {
                                    bool dup = false;
                                    for (uint32_t k = 0; k < nrh; k++)
                                        if (rhs[k].arr_s == as && rhs[k].idx_s == is &&
                                            rhs[k].idx_add == ia && rhs[k].stride == st) { dup = true; break; }
                                    if (!dup) rhs[nrh++] = (RowHoist){ as, is, ia, st, UINT32_MAX };
                                }
                            }
                        }
                    }
                    if (nbhs > 0) {
                        LirBlock *pb = &f->blocks.items[pre];
                        for (uint32_t k = 0; k < nbhs; k++) {
                            LirVReg pi = ++f->nvregs, vi = ++f->nvregs;
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pi, .slot = bhs[k].idx_s }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = pi }));
                            if (bhs[k].idx_add > 0) {
                                LirVReg ca = ++f->nvregs, vi2 = ++f->nvregs;
                                vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ca, .imm = bhs[k].idx_add }));
                                vec_push(arena, &pb->insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vi2, .a = vi, .b = ca }));
                                vi = vi2;
                            }
                            LirVReg clim = ++f->nvregs;
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = clim, .imm = bhs[k].lim }));
                            vec_push(arena, &pb->insts, ((LirInst){
                                .op = LI_CHECK_BOUNDS, .ty = LT_VOID, .a = vi, .b = clim,
                                .file_id = bhs[k].file_id, .line = bhs[k].line,
                            }));
                        }
                        LirBlock *hb = &f->blocks.items[h];
                        Vec(LirInst) out = { 0 };
                        for (uint32_t ii = 0; ii < hb->insts.len; ii++) {
                            LirInst in = hb->insts.items[ii];
                            if (in.op == LI_CHECK_BOUNDS &&
                                in.a && in.a <= nv_r && r_ld[in.a] != UINT32_MAX &&
                                in.b && in.b <= nv_r && r_ic[in.b]) {
                                bool matched = false;
                                for (uint32_t k = 0; k < nbhs; k++)
                                    if (bhs[k].idx_s == r_ld[in.a] && bhs[k].idx_add == r_la[in.a] &&
                                        bhs[k].lim == r_iv[in.b]) { matched = true; break; }
                                if (matched) { any_hoisted = true; continue; }
                            }
                            vec_push(arena, &out, in);
                        }
                        hb->insts.items = out.items;
                        hb->insts.len = out.len;
                        hb->insts.cap = out.cap;
                    }
                    if (nrh > 0) {
                        LirBlock *pb = &f->blocks.items[pre];
                        bool keep_last = false;
                        LirInst saved_cmp = { 0 };
                        if (pb->term.kind == LTERM_BR && pb->insts.len > 0 &&
                            pb->insts.items[pb->insts.len - 1].op == LI_ICMP &&
                            pb->insts.items[pb->insts.len - 1].dst == pb->term.val) {
                            saved_cmp = pb->insts.items[--pb->insts.len];
                            keep_last = true;
                        }
                        for (uint32_t k = 0; k < nrh; k++) {
                            LirSlotId ps = f->slots.len;
                            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
                            rhs[k].ptr_slot = ps;
                            LirVReg pi = ++f->nvregs, vi = ++f->nvregs;
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pi, .slot = rhs[k].idx_s }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = pi }));
                            if (rhs[k].idx_add > 0) {
                                LirVReg ca = ++f->nvregs, vi2 = ++f->nvregs;
                                vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ca, .imm = rhs[k].idx_add }));
                                vec_push(arena, &pb->insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vi2, .a = vi, .b = ca }));
                                vi = vi2;
                            }
                            LirVReg vc = ++f->nvregs, vo = ++f->nvregs, pa = ++f->nvregs, vr = ++f->nvregs, prs = ++f->nvregs;
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = rhs[k].stride }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = vo, .a = vi, .b = vc }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = rhs[k].arr_s }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vr, .a = pa, .b = vo }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = prs, .slot = ps }));
                            vec_push(arena, &pb->insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = prs, .b = vr }));
                        }
                        if (keep_last) vec_push(arena, &pb->insts, saved_cmp);
                        for (uint32_t bi = 0; bi < nb; bi++) {
                            if (!in_loop[bi]) continue;
                            LirBlock *bb = &f->blocks.items[bi];
                            bool changed_bb = false;
                            Vec(LirInst) out = { 0 };
                            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                LirInst in = bb->insts.items[ii];
                                if (in.op == LI_ADD && in.ty == LT_PTR &&
                                    in.a && in.a <= nv_r && in.b && in.b <= nv_r) {
                                    uint32_t as = UINT32_MAX, is = UINT32_MAX;
                                    uint64_t ia = 0, st = 0;
                                    if (r_sa[in.a] != UINT32_MAX && r_ms[in.b] != UINT32_MAX) {
                                        as = r_sa[in.a]; is = r_ms[in.b]; ia = r_ma[in.b]; st = r_mc[in.b];
                                    } else if (r_sa[in.b] != UINT32_MAX && r_ms[in.a] != UINT32_MAX) {
                                        as = r_sa[in.b]; is = r_ms[in.a]; ia = r_ma[in.a]; st = r_mc[in.a];
                                    }
                                    LirSlotId ps = UINT32_MAX;
                                    for (uint32_t k = 0; k < nrh; k++)
                                        if (rhs[k].arr_s == as && rhs[k].idx_s == is &&
                                            rhs[k].idx_add == ia && rhs[k].stride == st) {
                                            ps = rhs[k].ptr_slot; break;
                                        }
                                    if (ps != UINT32_MAX) {
                                        LirVReg prs = ++f->nvregs;
                                        vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = prs, .slot = ps, .file_id = in.file_id, .line = in.line }));
                                        vec_push(arena, &out, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = in.dst, .a = prs, .file_id = in.file_id, .line = in.line }));
                                        changed_bb = true;
                                        any_hoisted = true;
                                        continue;
                                    }
                                }
                                vec_push(arena, &out, in);
                            }
                            if (changed_bb) {
                                bb->insts.items = out.items;
                                bb->insts.len = out.len;
                                bb->insts.cap = out.cap;
                            }
                        }
                    }
                }

                /* Classify non-escaping local struct slots and fresh `bhop_buf_resize` buffer slots
                 * so stores to a locally-constructed List (e.g. `out.len += 1; out.ptr[i] = v`)
                 * do not block LICM of incoming parameter fields (`[self + 0]`, `[self + 8]`). */
                bool *licm_loc_ok = arena_alloc(arena, (nslots + 1) * sizeof *licm_loc_ok);
                bool *licm_fresh_buf = arena_alloc(arena, (nslots + 1) * sizeof *licm_fresh_buf);
                for (uint32_t s = 0; s <= nslots; s++) {
                    licm_loc_ok[s] = (s >= first_temp_slot && s < nslots);
                    licm_fresh_buf[s] = (s >= first_temp_slot && s < nslots);
                }
                uint32_t *ls_s = arena_alloc(arena, (nv + 1) * sizeof *ls_s);
                uint32_t *ls_o = arena_alloc(arena, (nv + 1) * sizeof *ls_o);
                bool *ls_is_resize = arena_alloc(arena, (nv + 1) * sizeof *ls_is_resize);
                for (uint32_t v = 0; v <= nv; v++) { ls_s[v] = UINT32_MAX; ls_o[v] = 0; ls_is_resize[v] = false; }
                for (uint32_t bi = 0; bi < nb; bi++) {
                    const LirBlock *bb = &f->blocks.items[bi];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= nv && in->slot < nslots) {
                            ls_s[in->dst] = in->slot; ls_o[in->dst] = (uint32_t)in->imm;
                        } else if (in->op == LI_ADD && in->dst && in->dst <= nv) {
                            uint32_t base_v = 0, off_v = 0;
                            if (in->a && in->a <= nv && ls_s[in->a] != UINT32_MAX) { base_v = in->a; off_v = in->b; }
                            else if (in->b && in->b <= nv && ls_s[in->b] != UINT32_MAX) { base_v = in->b; off_v = in->a; }
                            if (base_v) {
                                ls_s[in->dst] = ls_s[base_v];
                                if (off_v && off_v <= nv && v_known_c[off_v] && ls_o[base_v] != UINT32_MAX) {
                                    ls_o[in->dst] = ls_o[base_v] + (uint32_t)v_known_v[off_v];
                                } else {
                                    ls_o[in->dst] = UINT32_MAX;
                                    licm_fresh_buf[ls_s[base_v]] = false;
                                }
                            }
                        } else if (in->op == LI_CALL && in->dst && in->dst <= nv &&
                                   in->callee && strcmp(in->callee, "bhop_buf_resize") == 0) {
                            ls_is_resize[in->dst] = true;
                        }
                    }
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_STORE && in->b && in->b <= nv && ls_s[in->b] != UINT32_MAX) {
                            licm_loc_ok[ls_s[in->b]] = false;
                            licm_fresh_buf[ls_s[in->b]] = false;
                        }
                        if (in->op == LI_STORE && in->a && in->a <= nv && ls_s[in->a] != UINT32_MAX && ls_o[in->a] == 0) {
                            bool ok_val = (in->b && in->b <= nv &&
                                           ((v_known_c[in->b] && v_known_v[in->b] == 0) || ls_is_resize[in->b]));
                            if (!ok_val) licm_fresh_buf[ls_s[in->a]] = false;
                        }
                        if (in->op == LI_MEMCPY && in->a && in->a <= nv && ls_s[in->a] != UINT32_MAX)
                            licm_fresh_buf[ls_s[in->a]] = false;
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) {
                            bool is_drop = (in->op == LI_CALL && in->callee && strncmp(in->callee, "kdrop_", 6) == 0);
                            for (uint32_t k = 0; k < in->nargs; k++) {
                                LirVReg av = f->call_args.items[in->first_arg + k];
                                if (av && av <= nv && ls_s[av] != UINT32_MAX && !is_drop) {
                                    licm_loc_ok[ls_s[av]] = false;
                                    licm_fresh_buf[ls_s[av]] = false;
                                }
                            }
                        } else if (in->op != LI_SLOT_ADDR && in->op != LI_ADD &&
                                   in->op != LI_LOAD && in->op != LI_STORE &&
                                   in->op != LI_MEMCPY && in->op != LI_MEMZERO) {
                            if (in->a && in->a <= nv && ls_s[in->a] != UINT32_MAX) {
                                licm_loc_ok[ls_s[in->a]] = false;
                                licm_fresh_buf[ls_s[in->a]] = false;
                            }
                            if (in->b && in->b <= nv && ls_s[in->b] != UINT32_MAX) {
                                licm_loc_ok[ls_s[in->b]] = false;
                                licm_fresh_buf[ls_s[in->b]] = false;
                            }
                        }
                    }
                }

                /* Collect candidate `[base_slot + off]` loads and check all stores in the loop. */
                typedef struct LicmCand { uint32_t base_slot; uint64_t off; uint8_t ty; bool in_hdr; bool is_mut; LirSlotId hs; } LicmCand;
                typedef struct LicmStore { uint32_t base_slot; uint64_t off; uint8_t ty; uint32_t sz; } LicmStore;
                LicmCand cands[6];
                uint32_t ncands = 0;
                LicmStore stores[32];
                uint32_t nstores = 0;
                bool unknown_store = false;
                bool has_local_store = false;

                if (nv + 1 > vb_cap) {
                    vb_cap = nv + 64;
                    vb_slot = arena_alloc(arena, vb_cap * sizeof *vb_slot);
                    vb_off = arena_alloc(arena, vb_cap * sizeof *vb_off);
                }
                /* A use may be defined outside the loop. Its base slot is
                 * unknown unless this traversal establishes one. */
                memset(vb_slot, 0xff, (nv + 1) * sizeof *vb_slot);
                bool *vb_fresh = arena_alloc(arena, (nv + 1) * sizeof *vb_fresh);
                memset(vb_fresh, 0, (nv + 1) * sizeof *vb_fresh);
                for (uint32_t bi = 0; bi < nb && !unknown_store; bi++) {
                    if (!in_loop[bi]) continue;
                    const LirBlock *bb = &f->blocks.items[bi];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->dst && in->dst <= nv) { vb_slot[in->dst] = UINT32_MAX; vb_off[in->dst] = 0; vb_fresh[in->dst] = false; }
                        if (in->op == LI_LOAD && in->dst && in->a && in->a <= nv) {
                            uint32_t ds = v_def_slot[in->a];
                            if (in->ty == LT_PTR && ls_s[in->a] != UINT32_MAX && ls_o[in->a] == 0 &&
                                licm_fresh_buf[ls_s[in->a]]) {
                                vb_fresh[in->dst] = true;
                            }
                            if (ds != UINT32_MAX && ds < nslots && slot_ok[ds] && !s_wr[ds] && in->ty == LT_PTR) {
                                vb_slot[in->dst] = ds;
                                vb_off[in->dst] = 0;
                            } else if (vb_slot[in->a] != UINT32_MAX && vb_off[in->a] < 512 &&
                                       (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32 ||
                                        in->ty == LT_I64 || in->ty == LT_PTR)) {
                                uint32_t bs = vb_slot[in->a];
                                uint64_t bo = vb_off[in->a];
                                if (bi == h) hdr_deref[bs] = true;
                                bool found = false;
                                for (uint32_t k = 0; k < ncands; k++) {
                                    if (cands[k].base_slot == bs && cands[k].off == bo && cands[k].ty == in->ty) {
                                        if (bi == h) cands[k].in_hdr = true;
                                        found = true; break;
                                    }
                                }
                                if (!found && ncands < 6) {
                                    cands[ncands++] = (LicmCand){
                                        .base_slot = bs, .off = bo, .ty = in->ty,
                                        .in_hdr = (bi == h), .is_mut = false, .hs = UINT32_MAX,
                                    };
                                }
                            }
                        } else if (in->op == LI_ADD && in->dst && in->a && in->b && in->a <= nv && in->b <= nv) {
                            if (vb_fresh[in->a]) vb_fresh[in->dst] = true;
                            if (vb_slot[in->a] != UINT32_MAX && v_known_c[in->b]) {
                                vb_slot[in->dst] = vb_slot[in->a];
                                vb_off[in->dst] = vb_off[in->a] + v_known_v[in->b];
                            }
                        } else if (in->op == LI_STORE && in->a && in->a <= nv) {
                            uint32_t ds = v_def_slot[in->a];
                            if (ds != UINT32_MAX && ds < nslots && slot_ok[ds]) {
                                /* Disjoint non-escaping local scalar slot. */
                            } else if (ls_s[in->a] != UINT32_MAX && licm_loc_ok[ls_s[in->a]]) {
                                /* Disjoint non-escaping local stack slot/array: its address never escapes
                                 * into any pointer slot, so it cannot alias any scalar pointer base_slot! */
                            } else if (vb_fresh[in->a]) {
                                /* Freshly-allocated bhop_buf_resize heap buffer (cannot alias incoming params). */
                                has_local_store = true;
                            } else if (vb_slot[in->a] != UINT32_MAX && nstores < 32) {
                                stores[nstores++] = (LicmStore){
                                    .base_slot = vb_slot[in->a], .off = vb_off[in->a],
                                    .ty = in->ty, .sz = lir_type_size(in->ty),
                                };
                            } else {
                                unknown_store = true; break;
                            }
                        }
                    }
                }
                if (unknown_store || ncands == 0) {
                    if (unknown_store && stats) stats->licm_skipped_alias++;
                    continue;
                }

                /* Collect dedicated single-pred loop exit blocks for mutable field write-back. */
                uint32_t exits[8];
                uint32_t nexits = 0;
                bool exits_ok = true;
                for (uint32_t bi = 0; bi < nb && exits_ok; bi++) {
                    if (!in_loop[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    uint32_t succs[2]; uint32_t ns = 0;
                    if (t->kind == LTERM_JMP && t->target < nb) succs[ns++] = t->target;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb) succs[ns++] = t->target;
                        if (t->other < nb && t->other != t->target) succs[ns++] = t->other;
                    }
                    for (uint32_t si = 0; si < ns; si++) {
                        uint32_t e = succs[si];
                        if (in_loop[e]) continue;
                        if (f->blocks.items[e].term.kind == LTERM_UNREACHABLE && f->blocks.items[e].insts.len == 0)
                            continue;
                        if (pcnt[e] != 1) { exits_ok = false; break; }
                        bool dup = false;
                        for (uint32_t k = 0; k < nexits; k++) if (exits[k] == e) dup = true;
                        if (!dup) {
                            if (nexits < 8) exits[nexits++] = e;
                            else { exits_ok = false; break; }
                        }
                    }
                }

                /* Filter candidates: read-only invariant loads AND mutable scalar-promoted fields. */
                bool need_split_pre = false;
                if (pre_is_br && f->blocks.items[pre].term.target != f->blocks.items[pre].term.other) {
                    for (uint32_t k = 0; k < ncands; k++) {
                        if (cands[k].in_hdr && !pre_deref[cands[k].base_slot]) {
                            need_split_pre = true; break;
                        }
                    }
                }
                uint32_t dst_pre = pre;
                bool keep_last2 = false;
                LirInst saved_cmp2 = {0};
                if (!need_split_pre) {
                    LirBlock *pb0 = &f->blocks.items[pre];
                    keep_last2 = (pre_is_br && pb0->insts.len > 0 &&
                                  pb0->insts.items[pb0->insts.len - 1].dst == pb0->term.val);
                    if (keep_last2) saved_cmp2 = pb0->insts.items[--pb0->insts.len];
                }
                bool split_created = false;
                uint32_t nkeep = 0, nmut = 0;
                for (uint32_t k = 0; k < ncands && nkeep < 4; k++) {
                    LicmCand c = cands[k];
                    if (has_local_store && c.base_slot >= first_temp_slot)
                        continue;
                    if (!c.in_hdr && !(c.base_slot < first_temp_slot && hdr_deref[c.base_slot]))
                        continue;
                    if (pre_is_br && !pre_deref[c.base_slot] && !need_split_pre)
                        continue;
                    uint32_t csz = lir_type_size(c.ty);
                    bool safe_ro = true;
                    bool safe_mut = pre_is_jmp && !has_ro_call && exits_ok && (nexits > 0) && (nmut < 2);
                    bool has_exact_store = false;
                    for (uint32_t si = 0; si < nstores; si++) {
                        if (stores[si].base_slot != c.base_slot) {
                            safe_ro = false;
                            safe_mut = false;
                            break;
                        }
                        bool disj = (c.off + csz <= stores[si].off || stores[si].off + stores[si].sz <= c.off);
                        if (!disj) {
                            safe_ro = false;
                            if (stores[si].off == c.off && stores[si].ty == c.ty)
                                has_exact_store = true;
                            else
                                safe_mut = false;
                        }
                    }
                    if (!safe_ro && !(safe_mut && has_exact_store)) continue;
                    if (!safe_ro) {
                        /* Ensure no overlapping load with a different offset/type exists in cands. */
                        bool ld_ok = true;
                        for (uint32_t k2 = 0; k2 < ncands; k2++) {
                            if (k2 == k || cands[k2].base_slot != c.base_slot) continue;
                            uint32_t sz2 = lir_type_size(cands[k2].ty);
                            if (!(c.off + csz <= cands[k2].off || cands[k2].off + sz2 <= c.off)) {
                                ld_ok = false; break;
                            }
                        }
                        if (!ld_ok) continue;
                        c.is_mut = true;
                        nmut++;
                    }
                    if (need_split_pre && !split_created) {
                        uint32_t pre_new = f->blocks.len;
                        LirBlock nbk = { 0 };
                        nbk.term = (LirTerm){ .kind = LTERM_JMP, .target = h };
                        vec_push(arena, &f->blocks, nbk);
                        if (f->blocks.items[pre].term.target == h) f->blocks.items[pre].term.target = pre_new;
                        else if (f->blocks.items[pre].term.other == h) f->blocks.items[pre].term.other = pre_new;
                        dst_pre = pre_new;
                        split_created = true;
                    }
                    LirBlock *pb = &f->blocks.items[dst_pre];
                    /* Allocate fresh scalar slot and hoist initial load+store into preheader `dst_pre`. */
                    LirSlotId hs = f->slots.len;
                    vec_push(arena, &f->slots, ((LirSlot){ .size = csz, .align = csz, .offset = 0 }));
                    c.hs = hs;
                    LirVReg va = ++f->nvregs;
                    vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = va, .slot = c.base_slot }));
                    LirVReg vp = ++f->nvregs;
                    vec_push(arena, &pb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vp, .a = va }));
                    LirVReg vfp = vp;
                    if (c.off != 0) {
                        LirVReg vc = ++f->nvregs;
                        vec_push(arena, &pb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = c.off }));
                        vfp = ++f->nvregs;
                        vec_push(arena, &pb->insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vfp, .a = vp, .b = vc }));
                    }
                    LirVReg vv = ++f->nvregs;
                    vec_push(arena, &pb->insts, ((LirInst){ .op = LI_LOAD, .ty = c.ty, .dst = vv, .a = vfp }));
                    LirVReg vha = ++f->nvregs;
                    vec_push(arena, &pb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vha, .slot = hs }));
                    vec_push(arena, &pb->insts, ((LirInst){ .op = LI_STORE, .ty = c.ty, .a = vha, .b = vv }));
                    cands[nkeep++] = c;
                }
                if (keep_last2)
                    vec_push(arena, &f->blocks.items[pre].insts, saved_cmp2);
                if (nkeep == 0) continue;
                if (stats) stats->licm_hoisted += nkeep;
                any_hoisted = true;

                /* Rewrite matching loads (and stores for promoted mutable fields) inside the loop. */
                memset(vb_slot, 0xff, (nv + 1) * sizeof *vb_slot);
                for (uint32_t bi = 0; bi < nb; bi++) {
                    if (!in_loop[bi]) continue;
                    LirBlock *bb = &f->blocks.items[bi];
                    Vec(LirInst) out = {0};
                    bool changed_bb = false;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        LirInst in = bb->insts.items[ii];
                        if (in.dst && in.dst <= nv) { vb_slot[in.dst] = UINT32_MAX; vb_off[in.dst] = 0; }
                        if (in.op == LI_LOAD && in.dst && in.a && in.a <= nv) {
                            uint32_t ds = v_def_slot[in.a];
                            if (ds != UINT32_MAX && ds < nslots && slot_ok[ds] && !s_wr[ds] && in.ty == LT_PTR) {
                                vb_slot[in.dst] = ds;
                                vb_off[in.dst] = 0;
                            } else if (vb_slot[in.a] != UINT32_MAX) {
                                for (uint32_t k = 0; k < nkeep; k++) {
                                    if (cands[k].base_slot == vb_slot[in.a] && cands[k].off == vb_off[in.a] &&
                                        cands[k].ty == in.ty) {
                                        LirVReg ha = ++f->nvregs;
                                        vec_push(arena, &out, ((LirInst){
                                            .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ha, .slot = cands[k].hs,
                                            .file_id = in.file_id, .line = in.line,
                                        }));
                                        in.a = ha;
                                        changed_bb = true;
                                        break;
                                    }
                                }
                            }
                        } else if (in.op == LI_STORE && in.a && in.a <= nv && vb_slot[in.a] != UINT32_MAX) {
                            for (uint32_t k = 0; k < nkeep; k++) {
                                if (cands[k].is_mut && cands[k].base_slot == vb_slot[in.a] &&
                                    cands[k].off == vb_off[in.a] && cands[k].ty == in.ty) {
                                    LirVReg ha = ++f->nvregs;
                                    vec_push(arena, &out, ((LirInst){
                                        .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ha, .slot = cands[k].hs,
                                        .file_id = in.file_id, .line = in.line,
                                    }));
                                    in.a = ha;
                                    changed_bb = true;
                                    break;
                                }
                            }
                        } else if (in.op == LI_ADD && in.dst && in.a && in.b && in.a <= nv && in.b <= nv &&
                                   vb_slot[in.a] != UINT32_MAX && v_known_c[in.b]) {
                            vb_slot[in.dst] = vb_slot[in.a];
                            vb_off[in.dst] = vb_off[in.a] + v_known_v[in.b];
                        }
                        vec_push(arena, &out, in);
                    }
                    if (changed_bb) {
                        bb->insts.items = out.items;
                        bb->insts.len = out.len;
                        bb->insts.cap = out.cap;
                    }
                }

                /* Sink write-back stores for promoted mutable fields to the start of every exit block. */
                if (nmut > 0) {
                    for (uint32_t ei = 0; ei < nexits; ei++) {
                        LirBlock *eb = &f->blocks.items[exits[ei]];
                        Vec(LirInst) out = {0};
                        for (uint32_t k = 0; k < nkeep; k++) {
                            if (!cands[k].is_mut) continue;
                            LirVReg va = ++f->nvregs;
                            vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = va, .slot = cands[k].base_slot }));
                            LirVReg vp = ++f->nvregs;
                            vec_push(arena, &out, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vp, .a = va }));
                            LirVReg vfp = vp;
                            if (cands[k].off != 0) {
                                LirVReg vc = ++f->nvregs;
                                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = cands[k].off }));
                                vfp = ++f->nvregs;
                                vec_push(arena, &out, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vfp, .a = vp, .b = vc }));
                            }
                            LirVReg vha = ++f->nvregs;
                            vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vha, .slot = cands[k].hs }));
                            LirVReg vv = ++f->nvregs;
                            vec_push(arena, &out, ((LirInst){ .op = LI_LOAD, .ty = cands[k].ty, .dst = vv, .a = vha }));
                            vec_push(arena, &out, ((LirInst){ .op = LI_STORE, .ty = cands[k].ty, .a = vfp, .b = vv }));
                        }
                        for (uint32_t ii = 0; ii < eb->insts.len; ii++)
                            vec_push(arena, &out, eb->insts.items[ii]);
                        eb->insts.items = out.items;
                        eb->insts.len = out.len;
                        eb->insts.cap = out.cap;
                    }
                }
            }

            if (any_hoisted) {
                any_licm_hoisted = true;
                uint32_t old_ns = nslots;
                nslots = f->slots.len;
                nv = f->nvregs;
                bool *new_ok = arena_alloc(arena, (nslots + 1) * sizeof *new_ok);
                memcpy(new_ok, slot_ok, old_ns * sizeof *new_ok);
                for (uint32_t s = old_ns; s < nslots; s++) new_ok[s] = true;
                slot_ok = new_ok;
                v_def_slot = arena_alloc(arena, (nv + 1) * sizeof *v_def_slot);
                for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;
                v_known_c = arena_alloc(arena, (nv + 1) * sizeof *v_known_c);
                v_known_v = arena_alloc(arena, (nv + 1) * sizeof *v_known_v);
                memset(v_known_c, 0, (nv + 1) * sizeof *v_known_c);
                for (uint32_t ri = 0; ri < nrpo; ri++) {
                    const LirBlock *bb = &f->blocks.items[rpo[ri]];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots)
                            v_def_slot[in->dst] = in->slot;
                        else if (in->op == LI_CONST) {
                            v_known_c[in->dst] = true; v_known_v[in->dst] = in->imm;
                        }
                    }
                }
            }
        }

        /* 3c. Dominator-based sinking of bb0 zero-inits (e.g. drop flags) into the lowest
         * common dominator of their uses, avoiding prologue zero-init traffic on untaken arms! */
        if (p4e_iter == 0 && f->blocks.items[0].insts.len > 0) {
            LirBlock *b0 = &f->blocks.items[0];
            bool *used_in_b0_other = arena_alloc(arena, (nslots + 1) * sizeof *used_in_b0_other);
            int32_t *slot_lca = arena_alloc(arena, (nslots + 1) * sizeof *slot_lca);
            uint32_t *b0_zidx = arena_alloc(arena, (nslots + 1) * sizeof *b0_zidx);
            memset(used_in_b0_other, 0, (nslots + 1) * sizeof *used_in_b0_other);
            for (uint32_t s = 0; s <= nslots; s++) { slot_lca[s] = -1; b0_zidx[s] = UINT32_MAX; }

            /* Identify candidate `LI_STORE(LT_I8, &s, 0)` in bb0 for non-param slot_ok slots. */
            for (uint32_t ii = 0; ii < b0->insts.len; ii++) {
                const LirInst *in = &b0->insts.items[ii];
                if (in->op == LI_STORE && in->ty == LT_I8 && in->a && in->a <= nv &&
                    in->b && in->b <= nv && v_known_c[in->b] && v_known_v[in->b] == 0) {
                    uint32_t s = v_def_slot[in->a];
                    if (s != UINT32_MAX && s >= first_temp_slot && s < nslots && slot_ok[s]) {
                        if (b0_zidx[s] == UINT32_MAX) b0_zidx[s] = ii;
                        else used_in_b0_other[s] = true;
                        continue;
                    }
                }
                if (in->op == LI_SLOT_ADDR) continue;
                if (in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX)
                    used_in_b0_other[v_def_slot[in->a]] = true;
                if (in->b && in->b <= nv && v_def_slot[in->b] != UINT32_MAX)
                    used_in_b0_other[v_def_slot[in->b]] = true;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= nv && v_def_slot[av] != UINT32_MAX)
                            used_in_b0_other[v_def_slot[av]] = true;
                    }
                }
            }
            if (b0->term.val && b0->term.val <= nv && v_def_slot[b0->term.val] != UINT32_MAX)
                used_in_b0_other[v_def_slot[b0->term.val]] = true;

            /* Compute LCA in dominator tree across all blocks bi > 0 referencing each candidate slot. */
            for (uint32_t ri = 1; ri < nrpo; ri++) {
                uint32_t bi = rpo[ri];
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR && in->slot < nslots &&
                        b0_zidx[in->slot] != UINT32_MAX && !used_in_b0_other[in->slot]) {
                        uint32_t s = in->slot;
                        if (slot_lca[s] < 0) {
                            slot_lca[s] = (int32_t)bi;
                        } else {
                            int32_t f1 = slot_lca[s], f2 = (int32_t)bi;
                            while (f1 != f2) {
                                while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                                while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                            }
                            slot_lca[s] = f1;
                        }
                    }
                }
            }

            /* Mark all blocks inside any natural loop so we NEVER sink a bb0 init into a loop! */
            bool *in_any_loop = arena_alloc(arena, nb * sizeof *in_any_loop);
            uint32_t *lq2 = arena_alloc(arena, nb * sizeof *lq2);
            memset(in_any_loop, 0, nb * sizeof *in_any_loop);
            for (uint32_t ri = 0; ri < nrpo; ri++) {
                uint32_t h = rpo[ri];
                for (uint32_t pi = poff[h]; pi < poff[h + 1]; pi++) {
                    uint32_t p = preds[pi];
                    bool h_dom_p = false;
                    uint32_t cur = p;
                    while (true) {
                        if (cur == h) { h_dom_p = true; break; }
                        if (cur == 0 || idom[cur] < 0 || (uint32_t)idom[cur] == cur) break;
                        cur = (uint32_t)idom[cur];
                    }
                    if (!h_dom_p) continue;
                    in_any_loop[h] = true;
                    if (p != h && !in_any_loop[p]) {
                        in_any_loop[p] = true;
                        uint32_t lt = 0;
                        lq2[lt++] = p;
                        while (lt > 0) {
                            uint32_t x = lq2[--lt];
                            for (uint32_t qi = poff[x]; qi < poff[x + 1]; qi++) {
                                uint32_t pr = preds[qi];
                                if (!in_any_loop[pr]) { in_any_loop[pr] = true; lq2[lt++] = pr; }
                            }
                        }
                    }
                }
            }

            /* Lift any LCA inside a loop upward to its idom so we only sink to loop-depth 0. */
            bool any_sunk = false;
            bool *b0_del = NULL;
            for (uint32_t s = first_temp_slot; s < nslots; s++) {
                if (b0_zidx[s] == UINT32_MAX || used_in_b0_other[s] || slot_lca[s] <= 0) continue;
                int32_t dst_b = slot_lca[s];
                while (dst_b > 0 && in_any_loop[dst_b])
                    dst_b = idom[dst_b];
                if (dst_b <= 0) continue;
                if (!b0_del) {
                    b0_del = arena_alloc(arena, b0->insts.len * sizeof *b0_del);
                    memset(b0_del, 0, b0->insts.len * sizeof *b0_del);
                }
                b0_del[b0_zidx[s]] = true;
                /* Prepend `LI_SLOT_ADDR(s); LI_CONST(0); LI_STORE(LT_I8, &s, 0)` to dst_b! */
                LirBlock *db = &f->blocks.items[dst_b];
                Vec(LirInst) out = {0};
                LirVReg sa = ++f->nvregs;
                LirVReg zc = ++f->nvregs;
                vec_push(arena, &out, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa, .slot = s }));
                vec_push(arena, &out, ((LirInst){ .op = LI_CONST, .ty = LT_I8, .dst = zc, .imm = 0 }));
                vec_push(arena, &out, ((LirInst){ .op = LI_STORE, .ty = LT_I8, .a = sa, .b = zc }));
                for (uint32_t ii = 0; ii < db->insts.len; ii++)
                    vec_push(arena, &out, db->insts.items[ii]);
                db->insts.items = out.items;
                db->insts.len = out.len;
                db->insts.cap = out.cap;
                any_sunk = true;
            }
            if (any_sunk) {
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < b0->insts.len; ii++) {
                    if (!b0_del[ii]) b0->insts.items[out_n++] = b0->insts.items[ii];
                }
                b0->insts.len = out_n;
                nv = f->nvregs;
                v_def_slot = arena_alloc(arena, (nv + 1) * sizeof *v_def_slot);
                for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;
                v_known_c = arena_alloc(arena, (nv + 1) * sizeof *v_known_c);
                v_known_v = arena_alloc(arena, (nv + 1) * sizeof *v_known_v);
                memset(v_known_c, 0, (nv + 1) * sizeof *v_known_c);
                for (uint32_t ri = 0; ri < nrpo; ri++) {
                    const LirBlock *bb = &f->blocks.items[rpo[ri]];
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots)
                            v_def_slot[in->dst] = in->slot;
                        else if (in->op == LI_CONST) {
                            v_known_c[in->dst] = true; v_known_v[in->dst] = in->imm;
                        }
                    }
                }
            }
        }

        /* Build dominator-tree children lists. */
        uint32_t *dcnt = arena_alloc(arena, (nb + 1) * sizeof *dcnt);
        memset(dcnt, 0, (nb + 1) * sizeof *dcnt);
        for (uint32_t ri = 1; ri < nrpo; ri++) {
            uint32_t b = rpo[ri];
            if (idom[b] >= 0) dcnt[idom[b]]++;
        }
        uint32_t *doff = arena_alloc(arena, (nb + 1) * sizeof *doff);
        doff[0] = 0;
        for (uint32_t i = 0; i < nb; i++) doff[i + 1] = doff[i] + dcnt[i];
        uint32_t *dchild = arena_alloc(arena, (doff[nb] + 1) * sizeof *dchild);
        uint32_t *dcur = arena_alloc(arena, nb * sizeof *dcur);
        memcpy(dcur, doff, nb * sizeof *dcur);
        for (uint32_t ri = 1; ri < nrpo; ri++) {
            uint32_t b = rpo[ri];
            if (idom[b] >= 0) dchild[dcur[idom[b]]++] = b;
        }

        /* 4. Identify immutable (single-write / unmodified param) scalar slots. */
        uint32_t *scnt = arena_alloc(arena, (nslots + 1) * sizeof *scnt);
        bool *is_immut = arena_alloc(arena, (nslots + 1) * sizeof *is_immut);
        memset(scnt, 0, (nslots + 1) * sizeof *scnt);
        for (uint32_t ri = 0; ri < nrpo; ri++) {
            const LirBlock *bb = &f->blocks.items[rpo[ri]];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX)
                    scnt[v_def_slot[in->a]]++;
            }
        }
        for (uint32_t s = 0; s < nslots; s++) {
            if (!slot_ok[s]) is_immut[s] = false;
            else if (s < first_temp_slot) is_immut[s] = (s > 0 && scnt[s] == 0);
            else is_immut[s] = (scnt[s] <= 1);
        }

        /* 4b. Identify global upper bounds `slot_ub[s]` for canonical `for (s in lo..=C)`
         * induction slots (scnt[s] == 2: init `s = init_c <= C`, and `s = s + 1` in a block
         * whose sole predecessor branches `br (s == C) ? exit : inc` or `br (s != C) ? inc : exit`),
         * and `slot_lt_lim[s] = lim_s` for canonical `for (s in init_s..lim_s)` induction slots! */
        uint64_t *slot_ub = arena_alloc(arena, (nslots + 1) * sizeof *slot_ub);
        uint32_t *slot_lt_lim = arena_alloc(arena, (nslots + 1) * sizeof *slot_lt_lim);
        for (uint32_t s = 0; s <= nslots; s++) { slot_ub[s] = UINT64_MAX; slot_lt_lim[s] = UINT32_MAX; }
        {
            uint32_t *s_init_ok = arena_alloc(arena, (nslots + 1) * sizeof *s_init_ok);
            uint64_t *s_init_v = arena_alloc(arena, (nslots + 1) * sizeof *s_init_v);
            uint32_t *s_init_bb = arena_alloc(arena, (nslots + 1) * sizeof *s_init_bb);
            uint32_t *s_init_sl = arena_alloc(arena, (nslots + 1) * sizeof *s_init_sl);
            uint32_t *s_inc_bb = arena_alloc(arena, (nslots + 1) * sizeof *s_inc_bb);
            for (uint32_t s = 0; s <= nslots; s++) {
                s_init_ok[s] = 0; s_init_v[s] = 0;
                s_init_bb[s] = UINT32_MAX; s_init_sl[s] = UINT32_MAX; s_inc_bb[s] = UINT32_MAX;
            }
            for (uint32_t ri = 0; ri < nrpo; ri++) {
                uint32_t bi = rpo[ri];
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op != LI_STORE || in->ty != LT_I64 || !in->a || in->a > nv) continue;
                    uint32_t ds = v_def_slot[in->a];
                    if (ds == UINT32_MAX || ds >= nslots || !slot_ok[ds] || scnt[ds] != 2) continue;
                    if (!in->b || in->b > nv) continue;
                    if (v_known_c[in->b]) {
                        s_init_ok[ds]++;
                        s_init_v[ds] = v_known_v[in->b];
                    } else {
                        /* Check if `in->b` is `load(ds) + 1` OR `load(init_sl)` in `bb`. */
                        for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                            const LirInst *kn = &bb->insts.items[k];
                            if (kn->dst != in->b) continue;
                            if (kn->op == LI_LOAD && kn->ty == LT_I64 && kn->a && kn->a <= nv &&
                                v_def_slot[kn->a] != UINT32_MAX && v_def_slot[kn->a] < nslots &&
                                v_def_slot[kn->a] != ds) {
                                s_init_bb[ds] = bi;
                                s_init_sl[ds] = v_def_slot[kn->a];
                            } else if ((kn->op == LI_ADD || kn->op == LI_ADD_OVF) && kn->ty == LT_I64 &&
                                kn->a && kn->a <= nv && kn->b && kn->b <= nv) {
                                LirVReg lv = 0;
                                if (v_known_c[kn->b] && v_known_v[kn->b] == 1) lv = kn->a;
                                else if (v_known_c[kn->a] && v_known_v[kn->a] == 1) lv = kn->b;
                                if (lv) {
                                    for (int32_t m = k - 1; m >= 0; m--) {
                                        const LirInst *mn = &bb->insts.items[m];
                                        if (mn->dst == lv) {
                                            if (mn->op == LI_LOAD && mn->a && mn->a <= nv &&
                                                v_def_slot[mn->a] == ds)
                                                s_inc_bb[ds] = bi;
                                            break;
                                        }
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }
            for (uint32_t s = first_temp_slot; s < nslots; s++) {
                if (scnt[s] != 2 || s_inc_bb[s] == UINT32_MAX) continue;
                uint32_t ib = s_inc_bb[s];
                if (pcnt[ib] != 1) continue;
                uint32_t pb = preds[poff[ib]];
                const LirBlock *pbb = &f->blocks.items[pb];
                if (pbb->term.kind != LTERM_BR || !pbb->term.val || pbb->insts.len == 0) continue;
                const LirInst *ci = &pbb->insts.items[pbb->insts.len - 1];
                if (ci->op != LI_ICMP || ci->dst != pbb->term.val || ci->src_ty != LT_I64) continue;
                bool is_eq_exit = (ci->cond == LC_EQ && pbb->term.other == ib);
                bool is_ne_inc = (ci->cond == LC_NE && pbb->term.target == ib);
                if (!is_eq_exit && !is_ne_inc) continue;
                if (s_init_ok[s] == 1) {
                    LirVReg sv = 0;
                    uint64_t lim = 0;
                    bool got_c = false;
                    if (ci->b && ci->b <= nv && v_known_c[ci->b]) { sv = ci->a; lim = v_known_v[ci->b]; got_c = true; }
                    else if (ci->a && ci->a <= nv && v_known_c[ci->a]) { sv = ci->b; lim = v_known_v[ci->a]; got_c = true; }
                    if (!got_c || !sv || s_init_v[s] > lim) continue;
                    bool sv_is_s = false;
                    for (int32_t k = (int32_t)pbb->insts.len - 2; k >= 0; k--) {
                        const LirInst *kn = &pbb->insts.items[k];
                        if (kn->op == LI_STORE && kn->a && kn->a <= nv && v_def_slot[kn->a] == s) break;
                        if (kn->dst == sv) {
                            if (kn->op == LI_LOAD && kn->a && kn->a <= nv && v_def_slot[kn->a] == s)
                                sv_is_s = true;
                            break;
                        }
                    }
                    if (sv_is_s) slot_ub[s] = lim;
                } else if (s_init_bb[s] != UINT32_MAX && s_init_sl[s] != UINT32_MAX) {
                    /* Match `for (s in init_sl..lim_sl)`: `pbb` compares `load(s) == load(end_sl)`,
                     * `init_bb` stores `end_sl = load(lim_sl) - 1`, and `init_bb`'s sole pred guards `init_sl < lim_sl`. */
                    uint32_t sa = UINT32_MAX, sb = UINT32_MAX;
                    for (int32_t k = (int32_t)pbb->insts.len - 2; k >= 0; k--) {
                        const LirInst *kn = &pbb->insts.items[k];
                        if (kn->op == LI_LOAD && kn->a && kn->a <= nv && v_def_slot[kn->a] != UINT32_MAX) {
                            if (kn->dst == ci->a && sa == UINT32_MAX) sa = v_def_slot[kn->a];
                            if (kn->dst == ci->b && sb == UINT32_MAX) sb = v_def_slot[kn->a];
                        }
                    }
                    uint32_t end_sl = (sa == s) ? sb : (sb == s ? sa : UINT32_MAX);
                    uint32_t init_b = s_init_bb[s];
                    if (end_sl == UINT32_MAX || end_sl >= nslots || !is_immut[end_sl] || pcnt[init_b] != 1) continue;
                    /* Find `end_sl = load(lim_sl) - 1` in `init_b`. */
                    const LirBlock *ibb = &f->blocks.items[init_b];
                    uint32_t lim_sl = UINT32_MAX;
                    for (uint32_t ii = 0; ii < ibb->insts.len; ii++) {
                        const LirInst *in = &ibb->insts.items[ii];
                        if (in->op == LI_STORE && in->ty == LT_I64 && in->a && in->a <= nv &&
                            v_def_slot[in->a] == end_sl && in->b && in->b <= nv) {
                            for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                const LirInst *kn = &ibb->insts.items[k];
                                if (kn->dst != in->b) continue;
                                if ((kn->op == LI_SUB || kn->op == LI_SUB_OVF) && kn->ty == LT_I64 &&
                                    kn->b && kn->b <= nv && v_known_c[kn->b] && v_known_v[kn->b] == 1 &&
                                    kn->a && kn->a <= nv) {
                                    for (int32_t m = k - 1; m >= 0; m--) {
                                        const LirInst *mn = &ibb->insts.items[m];
                                        if (mn->dst == kn->a) {
                                            if (mn->op == LI_LOAD && mn->a && mn->a <= nv &&
                                                v_def_slot[mn->a] != UINT32_MAX && v_def_slot[mn->a] < nslots)
                                                lim_sl = v_def_slot[mn->a];
                                            break;
                                        }
                                    }
                                }
                                break;
                            }
                            break;
                        }
                    }
                    if (lim_sl == UINT32_MAX) continue;
                    /* Verify guard block `gb = preds[poff[init_b]]` checks `init_sl < lim_sl` before entering `init_b`. */
                    uint32_t gb = preds[poff[init_b]];
                    const LirBlock *gbb = &f->blocks.items[gb];
                    if (gbb->term.kind != LTERM_BR || !gbb->term.val || gbb->insts.len == 0) continue;
                    const LirInst *gi = &gbb->insts.items[gbb->insts.len - 1];
                    if (gi->op != LI_ICMP || gi->dst != gbb->term.val || gi->src_ty != LT_I64) continue;
                    uint32_t ga = UINT32_MAX, gbs = UINT32_MAX;
                    for (int32_t k = (int32_t)gbb->insts.len - 2; k >= 0; k--) {
                        const LirInst *kn = &gbb->insts.items[k];
                        if (kn->op == LI_LOAD && kn->a && kn->a <= nv && v_def_slot[kn->a] != UINT32_MAX) {
                            if (kn->dst == gi->a && ga == UINT32_MAX) ga = v_def_slot[kn->a];
                            if (kn->dst == gi->b && gbs == UINT32_MAX) gbs = v_def_slot[kn->a];
                        } else if (kn->op == LI_STORE && kn->a && kn->a <= nv && v_def_slot[kn->a] != UINT32_MAX) {
                            if (kn->b == gi->a && ga == UINT32_MAX) ga = v_def_slot[kn->a];
                            if (kn->b == gi->b && gbs == UINT32_MAX) gbs = v_def_slot[kn->a];
                        }
                    }
                    bool ok_guard = (ga == s_init_sl[s] && gbs == lim_sl &&
                                     ((gi->cond == LC_ULT && gbb->term.target == init_b) ||
                                      (gi->cond == LC_UGE && gbb->term.other == init_b))) ||
                                    (ga == lim_sl && gbs == s_init_sl[s] &&
                                     ((gi->cond == LC_UGT && gbb->term.target == init_b) ||
                                      (gi->cond == LC_ULE && gbb->term.other == init_b)));
                    if (ok_guard) slot_lt_lim[s] = lim_sl;
                }
            }
        }

        /* 5. Iterative dominator-tree DFS with scoped ProveFact + DomLoad (GVN) tables. */
        enum { MAX_PFACTS = 96, MAX_DLOADS = 24 };
        typedef struct DomLoad {
            uint32_t base_slot;
            uint64_t off;
            uint8_t ty;
            LirSlotId val_slot;
            uint32_t def_bb;
            LirVReg val_vreg;
        } DomLoad;
        ProveFact *f_stk = arena_alloc(arena, (size_t)(nb + 1) * MAX_PFACTS * sizeof *f_stk);
        uint32_t *f_len = arena_alloc(arena, (nb + 1) * sizeof *f_len);
        DomLoad *dl_stk = arena_alloc(arena, (size_t)(nb + 1) * MAX_DLOADS * sizeof *dl_stk);
        uint32_t *dl_len = arena_alloc(arena, (nb + 1) * sizeof *dl_len);
        uint32_t *w_blk = arena_alloc(arena, (nb + 1) * sizeof *w_blk);
        uint32_t *v_sl = arena_alloc(arena, (nv + 1) * sizeof *v_sl);
        uint32_t *g_bslot = arena_alloc(arena, (nv + 1) * sizeof *g_bslot);
        uint64_t *g_boff = arena_alloc(arena, (nv + 1) * sizeof *g_boff);
        uint32_t *g_lbase = arena_alloc(arena, (nv + 1) * sizeof *g_lbase);
        uint64_t *g_loff = arena_alloc(arena, (nv + 1) * sizeof *g_loff);
        uint8_t *g_lty = arena_alloc(arena, (nv + 1) * sizeof *g_lty);
        LirVReg *v_repl = arena_alloc(arena, (nv + 1) * sizeof *v_repl);
        uint64_t *v_ub = arena_alloc(arena, (nv + 1) * sizeof *v_ub);
        uint32_t *v_sub_hi = arena_alloc(arena, (nv + 1) * sizeof *v_sub_hi);
        uint32_t *v_sub_lo = arena_alloc(arena, (nv + 1) * sizeof *v_sub_lo);
        uint32_t *v_add_sl = arena_alloc(arena, (nv + 1) * sizeof *v_add_sl);
        uint64_t *v_add_c = arena_alloc(arena, (nv + 1) * sizeof *v_add_c);
        uint32_t *v_le_slot = arena_alloc(arena, (nv + 1) * sizeof *v_le_slot);
        uint64_t *v_le_slack = arena_alloc(arena, (nv + 1) * sizeof *v_le_slack);
        uint32_t *v_sum_a = arena_alloc(arena, (nv + 1) * sizeof *v_sum_a);
        uint32_t *v_sum_b = arena_alloc(arena, (nv + 1) * sizeof *v_sum_b);
        uint64_t *v_sub_lb = arena_alloc(arena, (nv + 1) * sizeof *v_sub_lb);
        LirSlotId *v_mat_slot = arena_alloc(arena, (nv + 1) * sizeof *v_mat_slot);
        typedef struct SumDef { uint32_t base, lim, sum; } SumDef;
        SumDef sum_defs[32];
        uint32_t nsum_defs = 0;
        const uint32_t ZERO_SLOT = nslots;
        memset(v_repl, 0, (nv + 1) * sizeof *v_repl);
        for (uint32_t v = 0; v <= nv; v++) {
            v_sl[v] = UINT32_MAX;
            g_bslot[v] = UINT32_MAX; g_boff[v] = 0;
            g_lbase[v] = UINT32_MAX; g_loff[v] = 0; g_lty[v] = 0;
            v_ub[v] = UINT64_MAX;
            v_sub_hi[v] = UINT32_MAX; v_sub_lo[v] = UINT32_MAX;
            v_add_sl[v] = UINT32_MAX; v_add_c[v] = 0;
            v_le_slot[v] = UINT32_MAX; v_le_slack[v] = 0;
            v_sum_a[v] = UINT32_MAX; v_sum_b[v] = UINT32_MAX;
            v_sub_lb[v] = 0;
            v_mat_slot[v] = UINT32_MAX;
        }
        uint32_t nmat_slots = 0;
        uint32_t wtop = 0;
        w_blk[wtop] = 0; f_len[0] = 0; dl_len[0] = 0; wtop++;
        bool any_br_folded = false;

        while (wtop > 0) {
            uint32_t b = w_blk[--wtop];
            ProveFact facts[MAX_PFACTS];
            uint32_t nf = f_len[b];
            if (nf > 0) memcpy(facts, f_stk + (size_t)b * MAX_PFACTS, nf * sizeof *facts);
            DomLoad dloads[MAX_DLOADS];
            uint32_t ndl = dl_len[b];
            if (ndl > 0) memcpy(dloads, dl_stk + (size_t)b * MAX_DLOADS, ndl * sizeof *dloads);

            LirBlock *bb = &f->blocks.items[b];
            bool any_del = false;
            bool any_rw = false;
            LirSlotId *rw_slot = NULL;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst *in = &bb->insts.items[ii];
                /* Apply same-block SSA DomLoad vreg substitutions. */
                if (in->a && in->a <= nv && v_repl[in->a]) in->a = v_repl[in->a];
                if (in->b && in->b <= nv && v_repl[in->b]) in->b = v_repl[in->b];
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= nv && v_repl[av])
                            f->call_args.items[in->first_arg + k] = v_repl[av];
                    }
                }
                if (in->dst && in->dst <= nv) {
                    v_sl[in->dst] = UINT32_MAX;
                    g_bslot[in->dst] = UINT32_MAX; g_boff[in->dst] = 0;
                    g_lbase[in->dst] = UINT32_MAX; g_loff[in->dst] = 0; g_lty[in->dst] = 0;
                    v_repl[in->dst] = 0;
                    v_ub[in->dst] = UINT64_MAX;
                    v_sub_hi[in->dst] = UINT32_MAX; v_sub_lo[in->dst] = UINT32_MAX;
                    v_add_sl[in->dst] = UINT32_MAX; v_add_c[in->dst] = 0;
                    v_le_slot[in->dst] = UINT32_MAX; v_le_slack[in->dst] = 0;
                    if (in->op == LI_CONST) v_ub[in->dst] = in->imm;
                    else if (in->op == LI_LOAD) {
                        if (in->ty == LT_I8) v_ub[in->dst] = 255u;
                        else if (in->ty == LT_I16) v_ub[in->dst] = 65535u;
                        else if (in->ty == LT_I32) v_ub[in->dst] = 0xFFFFFFFFULL;
                        if (in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX &&
                            v_def_slot[in->a] < nslots) {
                            uint32_t ds = v_def_slot[in->a];
                            if (slot_ub[ds] < v_ub[in->dst])
                                v_ub[in->dst] = slot_ub[ds];
                            if (slot_lt_lim[ds] != UINT32_MAX) {
                                uint32_t ls = slot_lt_lim[ds];
                                for (uint32_t fk = 0; fk < nf; fk++) {
                                    if (facts[fk].rel == 3 && facts[fk].a == ls &&
                                        facts[fk].delta >= 2 && facts[fk].delta - 2 < v_ub[in->dst])
                                        v_ub[in->dst] = facts[fk].delta - 2;
                                }
                            }
                        }
                    } else if (in->op == LI_ZEXT) {
                        if (in->src_ty == LT_I8) v_ub[in->dst] = 255u;
                        else if (in->src_ty == LT_I16) v_ub[in->dst] = 65535u;
                        else if (in->src_ty == LT_I32) v_ub[in->dst] = 0xFFFFFFFFULL;
                    } else if (in->op == LI_AND && in->a && in->b && in->a <= nv && in->b <= nv) {
                        v_ub[in->dst] = (v_ub[in->a] < v_ub[in->b]) ? v_ub[in->a] : v_ub[in->b];
                    } else if ((in->op == LI_OR || in->op == LI_XOR) &&
                               in->a && in->b && in->a <= nv && in->b <= nv) {
                        uint64_t m = v_ub[in->a] | v_ub[in->b];
                        v_ub[in->dst] = (m == 0) ? 0 : (UINT64_MAX >> __builtin_clzll(m));
                    } else if (in->op == LI_SHL && in->ty == LT_I64 &&
                               in->a && in->b && in->a <= nv && in->b <= nv &&
                               v_ub[in->b] < 64 && v_ub[in->a] <= (UINT64_MAX >> v_ub[in->b])) {
                        v_ub[in->dst] = v_ub[in->a] << v_ub[in->b];
                    } else if (in->op == LI_LSHR && in->a && in->b && in->a <= nv && in->b <= nv &&
                               v_known_c[in->b]) {
                        v_ub[in->dst] = logical_shift_bound(in->ty, v_ub[in->a], v_known_v[in->b]);
                    } else if ((in->op == LI_MUL || (in->op == LI_MUL_OVF && !in->cond)) &&
                               in->ty == LT_I64 && in->a && in->b && in->a <= nv && in->b <= nv &&
                               v_ub[in->a] <= 0xFFFFFFFFULL && v_ub[in->b] <= 0xFFFFFFFFULL) {
                        v_ub[in->dst] = v_ub[in->a] * v_ub[in->b];
                    } else if (in->op == LI_UREM && in->ty == LT_I64 &&
                               in->b && in->b <= nv && v_known_c[in->b] && v_known_v[in->b] > 0) {
                        v_ub[in->dst] = v_known_v[in->b] - 1;
                    } else if ((in->op == LI_ADD || (in->op == LI_ADD_OVF && !in->cond)) &&
                               in->ty == LT_I64 && in->a && in->b && in->a <= nv && in->b <= nv) {
                        bool no_wrap = (in->op == LI_ADD_OVF && !in->cond);
                        if (v_ub[in->a] <= UINT64_MAX - v_ub[in->b]) {
                            v_ub[in->dst] = v_ub[in->a] + v_ub[in->b];
                            no_wrap = true;
                        }
                        if (v_known_c[in->b]) {
                            uint64_t K = v_known_v[in->b];
                            if (v_le_slot[in->a] != UINT32_MAX && v_le_slack[in->a] >= K) {
                                v_le_slot[in->dst] = v_le_slot[in->a];
                                v_le_slack[in->dst] = v_le_slack[in->a] - K;
                                no_wrap = true;
                            } else if (v_sl[in->a] != UINT32_MAX) {
                                uint32_t sa = v_sl[in->a];
                                for (uint32_t k = 0; k < nf; k++) {
                                    if (facts[k].rel == 2 && facts[k].a == sa && facts[k].delta >= K) {
                                        v_le_slot[in->dst] = facts[k].b;
                                        v_le_slack[in->dst] = facts[k].delta - K;
                                        no_wrap = true;
                                        break;
                                    }
                                }
                            }
                            if (no_wrap && v_sl[in->a] != UINT32_MAX) {
                                v_add_sl[in->dst] = v_sl[in->a];
                                v_add_c[in->dst] = K;
                            }
                        } else if (no_wrap && v_known_c[in->a] && v_sl[in->b] != UINT32_MAX) {
                            v_add_sl[in->dst] = v_sl[in->b];
                            v_add_c[in->dst] = v_known_v[in->a];
                        }
                    } else if ((in->op == LI_MUL || (in->op == LI_MUL_OVF && !in->cond)) &&
                               in->ty == LT_I64 && in->a && in->b && in->a <= nv && in->b <= nv &&
                               v_ub[in->a] <= 0xFFFFFFFFULL && v_ub[in->b] <= 0xFFFFFFFFULL) {
                        v_ub[in->dst] = v_ub[in->a] * v_ub[in->b];
                    } else if (in->op == LI_SUB && in->ty == LT_I64 &&
                               in->a && in->b && in->a <= nv && in->b <= nv &&
                               v_sl[in->a] != UINT32_MAX && v_sl[in->b] != UINT32_MAX) {
                        uint32_t sa = v_sl[in->a], sb = v_sl[in->b];
                        if (prove_le(facts, nf, sb, sa)) {
                            v_sub_hi[in->dst] = sa; v_sub_lo[in->dst] = sb;
                            v_le_slot[in->dst] = sa;
                            v_le_slack[in->dst] = prove_diff(facts, nf, ZERO_SLOT, sb, 1) ? 1 : 0;
                        }
                    }
                }
                if (in->op == LI_LOAD && in->dst && in->a && in->a <= nv) {
                    uint32_t ds = v_def_slot[in->a];
                    if (ds != UINT32_MAX && slot_ok[ds]) {
                        if (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32 || in->ty == LT_I64) v_sl[in->dst] = ds;
                        if (in->ty == LT_PTR) { g_bslot[in->dst] = ds; g_boff[in->dst] = 0; }
                    } else if (g_bslot[in->a] != UINT32_MAX && g_boff[in->a] < 512 &&
                               (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32 ||
                                in->ty == LT_I64 || in->ty == LT_PTR)) {
                        uint32_t bs = g_bslot[in->a];
                        uint64_t bo = g_boff[in->a];
                        uint32_t hit_k = UINT32_MAX;
                        for (uint32_t k = 0; k < ndl; k++) {
                            if (dloads[k].base_slot == bs && dloads[k].off == bo && dloads[k].ty == in->ty) {
                                hit_k = k;
                                break;
                            }
                        }
                        if (hit_k != UINT32_MAX) {
                            if (dloads[hit_k].def_bb == b && dloads[hit_k].val_vreg != 0) {
                                /* Same-block SSA hit: substitute vreg directly and delete duplicate load! */
                                LirVReg hv = dloads[hit_k].val_vreg;
                                v_repl[in->dst] = hv;
                                in->op = 255;
                                any_del = true;
                                if (in->ty == LT_I64) v_sl[in->dst] = v_sl[hv];
                                if (in->ty == LT_PTR) { g_bslot[in->dst] = g_bslot[hv]; g_boff[in->dst] = g_boff[hv]; }
                            } else {
                                LirSlotId hit_s = dloads[hit_k].val_slot;
                                if (hit_s == UINT32_MAX && dloads[hit_k].val_vreg != 0 &&
                                    dloads[hit_k].val_vreg <= nv && dloads[hit_k].def_bb < nb &&
                                    dloads[hit_k].def_bb != b) {
                                    LirVReg hv = dloads[hit_k].val_vreg;
                                    if (v_mat_slot[hv] != UINT32_MAX) {
                                        hit_s = v_mat_slot[hv];
                                        dloads[hit_k].val_slot = hit_s;
                                    } else if (nmat_slots < 16) {
                                        LirBlock *dbb = &f->blocks.items[dloads[hit_k].def_bb];
                                        uint32_t def_idx = UINT32_MAX;
                                        for (uint32_t di = 0; di < dbb->insts.len; di++) {
                                            if (dbb->insts.items[di].dst == hv) { def_idx = di; break; }
                                        }
                                        if (def_idx != UINT32_MAX) {
                                            uint32_t sz = lir_type_size(in->ty);
                                            LirSlotId ms = f->slots.len;
                                            vec_push(arena, &f->slots, ((LirSlot){ .size = sz, .align = sz, .offset = 0 }));
                                            LirVReg ma = ++f->nvregs;
                                            LirInst def_in = dbb->insts.items[def_idx];
                                            Vec(LirInst) dout = {0};
                                            for (uint32_t di = 0; di < dbb->insts.len; di++) {
                                                vec_push(arena, &dout, dbb->insts.items[di]);
                                                if (di == def_idx) {
                                                    vec_push(arena, &dout, ((LirInst){
                                                        .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ma, .slot = ms,
                                                        .file_id = def_in.file_id, .line = def_in.line,
                                                    }));
                                                    vec_push(arena, &dout, ((LirInst){
                                                        .op = LI_STORE, .ty = in->ty, .a = ma, .b = hv,
                                                        .file_id = def_in.file_id, .line = def_in.line,
                                                    }));
                                                }
                                            }
                                            dbb->insts.items = dout.items;
                                            dbb->insts.len = dout.len;
                                            dbb->insts.cap = dout.cap;
                                            v_mat_slot[hv] = ms;
                                            dloads[hit_k].val_slot = ms;
                                            hit_s = ms;
                                            nmat_slots++;
                                        }
                                    }
                                }
                                if (hit_s != UINT32_MAX) {
                                    if (!rw_slot) {
                                        rw_slot = arena_alloc(arena, bb->insts.len * sizeof *rw_slot);
                                        for (uint32_t z = 0; z < bb->insts.len; z++) rw_slot[z] = UINT32_MAX;
                                    }
                                    rw_slot[ii] = hit_s;
                                    any_rw = true;
                                    if (hit_s < nslots) {
                                        if (in->ty == LT_I64) v_sl[in->dst] = hit_s;
                                        if (in->ty == LT_PTR) { g_bslot[in->dst] = hit_s; g_boff[in->dst] = 0; }
                                    }
                                }
                            }
                        } else {
                            g_lbase[in->dst] = bs;
                            g_loff[in->dst] = bo;
                            g_lty[in->dst] = in->ty;
                            if (ndl < MAX_DLOADS) {
                                dloads[ndl++] = (DomLoad){
                                    .base_slot = bs, .off = bo, .ty = in->ty,
                                    .val_slot = UINT32_MAX, .def_bb = b, .val_vreg = in->dst,
                                };
                            }
                        }
                    }
                } else if (in->op == LI_ADD && in->dst && in->a && in->b && in->a <= nv && in->b <= nv &&
                           g_bslot[in->a] != UINT32_MAX && v_known_c[in->b]) {
                    g_bslot[in->dst] = g_bslot[in->a];
                    g_boff[in->dst] = g_boff[in->a] + v_known_v[in->b];
                } else if (in->op == LI_STORE && in->a && in->a <= nv) {
                    uint32_t ds = v_def_slot[in->a];
                    if (ds != UINT32_MAX && slot_ok[ds]) {
                        for (uint32_t jj = 0; jj < ii; jj++) {
                            LirVReg pv = bb->insts.items[jj].dst;
                            if (pv && pv <= nv) {
                                if (v_sl[pv] == ds) v_sl[pv] = UINT32_MAX;
                                if (g_bslot[pv] == ds) g_bslot[pv] = UINT32_MAX;
                                if (g_lbase[pv] == ds) g_lbase[pv] = UINT32_MAX;
                                if (v_sub_hi[pv] == ds || v_sub_lo[pv] == ds) {
                                    v_sub_hi[pv] = UINT32_MAX; v_sub_lo[pv] = UINT32_MAX;
                                }
                                if (v_add_sl[pv] == ds) {
                                    v_add_sl[pv] = UINT32_MAX; v_add_c[pv] = 0;
                                }
                                if (v_le_slot[pv] == ds) {
                                    v_le_slot[pv] = UINT32_MAX; v_le_slack[pv] = 0;
                                }
                            }
                        }
                        uint32_t k_out = 0;
                        uint64_t dec_slack = (in->ty == LT_I64 && in->b && in->b <= nv &&
                                              v_le_slot[in->b] == ds) ? v_le_slack[in->b] : 0;
                        for (uint32_t k = 0; k < nf; k++) {
                            if (facts[k].a != ds && facts[k].b != ds) {
                                facts[k_out++] = facts[k];
                            } else if (dec_slack > 0 && facts[k].rel == 2 && facts[k].b == ds &&
                                       facts[k].a != ds && facts[k].delta >= dec_slack) {
                                ProveFact pf = facts[k];
                                pf.delta -= dec_slack;
                                pf.immut = false;
                                facts[k_out++] = pf;
                            } else if (dec_slack > 0 && facts[k].rel == 3 && facts[k].a == ds) {
                                ProveFact pf = facts[k];
                                pf.immut = false;
                                facts[k_out++] = pf;
                            }
                        }
                        nf = k_out;
                        uint32_t dl_out = 0;
                        for (uint32_t k = 0; k < ndl; k++) {
                            if (dloads[k].base_slot != ds && dloads[k].val_slot != ds) dloads[dl_out++] = dloads[k];
                        }
                        ndl = dl_out;
                        if (in->b && in->b <= nv) {
                            if (in->ty == LT_I64) {
                                if (is_immut[ds] && v_ub[in->b] < slot_ub[ds])
                                    slot_ub[ds] = v_ub[in->b];
                                if (v_sl[in->b] != UINT32_MAX && v_sl[in->b] != ds) {
                                    uint32_t ss = v_sl[in->b];
                                    add_pfact(facts, &nf, MAX_PFACTS,
                                              (ProveFact){ .a = ds, .b = ss, .delta = 0, .rel = 0,
                                                           .immut = (is_immut[ds] && is_immut[ss]) });
                                } else {
                                    if (v_le_slot[in->b] != UINT32_MAX && v_le_slot[in->b] != ds) {
                                        uint32_t ls = v_le_slot[in->b];
                                        add_pfact(facts, &nf, MAX_PFACTS,
                                                  (ProveFact){ .a = ds, .b = ls, .delta = v_le_slack[in->b], .rel = 2,
                                                               .immut = (is_immut[ds] && (ls == ZERO_SLOT || is_immut[ls])) });
                                    }
                                    if (is_immut[ds] && v_sum_a[in->b] != UINT32_MAX && v_sum_b[in->b] != UINT32_MAX &&
                                        is_immut[v_sum_a[in->b]] && is_immut[v_sum_b[in->b]]) {
                                        uint32_t sa0 = v_sum_a[in->b], sb0 = v_sum_b[in->b];
                                        if (nsum_defs < 32)
                                            sum_defs[nsum_defs++] = (SumDef){ .base = sa0, .lim = sb0, .sum = ds };
                                        add_pfact(facts, &nf, MAX_PFACTS,
                                                  (ProveFact){ .a = sa0, .b = ds, .delta = 0, .rel = 2, .immut = true });
                                        add_pfact(facts, &nf, MAX_PFACTS,
                                                  (ProveFact){ .a = sb0, .b = ds, .delta = 0, .rel = 2, .immut = true });
                                    }
                                    if (v_sl[in->b] == UINT32_MAX) v_sl[in->b] = ds;
                                }
                            } else if (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32) {
                                if (v_sl[in->b] != UINT32_MAX && v_sl[in->b] != ds) {
                                    uint32_t ss = v_sl[in->b];
                                    add_pfact(facts, &nf, MAX_PFACTS,
                                              (ProveFact){ .a = ds, .b = ss, .delta = 0, .rel = 0,
                                                           .immut = (is_immut[ds] && is_immut[ss]) });
                                } else if (v_sl[in->b] == UINT32_MAX) {
                                    v_sl[in->b] = ds;
                                }
                            } else if (in->ty == LT_PTR) {
                                if (g_bslot[in->b] == UINT32_MAX) {
                                    g_bslot[in->b] = ds;
                                    g_boff[in->b] = 0;
                                }
                            }
                            if (g_lbase[in->b] != UINT32_MAX && g_lty[in->b] == in->ty &&
                                g_lbase[in->b] != ds) {
                                bool updated = false;
                                for (uint32_t k = 0; k < ndl; k++) {
                                    if (dloads[k].base_slot == g_lbase[in->b] &&
                                        dloads[k].off == g_loff[in->b] && dloads[k].ty == in->ty) {
                                        dloads[k].val_slot = ds;
                                        updated = true;
                                        break;
                                    }
                                }
                                if (!updated && ndl < MAX_DLOADS) {
                                    dloads[ndl++] = (DomLoad){
                                        .base_slot = g_lbase[in->b], .off = g_loff[in->b],
                                        .ty = in->ty, .val_slot = ds, .def_bb = b, .val_vreg = 0,
                                    };
                                }
                            }
                        }
                    } else if (g_bslot[in->a] != UINT32_MAX) {
                        uint32_t stb = g_bslot[in->a];
                        uint64_t sto = g_boff[in->a];
                        uint32_t stsz = lir_type_size(in->ty);
                        uint32_t dl_out = 0;
                        for (uint32_t k = 0; k < ndl; k++) {
                            if (dloads[k].base_slot == stb) {
                                uint32_t dsz = lir_type_size(dloads[k].ty);
                                if (dloads[k].off + dsz <= sto || sto + stsz <= dloads[k].off)
                                    dloads[dl_out++] = dloads[k];
                            }
                        }
                        ndl = dl_out;
                        if (in->ty == LT_I64 && in->b && in->b <= nv && v_sl[in->b] != UINT32_MAX &&
                            v_sl[in->b] != stb && sto < 512 && ndl < MAX_DLOADS) {
                            dloads[ndl++] = (DomLoad){
                                .base_slot = stb, .off = sto, .ty = in->ty,
                                .val_slot = v_sl[in->b], .def_bb = b, .val_vreg = 0,
                            };
                        }
                    } else {
                        ndl = 0;
                    }
                } else if (in->op == LI_CALL && (in->cond & LCF_RO_SRET)) {
                    uint32_t sret_s = lir_call_ro_sret_slot(f, in, v_def_slot, nv, nslots);
                    if (sret_s != UINT32_MAX && slot_ok[sret_s]) {
                        for (uint32_t jj = 0; jj < ii; jj++) {
                            LirVReg pv = bb->insts.items[jj].dst;
                            if (pv && pv <= nv) {
                                if (v_sl[pv] == sret_s) v_sl[pv] = UINT32_MAX;
                                if (g_bslot[pv] == sret_s) g_bslot[pv] = UINT32_MAX;
                                if (g_lbase[pv] == sret_s) g_lbase[pv] = UINT32_MAX;
                                if (v_sub_hi[pv] == sret_s || v_sub_lo[pv] == sret_s) {
                                    v_sub_hi[pv] = UINT32_MAX; v_sub_lo[pv] = UINT32_MAX;
                                }
                                if (v_add_sl[pv] == sret_s) {
                                    v_add_sl[pv] = UINT32_MAX; v_add_c[pv] = 0;
                                }
                                if (v_le_slot[pv] == sret_s) {
                                    v_le_slot[pv] = UINT32_MAX; v_le_slack[pv] = 0;
                                }
                            }
                        }
                        uint32_t k_out = 0;
                        for (uint32_t k = 0; k < nf; k++) {
                            if (facts[k].a != sret_s && facts[k].b != sret_s) facts[k_out++] = facts[k];
                        }
                        nf = k_out;
                        uint32_t dl_out = 0;
                        for (uint32_t k = 0; k < ndl; k++) {
                            if (dloads[k].base_slot != sret_s && dloads[k].val_slot != sret_s)
                                dloads[dl_out++] = dloads[k];
                        }
                        ndl = dl_out;
                    } else {
                        ndl = 0;
                    }
                } else if (lir_inst_may_write_unknown_mem(in)) {
                    ndl = 0;
                } else if (in->op == LI_CHECK_BOUNDS && in->a && in->b && in->a <= nv && in->b <= nv) {
                    if (v_known_c[in->b] && v_ub[in->a] < v_known_v[in->b]) {
                        in->op = 255;
                        any_del = true;
                    } else if (v_known_c[in->a] && v_sub_lb[in->b] > v_known_v[in->a]) {
                        in->op = 255;
                        any_del = true;
                    } else if (v_le_slot[in->a] != UINT32_MAX && v_le_slack[in->a] >= 1 &&
                               v_sl[in->b] != UINT32_MAX && prove_le(facts, nf, v_le_slot[in->a], v_sl[in->b])) {
                        in->op = 255;
                        any_del = true;
                    } else if (v_known_c[in->a] && v_known_v[in->a] < UINT64_MAX &&
                               v_sub_hi[in->b] != UINT32_MAX) {
                        uint32_t lo = v_sub_lo[in->b], hi = v_sub_hi[in->b];
                        uint64_t req = v_known_v[in->a] + 1;
                        if (prove_diff(facts, nf, lo, hi, req)) {
                            in->op = 255;
                            any_del = true;
                        } else {
                            add_pfact(facts, &nf, MAX_PFACTS,
                                      (ProveFact){ .a = lo, .b = hi, .delta = req, .rel = 2,
                                                   .immut = (is_immut[lo] && is_immut[hi]) });
                        }
                    } else if (v_known_c[in->a] && v_known_v[in->a] < UINT64_MAX &&
                               v_sl[in->b] != UINT32_MAX) {
                        uint32_t hi = v_sl[in->b];
                        uint64_t req = v_known_v[in->a] + 1;
                        if (prove_diff(facts, nf, ZERO_SLOT, hi, req)) {
                            in->op = 255;
                            any_del = true;
                        } else {
                            add_pfact(facts, &nf, MAX_PFACTS,
                                      (ProveFact){ .a = ZERO_SLOT, .b = hi, .delta = req, .rel = 2,
                                                   .immut = is_immut[hi] });
                        }
                    } else if (v_add_sl[in->a] != UINT32_MAX && v_sl[in->b] != UINT32_MAX &&
                               v_add_c[in->a] < UINT64_MAX) {
                        uint32_t sa = v_add_sl[in->a], sb = v_sl[in->b];
                        uint64_t req = v_add_c[in->a] + 1;
                        if (prove_diff(facts, nf, sa, sb, req)) {
                            in->op = 255;
                            any_del = true;
                        } else {
                            add_pfact(facts, &nf, MAX_PFACTS,
                                      (ProveFact){ .a = sa, .b = sb, .delta = req, .rel = 2,
                                                   .immut = (is_immut[sa] && is_immut[sb]) });
                        }
                    } else if (v_add_sl[in->a] != UINT32_MAX && v_known_c[in->b]) {
                        uint32_t sa = v_add_sl[in->a];
                        uint64_t c = v_add_c[in->a];
                        uint64_t bnd = v_known_v[in->b];
                        bool proved = false;
                        for (uint32_t k = 0; k < nf; k++) {
                            if (facts[k].rel == 3 && facts[k].a == sa &&
                                facts[k].delta <= UINT64_MAX - c && facts[k].delta + c <= bnd) {
                                proved = true; break;
                            }
                        }
                        if (proved) {
                            in->op = 255;
                            any_del = true;
                        } else if (bnd > c) {
                            add_pfact(facts, &nf, MAX_PFACTS,
                                      (ProveFact){ .a = sa, .b = UINT32_MAX, .delta = bnd - c, .rel = 3,
                                                   .immut = is_immut[sa] });
                        }
                    } else if (v_sl[in->a] != UINT32_MAX && v_known_c[in->b]) {
                        uint32_t sa = v_sl[in->a];
                        uint64_t bnd = v_known_v[in->b];
                        bool proved = false;
                        for (uint32_t k = 0; k < nf; k++) {
                            if (facts[k].rel == 3 && facts[k].a == sa && facts[k].delta <= bnd) {
                                proved = true; break;
                            }
                        }
                        if (proved) {
                            in->op = 255;
                            any_del = true;
                        } else {
                            add_pfact(facts, &nf, MAX_PFACTS,
                                      (ProveFact){ .a = sa, .b = UINT32_MAX, .delta = bnd, .rel = 3,
                                                   .immut = is_immut[sa] });
                        }
                    } else {
                        uint32_t sa = v_sl[in->a], sb = v_sl[in->b];
                        if (sa != UINT32_MAX && sb != UINT32_MAX) {
                            if (prove_lt(facts, nf, sa, sb)) {
                                in->op = 255;
                                any_del = true;
                            } else {
                                add_pfact(facts, &nf, MAX_PFACTS,
                                          (ProveFact){ .a = sa, .b = sb, .delta = 1, .rel = 2,
                                                       .immut = (is_immut[sa] && is_immut[sb]) });
                            }
                        }
                    }
                } else if (in->op == LI_ADD_OVF && !in->cond && in->ty == LT_I64 &&
                           in->a && in->b && in->a <= nv && in->b <= nv) {
                    if (v_ub[in->a] <= UINT64_MAX - v_ub[in->b]) {
                        in->op = LI_ADD; in->cond = 0;
                    } else if (v_known_c[in->b]) {
                        uint64_t K = v_known_v[in->b];
                        if (v_le_slot[in->a] != UINT32_MAX && v_le_slack[in->a] >= K) {
                            in->op = LI_ADD; in->cond = 0;
                        } else if (v_sl[in->a] != UINT32_MAX) {
                            uint32_t sa = v_sl[in->a];
                            bool has_ub = false;
                            for (uint32_t k = 0; k < nf; k++) {
                                if (facts[k].rel == 2 && facts[k].a == sa && facts[k].delta >= K) {
                                    has_ub = true;
                                    break;
                                }
                            }
                            if (has_ub) { in->op = LI_ADD; in->cond = 0; }
                        }
                    } else if (v_sl[in->a] != UINT32_MAX && v_sl[in->b] != UINT32_MAX) {
                        uint32_t sa = v_sl[in->a], sb = v_sl[in->b];
                        if (in->dst && in->dst <= nv) {
                            v_sum_a[in->dst] = sa;
                            v_sum_b[in->dst] = sb;
                        }
                        for (uint32_t si = 0; si < nsum_defs; si++) {
                            uint32_t lim_s = UINT32_MAX, idx_s = UINT32_MAX;
                            if (sum_defs[si].base == sa) { lim_s = sum_defs[si].lim; idx_s = sb; }
                            else if (sum_defs[si].base == sb) { lim_s = sum_defs[si].lim; idx_s = sa; }
                            else if (sum_defs[si].lim == sa) { lim_s = sum_defs[si].base; idx_s = sb; }
                            else if (sum_defs[si].lim == sb) { lim_s = sum_defs[si].base; idx_s = sa; }
                            if (lim_s == UINT32_MAX) continue;
                            uint64_t best_d = 0;
                            for (uint32_t k = 0; k < nf; k++) {
                                if (facts[k].rel == 2 && facts[k].a == idx_s && facts[k].b == lim_s &&
                                    facts[k].delta > best_d)
                                    best_d = facts[k].delta;
                            }
                            if (best_d >= 1) {
                                in->op = LI_ADD; in->cond = 0;
                                if (in->dst && in->dst <= nv) {
                                    v_le_slot[in->dst] = sum_defs[si].sum;
                                    v_le_slack[in->dst] = best_d;
                                }
                                break;
                            }
                        }
                    }
                } else if (in->op == LI_MUL_OVF && !in->cond && in->ty == LT_I64 &&
                           in->a && in->b && in->a <= nv && in->b <= nv &&
                           v_ub[in->a] <= 0xFFFFFFFFULL && v_ub[in->b] <= 0xFFFFFFFFULL) {
                    in->op = LI_MUL; in->cond = 0;
                } else if (in->op == LI_SUB_OVF && !in->cond &&
                           (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32 || in->ty == LT_I64) &&
                           in->a && in->b && in->a <= nv && in->b <= nv &&
                           v_sl[in->a] != UINT32_MAX) {
                    uint32_t sa = v_sl[in->a];
                    if (v_sl[in->b] != UINT32_MAX) {
                        uint32_t sb = v_sl[in->b];
                        if (prove_le(facts, nf, sb, sa)) {
                            in->op = LI_SUB; in->cond = 0;
                        } else {
                            /* Unsigned checked sub traps if sa < sb, so after it sb <= sa holds. */
                            add_pfact(facts, &nf, MAX_PFACTS,
                                      (ProveFact){ .a = sb, .b = sa, .delta = 0, .rel = 2,
                                                   .immut = (is_immut[sb] && is_immut[sa]) });
                        }
                        if (in->dst && in->dst <= nv) {
                            v_sub_hi[in->dst] = sa; v_sub_lo[in->dst] = sb;
                            v_le_slot[in->dst] = sa;
                            v_le_slack[in->dst] = prove_diff(facts, nf, ZERO_SLOT, sb, 1) ? 1 : 0;
                        }
                    } else if (v_known_c[in->b]) {
                        bool ge_c = prove_diff(facts, nf, ZERO_SLOT, sa, v_known_v[in->b]);
                        if (!ge_c && v_known_v[in->b] > 0) {
                            for (uint32_t k = 0; k < nf; k++) {
                                if (facts[k].rel == 2 && facts[k].b == sa && facts[k].delta >= v_known_v[in->b]) {
                                    ge_c = true; break;
                                }
                            }
                        }
                        if (ge_c) {
                            in->op = LI_SUB; in->cond = 0;
                        }
                        if (in->dst && in->dst <= nv) {
                            v_le_slot[in->dst] = sa;
                            v_le_slack[in->dst] = v_known_v[in->b];
                        }
                    }
                } else if (in->op == LI_SUB && in->ty == LT_I64 &&
                           in->a && in->b && in->a <= nv && in->b <= nv &&
                           v_sl[in->a] != UINT32_MAX && in->dst && in->dst <= nv) {
                    uint32_t sa = v_sl[in->a];
                    if (v_sl[in->b] != UINT32_MAX && prove_le(facts, nf, v_sl[in->b], sa)) {
                        uint32_t sb = v_sl[in->b];
                        v_sub_hi[in->dst] = sa;
                        v_sub_lo[in->dst] = sb;
                        v_le_slot[in->dst] = sa;
                        v_le_slack[in->dst] = prove_diff(facts, nf, ZERO_SLOT, sb, 1) ? 1 : 0;
                    } else if (v_le_slot[in->b] != UINT32_MAX && v_le_slack[in->b] > 0 &&
                               prove_le(facts, nf, v_le_slot[in->b], sa)) {
                        v_sub_lb[in->dst] = v_le_slack[in->b];
                    } else if (v_known_c[in->b]) {
                        bool ge_c = prove_diff(facts, nf, ZERO_SLOT, sa, v_known_v[in->b]);
                        if (!ge_c && v_known_v[in->b] > 0) {
                            for (uint32_t k = 0; k < nf; k++) {
                                if (facts[k].rel == 2 && facts[k].b == sa && facts[k].delta >= v_known_v[in->b]) {
                                    ge_c = true; break;
                                }
                            }
                        }
                        if (ge_c) {
                            v_le_slot[in->dst] = sa;
                            v_le_slack[in->dst] = v_known_v[in->b];
                        }
                    }
                }
            }
            if (bb->term.val && bb->term.val <= nv && v_repl[bb->term.val])
                bb->term.val = v_repl[bb->term.val];
            if (any_del || any_rw) {
                Vec(LirInst) out = {0};
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.dst && in.dst <= nv) v_repl[in.dst] = 0;
                    if (in.op == 255) continue;
                    if (rw_slot && rw_slot[ii] != UINT32_MAX) {
                        LirVReg ha = ++f->nvregs;
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ha, .slot = rw_slot[ii],
                            .file_id = in.file_id, .line = in.line,
                        }));
                        in.a = ha;
                    }
                    vec_push(arena, &out, in);
                }
                bb->insts.items = out.items;
                bb->insts.len = out.len;
                bb->insts.cap = out.cap;
            } else {
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirVReg d = bb->insts.items[ii].dst;
                    if (d && d <= nv) v_repl[d] = 0;
                }
            }

            /* Extract optional branch-edge comparison fact, and fold provably-constant branches! */
            uint32_t br_sa = UINT32_MAX, br_sb = UINT32_MAX;
            uint8_t br_cond = 255;
            ProveFact br_tf = { .rel = 255 }, br_ff = { .rel = 255 };
            uint32_t dead_succ = UINT32_MAX;
            if (bb->term.kind == LTERM_BR && bb->term.val && bb->insts.len > 0) {
                const LirInst *last = &bb->insts.items[bb->insts.len - 1];
                if (last->op == LI_ICMP && last->dst == bb->term.val &&
                    (last->src_ty == LT_I8 || last->src_ty == LT_I16 || last->src_ty == LT_I32 || last->src_ty == LT_I64) &&
                    last->a && last->b && last->a <= nv && last->b <= nv) {
                    if (v_sl[last->a] != UINT32_MAX && v_sl[last->b] != UINT32_MAX) {
                        br_sa = v_sl[last->a]; br_sb = v_sl[last->b]; br_cond = last->cond;
                        int proven_val = -1;
                        if (br_cond == LC_ULT) {
                            if (prove_lt(facts, nf, br_sa, br_sb)) proven_val = 1;
                            else if (prove_le(facts, nf, br_sb, br_sa)) proven_val = 0;
                        } else if (br_cond == LC_ULE) {
                            if (prove_le(facts, nf, br_sa, br_sb)) proven_val = 1;
                            else if (prove_lt(facts, nf, br_sb, br_sa)) proven_val = 0;
                        } else if (br_cond == LC_UGT) {
                            if (prove_lt(facts, nf, br_sb, br_sa)) proven_val = 1;
                            else if (prove_le(facts, nf, br_sa, br_sb)) proven_val = 0;
                        } else if (br_cond == LC_UGE) {
                            if (prove_le(facts, nf, br_sb, br_sa)) proven_val = 1;
                            else if (prove_lt(facts, nf, br_sa, br_sb)) proven_val = 0;
                        } else if (br_cond == LC_EQ) {
                            if (prove_eq(facts, nf, br_sa, br_sb)) proven_val = 1;
                            else if (prove_lt(facts, nf, br_sa, br_sb) || prove_lt(facts, nf, br_sb, br_sa)) proven_val = 0;
                        } else if (br_cond == LC_NE) {
                            if (prove_lt(facts, nf, br_sa, br_sb) || prove_lt(facts, nf, br_sb, br_sa)) proven_val = 1;
                            else if (prove_eq(facts, nf, br_sa, br_sb)) proven_val = 0;
                        }
                        if (proven_val >= 0) {
                            dead_succ = proven_val ? bb->term.other : bb->term.target;
                            bb->term.target = proven_val ? bb->term.target : bb->term.other;
                            bb->term.other = 0;
                            bb->term.val = 0;
                            bb->term.kind = LTERM_JMP;
                            bb->insts.len--;
                            br_sa = UINT32_MAX;
                            any_br_folded = true;
                        }
                    } else {
                        /* Extract difference-bound facts from `(hi - lo) cmp C` or `slot cmp C`. */
                        uint32_t d_lo = UINT32_MAX, d_hi = UINT32_MAX;
                        uint64_t C = 0;
                        uint8_t cnd = last->cond;
                        bool flip = false;
                        if (v_sub_hi[last->a] != UINT32_MAX && v_known_c[last->b]) {
                            d_lo = v_sub_lo[last->a]; d_hi = v_sub_hi[last->a]; C = v_known_v[last->b];
                        } else if (v_known_c[last->a] && v_sub_hi[last->b] != UINT32_MAX) {
                            d_lo = v_sub_lo[last->b]; d_hi = v_sub_hi[last->b]; C = v_known_v[last->a]; flip = true;
                        } else if (v_sl[last->a] != UINT32_MAX && v_known_c[last->b]) {
                            d_lo = ZERO_SLOT; d_hi = v_sl[last->a]; C = v_known_v[last->b];
                        } else if (v_known_c[last->a] && v_sl[last->b] != UINT32_MAX) {
                            d_lo = ZERO_SLOT; d_hi = v_sl[last->b]; C = v_known_v[last->a]; flip = true;
                        } else if (v_add_sl[last->a] != UINT32_MAX && v_sl[last->b] != UINT32_MAX) {
                            /* `(sa + C) cmp sb` -> `sb - sa >= C` (or C+1). */
                            uint32_t sa = v_add_sl[last->a], sb = v_sl[last->b];
                            uint64_t ac = v_add_c[last->a];
                            bool imm = (is_immut[sa] && is_immut[sb]);
                            if (cnd == LC_ULT && ac < UINT64_MAX)
                                br_tf = (ProveFact){ .a = sa, .b = sb, .delta = ac + 1, .rel = 2, .immut = imm };
                            else if (cnd == LC_ULE)
                                br_tf = (ProveFact){ .a = sa, .b = sb, .delta = ac, .rel = 2, .immut = imm };
                            else if (cnd == LC_UGT)
                                br_ff = (ProveFact){ .a = sa, .b = sb, .delta = ac, .rel = 2, .immut = imm };
                            else if (cnd == LC_UGE && ac < UINT64_MAX)
                                br_ff = (ProveFact){ .a = sa, .b = sb, .delta = ac + 1, .rel = 2, .immut = imm };
                        } else if (v_sl[last->a] != UINT32_MAX && v_add_sl[last->b] != UINT32_MAX) {
                            /* `sb cmp (sa + C)` */
                            uint32_t sa = v_add_sl[last->b], sb = v_sl[last->a];
                            uint64_t ac = v_add_c[last->b];
                            bool imm = (is_immut[sa] && is_immut[sb]);
                            if (cnd == LC_UGT && ac < UINT64_MAX)
                                br_tf = (ProveFact){ .a = sa, .b = sb, .delta = ac + 1, .rel = 2, .immut = imm };
                            else if (cnd == LC_UGE)
                                br_tf = (ProveFact){ .a = sa, .b = sb, .delta = ac, .rel = 2, .immut = imm };
                            else if (cnd == LC_ULT)
                                br_ff = (ProveFact){ .a = sa, .b = sb, .delta = ac, .rel = 2, .immut = imm };
                            else if (cnd == LC_ULE && ac < UINT64_MAX)
                                br_ff = (ProveFact){ .a = sa, .b = sb, .delta = ac + 1, .rel = 2, .immut = imm };
                        }
                        if (d_hi != UINT32_MAX) {
                            if (flip) {
                                if (cnd == LC_ULT) cnd = LC_UGT;
                                else if (cnd == LC_ULE) cnd = LC_UGE;
                                else if (cnd == LC_UGT) cnd = LC_ULT;
                                else if (cnd == LC_UGE) cnd = LC_ULE;
                            }
                            bool imm = (d_lo == ZERO_SLOT || is_immut[d_lo]) && is_immut[d_hi];
                            if (cnd == LC_UGE && C > 0) {
                                br_tf = (ProveFact){ .a = d_lo, .b = d_hi, .delta = C, .rel = 2, .immut = imm };
                            } else if (cnd == LC_UGT && C < UINT64_MAX) {
                                br_tf = (ProveFact){ .a = d_lo, .b = d_hi, .delta = C + 1, .rel = 2, .immut = imm };
                            } else if (cnd == LC_ULT && C > 0) {
                                br_ff = (ProveFact){ .a = d_lo, .b = d_hi, .delta = C, .rel = 2, .immut = imm };
                            } else if (cnd == LC_ULE && C < UINT64_MAX) {
                                br_ff = (ProveFact){ .a = d_lo, .b = d_hi, .delta = C + 1, .rel = 2, .immut = imm };
                            } else if (cnd == LC_EQ && C == 0) {
                                br_ff = (ProveFact){ .a = d_lo, .b = d_hi, .delta = 1, .rel = 2, .immut = imm };
                            } else if (cnd == LC_NE && C == 0) {
                                br_tf = (ProveFact){ .a = d_lo, .b = d_hi, .delta = 1, .rel = 2, .immut = imm };
                            }
                        }
                    }
                }
            }

            /* Save exit facts of LTERM_JMP blocks (potential loop latches) for Pass 4f. */
            if (bb->term.kind == LTERM_JMP) {
                if (nf > 0) memcpy(f_stk + (size_t)b * MAX_PFACTS, facts, nf * sizeof *facts);
                f_len[b] = nf;
            }

            /* Propagate facts to dominator-tree children. */
            for (uint32_t ci = doff[b]; ci < doff[b + 1]; ci++) {
                uint32_t ch = dchild[ci];
                if (ch == dead_succ && pcnt[ch] == 1) continue;
                ProveFact *cf = f_stk + (size_t)ch * MAX_PFACTS;
                uint32_t cnf = 0;
                bool single_from_b = (pcnt[ch] == 1 && preds[poff[ch]] == b);
                /* For dominated region joins and loop headers `b -> ... -> ch`, collect every
                 * intermediate block (including `ch` itself if `ch` is a loop header) reachable
                 * backward from `ch` without passing `b`. Preserve facts and DomLoads that are
                 * not clobbered by any block in that region. */
                uint32_t mid_blks[64];
                uint32_t nmid = 0;
                bool region_join = false;
                if (!single_from_b && (nf > 0 || ndl > 0) && pcnt[ch] >= 2 && pcnt[ch] <= 12) {
                    bool ok_j = true;
                    for (uint32_t pi = poff[ch]; pi < poff[ch + 1]; pi++) {
                        uint32_t p = preds[pi];
                        if (rpo_num[p] < 0) continue;
                        if (p == 0 && b != 0) {
                            ok_j = false; break;
                        }
                        if (p != b) {
                            bool dup = false;
                            for (uint32_t m = 0; m < nmid; m++) if (mid_blks[m] == p) { dup = true; break; }
                            if (!dup) {
                                if (nmid < 64) mid_blks[nmid++] = p;
                                else { ok_j = false; break; }
                            }
                        }
                    }
                    for (uint32_t mi = 0; mi < nmid && ok_j; mi++) {
                        uint32_t cur = mid_blks[mi];
                        for (uint32_t pi = poff[cur]; pi < poff[cur + 1]; pi++) {
                            uint32_t p = preds[pi];
                            if (p == b || rpo_num[p] < 0) continue;
                            if (p == 0 && b != 0) {
                                ok_j = false; break;
                            }
                            bool dup = false;
                            for (uint32_t m = 0; m < nmid; m++) if (mid_blks[m] == p) { dup = true; break; }
                            if (!dup) {
                                if (nmid < 64) mid_blks[nmid++] = p;
                                else { ok_j = false; break; }
                            }
                        }
                    }
                    region_join = ok_j;
                }
                for (uint32_t k = 0; k < nf && cnf < MAX_PFACTS; k++) {
                    if (single_from_b || facts[k].immut) {
                        cf[cnf++] = facts[k];
                    } else if (region_join) {
                        bool clob = false;
                        for (uint32_t mi = 0; mi < nmid && !clob; mi++) {
                            const LirBlock *mb = &f->blocks.items[mid_blks[mi]];
                            for (uint32_t ii = 0; ii < mb->insts.len; ii++) {
                                const LirInst *min = &mb->insts.items[ii];
                                if (min->op == LI_STORE && min->a && min->a <= nv) {
                                    uint32_t ds = v_def_slot[min->a];
                                    if (ds == facts[k].a || ds == facts[k].b) { clob = true; break; }
                                }
                            }
                        }
                        if (!clob) cf[cnf++] = facts[k];
                    }
                }
                if (single_from_b) {
                    bool is_t = (bb->term.target == ch);
                    bool is_f = (bb->term.other == ch);
                    if (is_t != is_f) {
                        if (br_sa != UINT32_MAX) {
                            uint32_t fa = UINT32_MAX, fb = UINT32_MAX;
                            uint64_t fdelta = 0;
                            uint8_t frel = 255;
                            if (br_cond == LC_ULT) {
                                if (is_t) { fa = br_sa; fb = br_sb; frel = 2; fdelta = 1; }
                                else      { fa = br_sb; fb = br_sa; frel = 2; fdelta = 0; }
                            } else if (br_cond == LC_ULE) {
                                if (is_t) { fa = br_sa; fb = br_sb; frel = 2; fdelta = 0; }
                                else      { fa = br_sb; fb = br_sa; frel = 2; fdelta = 1; }
                            } else if (br_cond == LC_UGT) {
                                if (is_t) { fa = br_sb; fb = br_sa; frel = 2; fdelta = 1; }
                                else      { fa = br_sa; fb = br_sb; frel = 2; fdelta = 0; }
                            } else if (br_cond == LC_UGE) {
                                if (is_t) { fa = br_sb; fb = br_sa; frel = 2; fdelta = 0; }
                                else      { fa = br_sa; fb = br_sb; frel = 2; fdelta = 1; }
                            } else if (br_cond == LC_EQ && is_t) {
                                fa = br_sa; fb = br_sb; frel = 0; fdelta = 0;
                            }
                            if (frel != 255) {
                                add_pfact(cf, &cnf, MAX_PFACTS,
                                          (ProveFact){ .a = fa, .b = fb, .delta = fdelta, .rel = frel,
                                                       .immut = (is_immut[fa] && is_immut[fb]) });
                            }
                        } else if (is_t && br_tf.rel != 255) {
                            add_pfact(cf, &cnf, MAX_PFACTS, br_tf);
                        } else if (is_f && br_ff.rel != 255) {
                            add_pfact(cf, &cnf, MAX_PFACTS, br_ff);
                        }
                    }
                }
                f_len[ch] = cnf;
                if (single_from_b && ndl > 0) {
                    memcpy(dl_stk + (size_t)ch * MAX_DLOADS, dloads, ndl * sizeof *dloads);
                    dl_len[ch] = ndl;
                } else if (region_join && ndl > 0) {
                    bool mem_ro = true;
                    for (uint32_t mi = 0; mi < nmid && mem_ro; mi++) {
                        const LirBlock *mb = &f->blocks.items[mid_blks[mi]];
                        for (uint32_t ii = 0; ii < mb->insts.len; ii++) {
                            const LirInst *min = &mb->insts.items[ii];
                            if (min->op == LI_STORE) {
                                uint32_t ds = (min->a && min->a <= nv) ? v_def_slot[min->a] : UINT32_MAX;
                                if (ds == UINT32_MAX || !slot_ok[ds]) { mem_ro = false; break; }
                            } else if ((min->op == LI_CALL && !(min->cond & LCF_READONLY)) ||
                                       min->op == LI_CALL_INDIRECT || min->op == LI_MEMCPY ||
                                       min->op == LI_MEMZERO || min->op == LI_V16_BINOP) {
                                mem_ro = false; break;
                            }
                        }
                    }
                    uint32_t cndl = 0;
                    if (mem_ro) {
                        DomLoad *cdl = dl_stk + (size_t)ch * MAX_DLOADS;
                        for (uint32_t k = 0; k < ndl && cndl < MAX_DLOADS; k++) {
                            bool clob = false;
                            for (uint32_t mi = 0; mi < nmid && !clob; mi++) {
                                const LirBlock *mb = &f->blocks.items[mid_blks[mi]];
                                for (uint32_t ii = 0; ii < mb->insts.len; ii++) {
                                    const LirInst *min = &mb->insts.items[ii];
                                    if (min->op == LI_STORE && min->a && min->a <= nv) {
                                        uint32_t ds = v_def_slot[min->a];
                                        if (ds == dloads[k].base_slot || ds == dloads[k].val_slot) {
                                            clob = true; break;
                                        }
                                    }
                                }
                            }
                            if (!clob) cdl[cndl++] = dloads[k];
                        }
                    }
                    dl_len[ch] = cndl;
                } else {
                    dl_len[ch] = 0;
                }
                w_blk[wtop++] = ch;
            }
        }
        nv = f->nvregs;

        /* If any proven branch was folded into LTERM_JMP, re-thread empty blocks and merge single-pred blocks. */
        if (any_br_folded) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP || t->kind == LTERM_BR) {
                    for (int hop = 0; hop < 8; hop++) {
                        const LirBlock *tb = &f->blocks.items[t->target];
                        if (tb->insts.len == 0 && tb->term.kind == LTERM_JMP && tb->term.target != t->target)
                            t->target = tb->term.target;
                        else break;
                    }
                }
                if (t->kind == LTERM_BR) {
                    for (int hop = 0; hop < 8; hop++) {
                        const LirBlock *tb = &f->blocks.items[t->other];
                        if (tb->insts.len == 0 && tb->term.kind == LTERM_JMP && tb->term.target != t->other)
                            t->other = tb->term.target;
                        else break;
                    }
                }
            }
            uint32_t *pred_cnt = arena_alloc(arena, (nb + 1) * sizeof *pred_cnt);
            memset(pred_cnt, 0, (nb + 1) * sizeof *pred_cnt);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb) pred_cnt[t->target]++;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pred_cnt[t->target]++;
                    if (t->other < nb) pred_cnt[t->other]++;
                }
            }
            bool merged = true;
            for (int pass = 0; pass < 4 && merged; pass++) {
                merged = false;
                for (uint32_t bi = 0; bi < nb; bi++) {
                    LirBlock *a = &f->blocks.items[bi];
                    if (a->term.kind != LTERM_JMP) continue;
                    uint32_t tid = a->term.target;
                    if (tid == 0 || tid == bi || tid >= nb || pred_cnt[tid] != 1) continue;
                    LirBlock *b = &f->blocks.items[tid];
                    for (uint32_t k = 0; k < b->insts.len; k++)
                        vec_push(arena, &a->insts, b->insts.items[k]);
                    a->term = b->term;
                    b->insts.len = 0;
                    b->term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                    pred_cnt[tid] = 0;
                    merged = true;
                }
            }
        }
        /* Pass 4f: LIR Loop Rotation (`while` -> `if (cond) do { ... } while (cond)`).
         * Duplicates small side-effect-free loop header conditions into every backedge latch
         * ending in `LTERM_JMP(H)`, turning 2-branch loops into 1-branch bottom-tested loops! */
        bool any_rotated = false;
        if (!any_br_folded) {
            uint32_t rotation_nv = f->nvregs;
            uint32_t *use_block = arena_alloc(arena, ((size_t)rotation_nv + 1) * sizeof *use_block);
            memset(use_block, 0, ((size_t)rotation_nv + 1) * sizeof *use_block);
            for (uint32_t b = 0; b < f->blocks.len; b++) {
                const LirBlock *bb = &f->blocks.items[b];
                for (uint32_t i = 0; i < bb->insts.len; i++) {
                    const LirInst *in = &bb->insts.items[i];
                    record_use_block(use_block, in->a, b);
                    record_use_block(use_block, in->b, b);
                    for (unsigned j = 0; j < in->nargs; j++)
                        record_use_block(use_block, f->call_args.items[in->first_arg + j], b);
                }
                record_use_block(use_block, bb->term.val, b);
                record_use_block(use_block, bb->term.val2, b);
            }
            uint32_t *v_cl = arena_alloc(arena, (rotation_nv + 1) * sizeof *v_cl);
            for (uint32_t ri = 1; ri < nrpo; ri++) {
                uint32_t h = rpo[ri];
                const LirBlock *hb = &f->blocks.items[h];
                if (hb->term.kind != LTERM_BR || !hb->term.val) continue;
                if (hb->insts.len == 0 || hb->insts.len > 10) continue;
                /* Do not rotate an in-loop `if (cond) { ... }` diamond where one arm jumps to the other. */
                if (hb->term.target < nb && f->blocks.items[hb->term.target].term.kind == LTERM_JMP &&
                    f->blocks.items[hb->term.target].term.target == hb->term.other) continue;
                if (hb->term.other < nb && f->blocks.items[hb->term.other].term.kind == LTERM_JMP &&
                    f->blocks.items[hb->term.other].term.target == hb->term.target) continue;
                /* Verify all instructions in H are pure / non-trapping and self-contained. */
                bool h_ok = true;
                for (uint32_t ii = 0; ii < hb->insts.len; ii++) {
                    const LirInst *in = &hb->insts.items[ii];
                    if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT ||
                        in->op == LI_STORE || in->op == LI_MEMCPY || in->op == LI_MEMZERO ||
                        in->op == LI_V16_BINOP || in->op == LI_TRAP ||
                        in->op == LI_CHECK_BOUNDS || in->op == LI_CHECK_SOME ||
                        in->op == LI_MUL_OVF ||
                        in->op == LI_SDIV || in->op == LI_UDIV || in->op == LI_SREM || in->op == LI_UREM ||
                        !in->dst) {
                        h_ok = false; break;
                    }
                    if (in->dst > rotation_nv || (use_block[in->dst] && use_block[in->dst] != h + 1)) {
                        h_ok = false; break;
                    }
                    for (unsigned k = 0; k < 2 + in->nargs; k++) {
                        LirVReg value = k < 2 ? (k ? in->b : in->a) :
                            f->call_args.items[in->first_arg + k - 2];
                        if (!value) continue;
                        bool local = false;
                        for (unsigned j = 0; j < ii; j++)
                            if (hb->insts.items[j].dst == value) local = true;
                        if (!local) { h_ok = false; break; }
                    }
                    if (!h_ok) break;
                }
                if (!h_ok) continue;
                bool tv_in_h = false;
                for (uint32_t ii = 0; ii < hb->insts.len; ii++) if (hb->insts.items[ii].dst == hb->term.val) tv_in_h = true;
                if (!tv_in_h) continue;

                /* Find backedge latches ending in LTERM_JMP(h) dominated by h. */
                for (uint32_t pi = poff[h]; pi < poff[h + 1]; pi++) {
                    uint32_t l = preds[pi];
                    if (l == h) continue;
                    LirBlock *lb = &f->blocks.items[l];
                    if (lb->term.kind != LTERM_JMP || lb->term.target != h) continue;
                    bool h_dom_l = false;
                    uint32_t cur = l;
                    while (true) {
                        if (cur == h) { h_dom_l = true; break; }
                        if (cur == 0 || idom[cur] < 0 || (uint32_t)idom[cur] == cur) break;
                        cur = (uint32_t)idom[cur];
                    }
                    if (!h_dom_l) continue;
                    /* Clone H's instructions and branch terminator into latch L! */
                    const ProveFact *lf = f_stk + (size_t)l * MAX_PFACTS;
                    uint32_t lnf = f_len[l];
                    for (uint32_t ii = 0; ii < hb->insts.len; ii++) {
                        LirInst c = hb->insts.items[ii];
                        if (c.op == LI_SUB_OVF && !c.cond && c.ty == LT_I64 && lnf > 0 && c.a && c.b) {
                            uint32_t sa = UINT32_MAX, sb = UINT32_MAX;
                            for (uint32_t jj = 0; jj < ii; jj++) {
                                const LirInst *hn = &hb->insts.items[jj];
                                if (hn->op == LI_LOAD && hn->ty == LT_I64 && hn->a && hn->a <= nv &&
                                    v_def_slot[hn->a] != UINT32_MAX && slot_ok[v_def_slot[hn->a]]) {
                                    if (hn->dst == c.a) sa = v_def_slot[hn->a];
                                    if (hn->dst == c.b) sb = v_def_slot[hn->a];
                                }
                            }
                            if (sa != UINT32_MAX && sb != UINT32_MAX && prove_le(lf, lnf, sb, sa)) {
                                c.op = LI_SUB;
                                c.cond = 0;
                            }
                        } else if (c.op == LI_ADD_OVF && !c.cond && c.ty == LT_I64 && lnf > 0 && c.a && c.b &&
                                   c.b <= nv && v_known_c[c.b]) {
                            uint64_t K = v_known_v[c.b];
                            uint32_t sa = UINT32_MAX;
                            for (uint32_t jj = 0; jj < ii; jj++) {
                                const LirInst *hn = &hb->insts.items[jj];
                                if (hn->op == LI_LOAD && hn->ty == LT_I64 && hn->a && hn->a <= nv &&
                                    v_def_slot[hn->a] != UINT32_MAX && slot_ok[v_def_slot[hn->a]] &&
                                    hn->dst == c.a) {
                                    sa = v_def_slot[hn->a];
                                    break;
                                }
                            }
                            if (sa != UINT32_MAX) {
                                for (uint32_t k = 0; k < lnf; k++) {
                                    if (lf[k].rel == 2 && lf[k].a == sa && lf[k].delta >= K) {
                                        c.op = LI_ADD;
                                        c.cond = 0;
                                        break;
                                    }
                                }
                            }
                        }
                        if (c.a) c.a = v_cl[c.a];
                        if (c.b) c.b = v_cl[c.b];
                        if (c.nargs) {
                            uint32_t first = c.first_arg;
                            c.first_arg = f->call_args.len;
                            for (unsigned j = 0; j < c.nargs; j++) {
                                LirVReg arg = f->call_args.items[first + j];
                                uint8_t ty = f->call_arg_tys.items[first + j];
                                vec_push(arena, &f->call_args, v_cl[arg]);
                                vec_push(arena, &f->call_arg_tys, ty);
                            }
                        }
                        LirVReg nd = ++f->nvregs;
                        v_cl[c.dst] = nd;
                        c.dst = nd;
                        vec_push(arena, &lb->insts, c);
                    }
                    lb->term = hb->term;
                    lb->term.val = v_cl[hb->term.val];
                    any_rotated = true;
                }
            }
            nv = f->nvregs;
        }
        if (p4e_iter == 0 && (any_br_folded || nmat_slots > 0 || any_licm_hoisted || any_rotated)) {
            nb = f->blocks.len;
            if (f->slots.len > nslots) {
                uint32_t old_ns = nslots;
                nslots = f->slots.len;
                bool *new_ok = arena_alloc(arena, (nslots + 1) * sizeof *new_ok);
                memcpy(new_ok, slot_ok, old_ns * sizeof *new_ok);
                for (uint32_t s = old_ns; s < nslots; s++) new_ok[s] = true;
                slot_ok = new_ok;
            }
            nv = f->nvregs;
            v_def_slot = arena_alloc(arena, (nv + 1) * sizeof *v_def_slot);
            v_known_c = arena_alloc(arena, (nv + 1) * sizeof *v_known_c);
            v_known_v = arena_alloc(arena, (nv + 1) * sizeof *v_known_v);
            memset(v_known_c, 0, (nv + 1) * sizeof *v_known_c);
            for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CONST && in->dst <= nv) { v_known_c[in->dst] = true; v_known_v[in->dst] = in->imm; }
                    else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots) v_def_slot[in->dst] = in->slot;
                }
            }
            continue; /* Re-run dominators + LICM + Prove on simplified/rotated CFG! */
        }
        nb = f->blocks.len;
        /* Pass 4g: Branchless CSEL If-Conversion (diamonds storing to one scalar slot).
         * Converts `if (c) { s = vt; } else { s = vf; }` into
         * `v = LI_SELECT(c, vt, vf); s = v; jmp J;`, eliminating mispredicted branches. */
        {
            uint32_t *pcnt = arena_alloc(arena, (nb + 1) * sizeof *pcnt);
            memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pcnt[t->target]++;
                    if (t->other < nb) pcnt[t->other]++;
                }
            }
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                if (bb->term.kind != LTERM_BR || !bb->term.val) continue;
                uint32_t tb_id = bb->term.target, eb_id = bb->term.other;
                if (tb_id >= nb || eb_id >= nb || tb_id == eb_id) continue;

                /* Try matching an arm block as either:
                 * (a) a tiny pure store of a const or local slot to a single scalar local slot, OR
                 * (b) a checked signed `base +/- C` (or bare `base`) into a single scalar local slot
                 *     (when both arms share the same base slot, hoist `delta = LI_SELECT(c, d1, d2)`
                 *      and emit a single `LI_ADD_OVF(base, delta)` with identical trap semantics!). */
                bool t_ok = false, e_ok = false;
                LirSlotId t_slot = 0, e_slot = 0, t_src = 0, e_src = 0;
                uint8_t t_ty = 0, e_ty = 0;
                bool t_is_c = false, e_is_c = false;
                uint64_t t_imm = 0, e_imm = 0;
                bool t_has_ovf = false, e_has_ovf = false;
                bool t_is_wrap = false, e_is_wrap = false;
                int64_t t_delta = 0, e_delta = 0;
                uint32_t ovf_file = 0, ovf_line = 0;
                uint32_t t_jmp = UINT32_MAX, e_jmp = UINT32_MAX;

                for (int side = 0; side < 2; side++) {
                    uint32_t aid = (side == 0) ? tb_id : eb_id;
                    if (aid == 0 || aid == bi || pcnt[aid] != 1) continue;
                    const LirBlock *ab = &f->blocks.items[aid];
                    if (ab->term.kind != LTERM_JMP || ab->term.target >= nb) continue;
                    if (ab->insts.len < 2 || ab->insts.len > 7) continue;
                    const LirInst *st = &ab->insts.items[ab->insts.len - 1];
                    if (st->op != LI_STORE) continue;
                    if (st->ty != LT_I8 && st->ty != LT_I16 && st->ty != LT_I32 &&
                        st->ty != LT_I64 && st->ty != LT_PTR) continue;
                    bool ok = true;
                    LirSlotId dslot = UINT32_MAX, sslot = UINT32_MAX;
                    bool is_c = false, has_ovf = false, is_wrap = false;
                    uint64_t imm = 0;
                    int64_t delta = 0;
                    LirVReg load_v = 0;
                    for (uint32_t ii = 0; ii + 1 < ab->insts.len; ii++) {
                        const LirInst *in = &ab->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < f->slots.len) {
                            if (in->dst == st->a) dslot = in->slot;
                        } else if (in->op == LI_CONST) {
                            if (in->dst == st->b) { is_c = true; imm = in->imm; }
                        } else if (in->op == LI_LOAD && in->ty == st->ty) {
                            LirSlotId ls = UINT32_MAX;
                            for (uint32_t jj = 0; jj < ii; jj++) {
                                const LirInst *jn = &ab->insts.items[jj];
                                if (jn->op == LI_SLOT_ADDR && jn->imm == 0 && jn->slot < f->slots.len && jn->dst == in->a) {
                                    ls = jn->slot; break;
                                }
                            }
                            if (ls == UINT32_MAX || load_v != 0) { ok = false; break; }
                            sslot = ls;
                            load_v = in->dst;
                        } else if ((((in->op == LI_ADD_OVF || in->op == LI_SUB_OVF) && in->cond == 1) ||
                                    in->op == LI_ADD || in->op == LI_SUB) &&
                                   (in->ty == LT_I32 || in->ty == LT_I64) &&
                                   in->ty == st->ty && in->dst == st->b &&
                                   load_v != 0 && in->a == load_v) {
                            bool found_c = false;
                            uint64_t cval = 0;
                            for (uint32_t jj = 0; jj < ii; jj++) {
                                const LirInst *jn = &ab->insts.items[jj];
                                if (jn->op == LI_CONST && jn->dst == in->b) {
                                    found_c = true; cval = jn->imm; break;
                                }
                            }
                            if (!found_c) { ok = false; break; }
                            int64_t sc = (in->ty == LT_I32) ? (int64_t)(int32_t)cval : (int64_t)cval;
                            if (in->op == LI_SUB_OVF || in->op == LI_SUB) {
                                if ((in->ty == LT_I32 && sc == INT32_MIN) ||
                                    (in->ty == LT_I64 && sc == INT64_MIN)) { ok = false; break; }
                                sc = -sc;
                            }
                            has_ovf = true;
                            is_wrap = (in->op == LI_ADD || in->op == LI_SUB);
                            delta = sc;
                            ovf_file = in->file_id;
                            ovf_line = in->line;
                        } else {
                            ok = false; break;
                        }
                    }
                    if (!ok || dslot == UINT32_MAX) continue;
                    if (!is_c && !has_ovf && (sslot == UINT32_MAX || load_v != st->b)) continue;
                    if (side == 0) {
                        t_ok = true; t_slot = dslot; t_ty = st->ty;
                        t_is_c = is_c; t_imm = imm; t_src = sslot; t_jmp = ab->term.target;
                        t_has_ovf = has_ovf; t_is_wrap = is_wrap; t_delta = delta;
                    } else {
                        e_ok = true; e_slot = dslot; e_ty = st->ty;
                        e_is_c = is_c; e_imm = imm; e_src = sslot; e_jmp = ab->term.target;
                        e_has_ovf = has_ovf; e_is_wrap = is_wrap; e_delta = delta;
                    }
                }

                bool do_diamond = (t_ok && e_ok && t_slot == e_slot && t_ty == e_ty &&
                                   t_jmp == e_jmp && t_jmp != bi && t_jmp != tb_id && t_jmp != eb_id);
                bool single_t = (!do_diamond && t_ok && t_has_ovf && !t_is_c &&
                                 t_slot == t_src && t_jmp == eb_id && eb_id != bi &&
                                 (t_ty == LT_I32 || t_ty == LT_I64));
                bool single_e = (!do_diamond && !single_t && e_ok && e_has_ovf && !e_is_c &&
                                 e_slot == e_src && e_jmp == tb_id && tb_id != bi &&
                                 (e_ty == LT_I32 || e_ty == LT_I64));
                if (!do_diamond && !single_t && !single_e) {
                    /* Match asymmetric diamond: one arm is `s_dst = s_base +/-_ovf K` and the other arm
                     * is a pure non-trapping block (e.g. `math.max(row[j], above)` in LCS) storing to `s_dst`.
                     * Transform to branchless:
                     *   pure_val = <other arm>;
                     *   delta = select(cond, K, 0);
                     *   ovf_v = s_base +_ovf delta;   // s_base +_ovf 0 NEVER overflows!
                     *   s_dst = select(cond, ovf_v, pure_val); */
                    bool ovf_on_t = (t_ok && t_has_ovf && !t_is_c && !e_ok &&
                                     (t_ty == LT_I32 || t_ty == LT_I64));
                    bool ovf_on_e = (!ovf_on_t && e_ok && e_has_ovf && !e_is_c && !t_ok &&
                                     (e_ty == LT_I32 || e_ty == LT_I64));
                    if (ovf_on_t || ovf_on_e) {
                        uint32_t oth_id = ovf_on_t ? eb_id : tb_id;
                        uint32_t ovf_jmp = ovf_on_t ? t_jmp : e_jmp;
                        LirSlotId ovf_slot = ovf_on_t ? t_slot : e_slot;
                        LirSlotId ovf_src = ovf_on_t ? t_src : e_src;
                        uint8_t ovf_ty = ovf_on_t ? t_ty : e_ty;
                        int64_t ovf_delta = ovf_on_t ? t_delta : e_delta;
                        if (oth_id != 0 && oth_id != bi && pcnt[oth_id] == 1 &&
                            ovf_jmp < nb && ovf_jmp != bi && ovf_jmp != tb_id && ovf_jmp != eb_id) {
                            const LirBlock *ob = &f->blocks.items[oth_id];
                            if (ob->term.kind == LTERM_JMP && ob->term.target == ovf_jmp &&
                                ob->insts.len >= 2 && ob->insts.len <= 16) {
                                const LirInst *ost = &ob->insts.items[ob->insts.len - 1];
                                if (ost->op == LI_STORE && ost->ty == ovf_ty && ost->b != 0) {
                                    bool pure_ok = true;
                                    LirSlotId o_dslot = UINT32_MAX;
                                    for (uint32_t ii = 0; ii + 1 < ob->insts.len; ii++) {
                                        const LirInst *in = &ob->insts.items[ii];
                                        if (in->op == LI_SLOT_ADDR && in->slot < f->slots.len) {
                                            if (in->imm == 0 && in->dst == ost->a) o_dslot = in->slot;
                                        } else if (in->op == LI_CONST || in->op == LI_ADD ||
                                                   in->op == LI_SUB || in->op == LI_MUL ||
                                                   in->op == LI_SHL || in->op == LI_LSHR ||
                                                   in->op == LI_ASHR || in->op == LI_AND ||
                                                   in->op == LI_OR || in->op == LI_XOR ||
                                                   in->op == LI_ICMP ||
                                                   in->op == LI_SEXT || in->op == LI_ZEXT ||
                                                   in->op == LI_TRUNC) {
                                            /* pure non-trapping ALU */
                                        } else if (in->op == LI_LOAD) {
                                            /* Only allow loads from local stack slots or local-slot-derived addrs! */
                                            bool loc_addr = false;
                                            for (uint32_t jj = 0; jj < ii; jj++) {
                                                const LirInst *jn = &ob->insts.items[jj];
                                                if (jn->dst == in->a) {
                                                    if (jn->op == LI_SLOT_ADDR) loc_addr = true;
                                                    else if (jn->op == LI_ADD && jn->ty == LT_PTR) {
                                                        for (uint32_t kk = 0; kk < jj; kk++) {
                                                            const LirInst *kn = &ob->insts.items[kk];
                                                            if ((kn->dst == jn->a || kn->dst == jn->b) &&
                                                                kn->op == LI_SLOT_ADDR) {
                                                                loc_addr = true; break;
                                                            }
                                                        }
                                                    }
                                                    break;
                                                }
                                            }
                                            if (!loc_addr) { pure_ok = false; break; }
                                        } else {
                                            pure_ok = false; break;
                                        }
                                    }
                                    if (pure_ok && o_dslot == ovf_slot) {
                                        for (uint32_t ii = 0; ii + 1 < ob->insts.len; ii++)
                                            vec_push(arena, &bb->insts, ob->insts.items[ii]);
                                        LirVReg pure_v = ost->b;
                                        LirVReg dv = 0;
                                        bool ovf_wrap = ovf_on_t ? t_is_wrap : e_is_wrap;
                                        if (ovf_wrap) {
                                            dv = ++f->nvregs;
                                            vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = ovf_ty, .dst = dv, .imm = (uint64_t)ovf_delta }));
                                        } else if (ovf_on_t && ovf_delta == 1) {
                                            dv = ++f->nvregs;
                                            vec_push(arena, &bb->insts, ((LirInst){
                                                .op = LI_ZEXT, .ty = ovf_ty, .src_ty = LT_I8,
                                                .dst = dv, .a = bb->term.val,
                                            }));
                                        } else {
                                            LirVReg vk = ++f->nvregs;
                                            LirVReg vz = ++f->nvregs;
                                            vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = ovf_ty, .dst = vk, .imm = (uint64_t)ovf_delta }));
                                            vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = ovf_ty, .dst = vz, .imm = 0 }));
                                            uint32_t fa1 = f->call_args.len;
                                            vec_push(arena, &f->call_args, bb->term.val);
                                            vec_push(arena, &f->call_arg_tys, (uint8_t)LT_I8);
                                            dv = ++f->nvregs;
                                            vec_push(arena, &bb->insts, ((LirInst){
                                                .op = LI_SELECT, .ty = ovf_ty, .dst = dv,
                                                .a = ovf_on_t ? vk : vz, .b = ovf_on_t ? vz : vk,
                                                .first_arg = fa1, .nargs = 1,
                                            }));
                                        }
                                        LirVReg pa = ++f->nvregs;
                                        LirVReg bv = ++f->nvregs;
                                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ovf_src, .imm = 0 }));
                                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_LOAD, .ty = ovf_ty, .dst = bv, .a = pa }));
                                        LirVReg ov = ++f->nvregs;
                                        vec_push(arena, &bb->insts, ((LirInst){
                                            .op = ovf_wrap ? LI_ADD : LI_ADD_OVF, .ty = ovf_ty, .cond = ovf_wrap ? 0 : 1,
                                            .dst = ov, .a = bv, .b = dv,
                                            .file_id = ovf_file, .line = ovf_line,
                                        }));
                                        uint32_t fa2 = f->call_args.len;
                                        vec_push(arena, &f->call_args, bb->term.val);
                                        vec_push(arena, &f->call_arg_tys, (uint8_t)LT_I8);
                                        LirVReg res = ++f->nvregs;
                                        vec_push(arena, &bb->insts, ((LirInst){
                                            .op = LI_SELECT, .ty = ovf_ty, .dst = res,
                                            .a = ovf_on_t ? ov : pure_v, .b = ovf_on_t ? pure_v : ov,
                                            .first_arg = fa2, .nargs = 1,
                                        }));
                                        LirVReg da = ++f->nvregs;
                                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = da, .slot = ovf_slot, .imm = 0 }));
                                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_STORE, .ty = ovf_ty, .a = da, .b = res }));
                                        bb->term = (LirTerm){ .kind = LTERM_JMP, .target = ovf_jmp };
                                        f->blocks.items[tb_id].insts.len = 0;
                                        f->blocks.items[tb_id].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                                        f->blocks.items[eb_id].insts.len = 0;
                                        f->blocks.items[eb_id].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                    /* Also match pure short-circuit `||` into a bool slot:
                     * `store.i8 *s = cond; br cond ? join : else_bb;` where `else_bb` has
                     * pcnt == 1, only non-trapping pure ALU + local-slot/local-array loads,
                     * and ends with `store.i8 *s = v2; jmp join;`.
                     * Rewrites to branchless `res = LI_OR(cond, v2); store.i8 *s = res; jmp join;`. */
                    if (eb_id != 0 && eb_id != bi && eb_id != tb_id && pcnt[eb_id] == 1 &&
                        bb->insts.len >= 2) {
                        const LirInst *bst = &bb->insts.items[bb->insts.len - 1];
                        const LirBlock *eb = &f->blocks.items[eb_id];
                        if (bst->op == LI_STORE && bst->ty == LT_I8 && bst->b == bb->term.val &&
                            eb->term.kind == LTERM_JMP && eb->term.target == tb_id &&
                            eb->insts.len >= 2 && eb->insts.len <= 10) {
                            LirSlotId b_slot = UINT32_MAX;
                            for (int32_t k = (int32_t)bb->insts.len - 2; k >= 0; k--) {
                                const LirInst *kn = &bb->insts.items[k];
                                if (kn->dst == bst->a) {
                                    if (kn->op == LI_SLOT_ADDR && kn->imm == 0 && kn->slot < f->slots.len)
                                        b_slot = kn->slot;
                                    break;
                                }
                            }
                            const LirInst *est = &eb->insts.items[eb->insts.len - 1];
                            if (b_slot != UINT32_MAX && est->op == LI_STORE && est->ty == LT_I8 &&
                                est->b != 0) {
                                bool pure_ok = true;
                                LirSlotId e_dslot = UINT32_MAX;
                                for (uint32_t ii = 0; ii + 1 < eb->insts.len; ii++) {
                                    const LirInst *in = &eb->insts.items[ii];
                                    if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < f->slots.len) {
                                        if (in->dst == est->a) e_dslot = in->slot;
                                    } else if (in->op == LI_CONST || in->op == LI_ADD ||
                                               in->op == LI_SUB || in->op == LI_MUL ||
                                               in->op == LI_SHL) {
                                        /* pure non-trapping arithmetic */
                                    } else if (in->op == LI_LOAD &&
                                               (in->ty == LT_I8 || in->ty == LT_I64)) {
                                        /* Only allow loads from local stack slots or local-slot-derived addrs! */
                                        bool loc_addr = false;
                                        for (uint32_t jj = 0; jj < ii; jj++) {
                                            const LirInst *jn = &eb->insts.items[jj];
                                            if (jn->dst == in->a) {
                                                if (jn->op == LI_SLOT_ADDR) loc_addr = true;
                                                else if (jn->op == LI_ADD && jn->ty == LT_PTR) {
                                                    for (uint32_t kk = 0; kk < jj; kk++) {
                                                        const LirInst *kn = &eb->insts.items[kk];
                                                        if ((kn->dst == jn->a || kn->dst == jn->b) &&
                                                            kn->op == LI_SLOT_ADDR) {
                                                            loc_addr = true; break;
                                                        }
                                                    }
                                                }
                                                break;
                                            }
                                        }
                                        if (!loc_addr) { pure_ok = false; break; }
                                    } else {
                                        pure_ok = false; break;
                                    }
                                }
                                if (pure_ok && e_dslot == b_slot) {
                                    for (uint32_t ii = 0; ii + 1 < eb->insts.len; ii++)
                                        vec_push(arena, &bb->insts, eb->insts.items[ii]);
                                    LirVReg orv = ++f->nvregs;
                                    vec_push(arena, &bb->insts, ((LirInst){
                                        .op = LI_OR, .ty = LT_I8, .dst = orv,
                                        .a = bb->term.val, .b = est->b,
                                        .file_id = est->file_id, .line = est->line,
                                    }));
                                    LirVReg da = ++f->nvregs;
                                    vec_push(arena, &bb->insts, ((LirInst){
                                        .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = da, .slot = b_slot, .imm = 0,
                                    }));
                                    vec_push(arena, &bb->insts, ((LirInst){
                                        .op = LI_STORE, .ty = LT_I8, .a = da, .b = orv,
                                        .file_id = est->file_id, .line = est->line,
                                    }));
                                    bb->term = (LirTerm){ .kind = LTERM_JMP, .target = tb_id };
                                    f->blocks.items[eb_id].insts.len = 0;
                                    f->blocks.items[eb_id].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                                }
                            }
                        }
                    }
                    continue;
                }

                bool do_ovf_delta = (do_diamond && (t_has_ovf || e_has_ovf)) || single_t || single_e;
                if (do_diamond && do_ovf_delta) {
                    if (t_is_c || e_is_c || t_src != e_src ||
                        (t_ty != LT_I32 && t_ty != LT_I64))
                        continue;
                }

                LirSlotId dst_slot = single_e ? e_slot : t_slot;
                uint8_t st_ty = single_e ? e_ty : t_ty;
                uint32_t join_bb = single_t ? eb_id : (single_e ? tb_id : t_jmp);
                if (single_t) { e_delta = 0; }
                else if (single_e) { t_delta = 0; t_src = e_src; }

                /* Simplify boolean diamonds: select(icmp, 1, 0) -> icmp, select(icmp, 0, 1) -> !icmp! */
                LirVReg sel = 0;
                if (do_ovf_delta) {
                    LirVReg vt = ++f->nvregs;
                    LirVReg vf = ++f->nvregs;
                    vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = st_ty, .dst = vt, .imm = (uint64_t)t_delta }));
                    vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = st_ty, .dst = vf, .imm = (uint64_t)e_delta }));
                    uint32_t fa = f->call_args.len;
                    vec_push(arena, &f->call_args, bb->term.val);
                    vec_push(arena, &f->call_arg_tys, (uint8_t)LT_I8);
                    LirVReg dv = ++f->nvregs;
                    vec_push(arena, &bb->insts, ((LirInst){
                        .op = LI_SELECT, .ty = st_ty, .dst = dv, .a = vt, .b = vf,
                        .first_arg = fa, .nargs = 1,
                    }));
                    LirVReg pa = ++f->nvregs;
                    LirVReg bv = ++f->nvregs;
                    vec_push(arena, &bb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = t_src, .imm = 0 }));
                    vec_push(arena, &bb->insts, ((LirInst){ .op = LI_LOAD, .ty = st_ty, .dst = bv, .a = pa }));
                    bool use_wrap = (t_has_ovf ? t_is_wrap : true) && (e_has_ovf ? e_is_wrap : true);
                    sel = ++f->nvregs;
                    vec_push(arena, &bb->insts, ((LirInst){
                        .op = use_wrap ? LI_ADD : LI_ADD_OVF, .ty = st_ty, .cond = use_wrap ? 0 : 1,
                        .dst = sel, .a = bv, .b = dv,
                        .file_id = ovf_file, .line = ovf_line,
                    }));
                } else if (st_ty == LT_I8 && t_is_c && e_is_c &&
                    ((t_imm == 1 && e_imm == 0) || (t_imm == 0 && e_imm == 1)) &&
                    bb->insts.len > 0) {
                    const LirInst *ci = &bb->insts.items[bb->insts.len - 1];
                    if (ci->op == LI_ICMP && ci->dst == bb->term.val) {
                        if (t_imm == 1) {
                            sel = ci->dst;
                        } else if (ci->cond < 10) {
                            static const uint8_t inv_c[10] = {
                                LC_NE, LC_EQ, LC_SGE, LC_SGT, LC_SLE, LC_SLT,
                                LC_UGE, LC_UGT, LC_ULE, LC_ULT,
                            };
                            sel = ++f->nvregs;
                            vec_push(arena, &bb->insts, ((LirInst){
                                .op = LI_ICMP, .ty = LT_I8, .src_ty = ci->src_ty,
                                .cond = inv_c[ci->cond], .dst = sel, .a = ci->a, .b = ci->b,
                                .file_id = ci->file_id, .line = ci->line,
                            }));
                        }
                    }
                }
                if (!sel) {
                    LirVReg vt = 0, vf = 0;
                    if (t_is_c) {
                        vt = ++f->nvregs;
                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = st_ty, .dst = vt, .imm = t_imm }));
                    } else {
                        LirVReg pa = ++f->nvregs;
                        vt = ++f->nvregs;
                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = t_src, .imm = 0 }));
                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_LOAD, .ty = st_ty, .dst = vt, .a = pa }));
                    }
                    if (e_is_c) {
                        vf = ++f->nvregs;
                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_CONST, .ty = st_ty, .dst = vf, .imm = e_imm }));
                    } else {
                        LirVReg pa = ++f->nvregs;
                        vf = ++f->nvregs;
                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = e_src, .imm = 0 }));
                        vec_push(arena, &bb->insts, ((LirInst){ .op = LI_LOAD, .ty = st_ty, .dst = vf, .a = pa }));
                    }

                    uint32_t fa = f->call_args.len;
                    vec_push(arena, &f->call_args, bb->term.val);
                    vec_push(arena, &f->call_arg_tys, (uint8_t)LT_I8);
                    sel = ++f->nvregs;
                    vec_push(arena, &bb->insts, ((LirInst){
                        .op = LI_SELECT, .ty = st_ty, .dst = sel, .a = vt, .b = vf,
                        .first_arg = fa, .nargs = 1,
                    }));
                }
                LirVReg da = ++f->nvregs;
                vec_push(arena, &bb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = da, .slot = dst_slot, .imm = 0 }));
                vec_push(arena, &bb->insts, ((LirInst){ .op = LI_STORE, .ty = st_ty, .a = da, .b = sel }));
                bb->term = (LirTerm){ .kind = LTERM_JMP, .target = join_bb };

                if (do_diamond || single_t) {
                    f->blocks.items[tb_id].insts.len = 0;
                    f->blocks.items[tb_id].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                }
                if (do_diamond || single_e) {
                    f->blocks.items[eb_id].insts.len = 0;
                    f->blocks.items[eb_id].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                }
            }
            nv = f->nvregs;
            /* Merge single-predecessor JMP chains exposed by Pass 4g if-conversion so
             * Pass 5a/Pass 5 CSE immediately sees the unified straight-line loop body! */
            for (;;) {
                uint32_t *pc = arena_alloc(arena, (nb + 1) * sizeof *pc);
                memset(pc, 0, (nb + 1) * sizeof *pc);
                bool *rc = arena_alloc(arena, (nb + 1) * sizeof *rc);
                memset(rc, 0, (nb + 1) * sizeof *rc);
                uint32_t *rq = arena_alloc(arena, (nb + 1) * sizeof *rq);
                uint32_t rh = 0, rt = 0;
                if (nb > 0) { rc[0] = true; rq[rt++] = 0; }
                while (rh < rt) {
                    const LirTerm *t = &f->blocks.items[rq[rh++]].term;
                    if (t->kind == LTERM_JMP && t->target < nb) {
                        pc[t->target]++;
                        if (!rc[t->target]) { rc[t->target] = true; rq[rt++] = t->target; }
                    } else if (t->kind == LTERM_BR) {
                        if (t->target < nb) {
                            pc[t->target]++;
                            if (!rc[t->target]) { rc[t->target] = true; rq[rt++] = t->target; }
                        }
                        if (t->other < nb) {
                            pc[t->other]++;
                            if (!rc[t->other]) { rc[t->other] = true; rq[rt++] = t->other; }
                        }
                    }
                }
                bool merged = false;
                for (uint32_t bi = 0; bi < nb; bi++) {
                    if (!rc[bi]) continue;
                    LirBlock *a = &f->blocks.items[bi];
                    if (a->term.kind != LTERM_JMP) continue;
                    uint32_t nxt = a->term.target;
                    if (nxt == 0 || nxt == bi || nxt >= nb || pc[nxt] != 1) continue;
                    LirBlock *b = &f->blocks.items[nxt];
                    for (uint32_t ii = 0; ii < b->insts.len; ii++)
                        vec_push(arena, &a->insts, b->insts.items[ii]);
                    a->term = b->term;
                    b->insts.len = 0;
                    b->term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                    merged = true;
                    break;
                }
                if (!merged) break;
            }
        }
        break;
        }
    }
    *slot_ok_p = slot_ok;
    *v_def_slot_p = v_def_slot;
    *v_known_c_p = v_known_c;
    *v_known_v_p = v_known_v;
}
