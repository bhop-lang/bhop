/* LIR loop auto-vectorization passes (Passes 5c-pre, 5c, 5e, 5f):
 * canonical counted-loop invariant prover + vectorizer, scalar loop
 * auto-vectorizer, and signed i32 min/max SIMD reductions. */
#include "lir_opt_internal.h"

/* On the edge into the loop preheader, the private length slot must
 * contain the value actually compared with zero. */
static bool nonempty_length_edge(const LirBlock *guard, uint32_t target, uint32_t slot,
                                 const uint32_t *addr_slot, uint32_t nv)
{
    if (slot == UINT32_MAX || guard->term.kind != LTERM_BR ||
        guard->term.target != target || guard->term.other == target) return false;
    const LirInst *cmp = NULL;
    LirVReg value = 0;
    for (uint32_t i = 0; i < guard->insts.len; i++) {
        const LirInst *in = &guard->insts.items[i];
        if (in->op == LI_STORE && in->a <= nv && addr_slot[in->a] == slot)
            value = in->ty == LT_I64 ? in->b : 0;
        if (in->op == LI_LOAD && in->ty == LT_I64 && in->a <= nv && addr_slot[in->a] == slot)
            value = in->dst;
        if (in->dst == guard->term.val) cmp = in;
    }
    if (!cmp || cmp->op != LI_ICMP || cmp->src_ty != LT_I64 || !value) return false;
    LirVReg zero = 0;
    if (cmp->a == value && (cmp->cond == LC_UGT || cmp->cond == LC_NE)) zero = cmp->b;
    if (cmp->b == value && (cmp->cond == LC_ULT || cmp->cond == LC_NE)) zero = cmp->a;
    if (!zero) return false;
    for (uint32_t i = 0; i < guard->insts.len; i++) {
        const LirInst *in = &guard->insts.items[i];
        if (in->dst == zero) return in->op == LI_CONST && in->imm == 0;
    }
    return false;
}

void lir_opt_vec_counted_loops(Arena *arena, LirFunc *f, const bool *slot_ok, LirOptStats *stats)
{
    /* Pass 5c-pre: Canonical `for (i in 0..n)` 2-block counted-loop invariant prover + vectorizer.
     * Matches:
     *   pre  : i_slot = 0; [end_slot = len -_ovf 1]; goto body
     *   body : ...; if (i == end_incl) goto exit_bb else goto latch
     *   latch: i_slot = i +_ovf 1; goto body
     * Induction invariant: `0 <= i <= end_incl` on every entry to `body`, so:
     *   1. On the `latch` edge (`i != end_incl`), `i < end_incl <= UINT64_MAX`, so `i +_ovf 1`
     *      cannot overflow -> rewrite `LI_ADD_OVF` to `LI_ADD`.
     *   2. If `end_incl == len - 1` (via `LI_SUB_OVF(len, 1)` or `const end_c < UINT64_MAX`),
     *      then `i < len` in `body` -> eliminate redundant `LI_CHECK_BOUNDS(i, len)`.
     *   3. If `body` is a contiguous wrapping-integer reduction (`acc = acc +% xs[i]`),
     *      vectorize into a 4x-unrolled NEON loop + scalar tail! */
    {
        uint32_t orig_nb = f->blocks.len;
        uint32_t cur_nv = f->nvregs;
        uint32_t cur_nslots = f->slots.len;

        uint32_t *pcnt5c = arena_alloc(arena, (orig_nb + 1) * sizeof *pcnt5c);
        uint32_t *pred0 = arena_alloc(arena, (orig_nb + 1) * sizeof *pred0);
        uint32_t *pred1 = arena_alloc(arena, (orig_nb + 1) * sizeof *pred1);
        memset(pcnt5c, 0, (orig_nb + 1) * sizeof *pcnt5c);
        for (uint32_t bi = 0; bi < orig_nb; bi++) { pred0[bi] = UINT32_MAX; pred1[bi] = UINT32_MAX; }
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirTerm *t = &f->blocks.items[bi].term;
            uint32_t succs[2]; uint32_t ns = 0;
            if (t->kind == LTERM_JMP && t->target < orig_nb) succs[ns++] = t->target;
            else if (t->kind == LTERM_BR) {
                if (t->target < orig_nb) succs[ns++] = t->target;
                if (t->other < orig_nb && t->other != t->target) succs[ns++] = t->other;
            }
            for (uint32_t k = 0; k < ns; k++) {
                uint32_t s = succs[k];
                if (pcnt5c[s] == 0) pred0[s] = bi;
                else if (pcnt5c[s] == 1) pred1[s] = bi;
                pcnt5c[s]++;
            }
        }

        /* Reverse edges let the induction proof include every block on a
         * path back to the increment, including short-circuit predicates. */
        uint32_t *offset = arena_alloc(arena, (orig_nb + 1) * sizeof *offset);
        for (uint32_t b = 0; b < orig_nb; b++) offset[b + 1] = offset[b] + pcnt5c[b];
        uint32_t *cursor = arena_alloc(arena, orig_nb * sizeof *cursor);
        memcpy(cursor, offset, orig_nb * sizeof *cursor);
        uint32_t *pred = arena_alloc(arena, offset[orig_nb] * sizeof *pred);
        for (uint32_t b = 0; b < orig_nb; b++) {
            const LirTerm *t = &f->blocks.items[b].term;
            if (t->kind == LTERM_JMP || t->kind == LTERM_BR) pred[cursor[t->target]++] = b;
            if (t->kind == LTERM_BR && t->other != t->target) pred[cursor[t->other]++] = b;
        }
        uint32_t *region = arena_alloc(arena, orig_nb * sizeof *region);
        uint32_t *seen = arena_alloc(arena, orig_nb * sizeof *seen);

        uint32_t *v_use_bb = arena_alloc(arena, (cur_nv + 1) * sizeof *v_use_bb);
        for (uint32_t v = 0; v <= cur_nv; v++) v_use_bb[v] = UINT32_MAX;
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                LirVReg ops[2] = { in->a, in->b };
                for (int k = 0; k < 2; k++) {
                    if (ops[k] && ops[k] <= cur_nv) {
                        if (v_use_bb[ops[k]] == UINT32_MAX) v_use_bb[ops[k]] = bi;
                        else if (v_use_bb[ops[k]] != bi) v_use_bb[ops[k]] = UINT32_MAX - 1u;
                    }
                }
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= cur_nv) {
                            if (v_use_bb[av] == UINT32_MAX) v_use_bb[av] = bi;
                            else if (v_use_bb[av] != bi) v_use_bb[av] = UINT32_MAX - 1u;
                        }
                    }
                }
            }
            LirVReg tv[2] = { bb->term.val, bb->term.val2 };
            for (int k = 0; k < 2; k++) {
                if (tv[k] && tv[k] <= cur_nv) {
                    if (v_use_bb[tv[k]] == UINT32_MAX) v_use_bb[tv[k]] = bi;
                    else if (v_use_bb[tv[k]] != bi) v_use_bb[tv[k]] = UINT32_MAX - 1u;
                }
            }
        }

        uint32_t *lv_sa = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_sa);
        uint32_t *lv_ld = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_ld);
        uint32_t *lv_def = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_def);
        bool *lv_is_c = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_is_c);
        uint64_t *lv_cv = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_cv);
        bool *ls_stored = arena_alloc(arena, (cur_nslots + 1) * sizeof *ls_stored);
        bool *slot_ok5c = arena_alloc(arena, (cur_nslots + 1) * sizeof *slot_ok5c);
        for (uint32_t s = 0; s < cur_nslots; s++)
            slot_ok5c[s] = (f->slots.items[s].size > 0 && f->slots.items[s].size <= 8);
        uint32_t *v_sa5c = arena_alloc(arena, (cur_nv + 1) * sizeof *v_sa5c);
        for (uint32_t v = 0; v <= cur_nv; v++) v_sa5c[v] = UINT32_MAX;
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= cur_nv && in->slot < cur_nslots) {
                    if (in->imm != 0) slot_ok5c[in->slot] = false;
                    else v_sa5c[in->dst] = in->slot;
                }
            }
        }
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD) continue;
                if (in->op == LI_STORE) {
                    if (in->b && in->b <= cur_nv && v_sa5c[in->b] != UINT32_MAX) slot_ok5c[v_sa5c[in->b]] = false;
                    continue;
                }
                if (in->a && in->a <= cur_nv && v_sa5c[in->a] != UINT32_MAX) slot_ok5c[v_sa5c[in->a]] = false;
                if (in->b && in->b <= cur_nv && v_sa5c[in->b] != UINT32_MAX) slot_ok5c[v_sa5c[in->b]] = false;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= cur_nv && v_sa5c[av] != UINT32_MAX) slot_ok5c[v_sa5c[av]] = false;
                    }
                }
            }
        }

        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            LirBlock *body = &f->blocks.items[bi];
            if (!bi || pcnt5c[bi] != 2 || body->term.kind != LTERM_BR) continue;
            uint32_t latch_bi = UINT32_MAX, cont_bi = UINT32_MAX, pre_bi = UINT32_MAX;
            for (uint32_t k = offset[bi]; k < offset[bi + 1]; k++) {
                uint32_t lb = pred[k];
                if (lb == bi || pcnt5c[lb] != 1 || f->blocks.items[lb].term.kind != LTERM_JMP) continue;
                uint32_t cb = pred0[lb];
                const LirTerm *t = &f->blocks.items[cb].term;
                if (t->kind != LTERM_BR || t->other != lb || t->target == lb) continue;
                latch_bi = lb;
                cont_bi = cb;
                pre_bi = (lb == pred0[bi]) ? pred1[bi] : pred0[bi];
                if (cb == bi) break;
            }
            if (latch_bi == UINT32_MAX || pre_bi == bi || pre_bi == cont_bi) continue;
            LirBlock *cont = &f->blocks.items[cont_bi];
            LirBlock *latch = &f->blocks.items[latch_bi];
            uint32_t exit_bb = cont->term.target;
            if (exit_bb == bi || exit_bb == cont_bi) continue;
            bool split_body = cont_bi != bi;
            /* Earlier vectorization may have redirected edges or introduced
             * new register definitions since these predecessor tables were built. */
            if (split_body && f->blocks.len != orig_nb) continue;
            uint32_t nr = 1;
            region[0] = cont_bi;
            seen[cont_bi] = bi + 1;
            bool single_entry = true;
            for (uint32_t j = 0; j < nr && single_entry; j++) {
                uint32_t b = region[j];
                if (b == bi) continue;
                if (b == 0 || b == pre_bi || b == latch_bi) { single_entry = false; break; }
                for (uint32_t k = offset[b]; k < offset[b + 1]; k++) {
                    uint32_t from = pred[k];
                    if (seen[from] == bi + 1) continue;
                    seen[from] = bi + 1;
                    region[nr++] = from;
                }
            }
            if (!single_entry || seen[bi] != bi + 1) continue;

            /* Inspect latch: must ONLY do `i_slot = i_slot + 1` (LI_ADD or unsigned LI_ADD_OVF). */
            uint32_t l_i_slot = UINT32_MAX;
            uint32_t l_ovf_ii = UINT32_MAX;
            bool latch_ok = true;
            uint32_t l_nstores = 0;
            for (uint32_t ii = 0; ii < latch->insts.len; ii++) {
                const LirInst *in = &latch->insts.items[ii];
                if (in->dst && in->dst <= cur_nv) {
                    lv_sa[in->dst] = UINT32_MAX; lv_ld[in->dst] = UINT32_MAX;
                    lv_def[in->dst] = ii; lv_is_c[in->dst] = false;
                }
                if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < cur_nslots && slot_ok[in->slot]) {
                    if (in->dst && in->dst <= cur_nv) lv_sa[in->dst] = in->slot;
                } else if (in->op == LI_CONST) {
                    if (in->dst && in->dst <= cur_nv) { lv_is_c[in->dst] = true; lv_cv[in->dst] = in->imm; }
                } else if (in->op == LI_LOAD && in->ty == LT_I64 && in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                    if (in->dst && in->dst <= cur_nv) lv_ld[in->dst] = lv_sa[in->a];
                } else if ((in->op == LI_ADD || (in->op == LI_ADD_OVF && !in->cond)) && in->ty == LT_I64) {
                    /* checked below */
                } else if (in->op == LI_STORE && in->ty == LT_I64 && in->a && in->a <= cur_nv &&
                           lv_sa[in->a] != UINT32_MAX && in->b && in->b <= cur_nv && lv_def[in->b] < latch->insts.len) {
                    uint32_t st_s = lv_sa[in->a];
                    const LirInst *inc = &latch->insts.items[lv_def[in->b]];
                    if ((inc->op == LI_ADD || (inc->op == LI_ADD_OVF && !inc->cond)) && inc->ty == LT_I64 &&
                        inc->a <= cur_nv && inc->b <= cur_nv &&
                        ((lv_ld[inc->a] == st_s && lv_is_c[inc->b] && lv_cv[inc->b] == 1) ||
                         (lv_ld[inc->b] == st_s && lv_is_c[inc->a] && lv_cv[inc->a] == 1))) {
                        l_i_slot = st_s;
                        if (inc->op == LI_ADD_OVF) l_ovf_ii = lv_def[in->b];
                        l_nstores++;
                    } else {
                        latch_ok = false; break;
                    }
                } else {
                    latch_ok = false; break;
                }
            }
            if (!latch_ok || l_nstores != 1 || l_i_slot == UINT32_MAX) continue;

            /* Inspect body (and cont if 3-block): find `cond = (i == end_incl)` and check `i_slot` is unmodified. */
            uint32_t bn = body->insts.len;
            LirVReg cond_v = cont->term.val;
            if (!cond_v || cond_v > cur_nv) continue;
            memset(ls_stored, 0, cur_nslots * sizeof *ls_stored);
            for (uint32_t j = 0; j < nr; j++) {
                const LirBlock *part = &f->blocks.items[region[j]];
                for (uint32_t ii = 0; ii < part->insts.len; ii++) {
                    const LirInst *in = &part->insts.items[ii];
                    if (in->op == LI_STORE && in->a <= cur_nv && v_sa5c[in->a] != UINT32_MAX)
                        ls_stored[v_sa5c[in->a]] = true;
                    if (part != cont || !in->dst || in->dst > cur_nv) continue;
                    lv_def[in->dst] = ii;
                    lv_is_c[in->dst] = in->op == LI_CONST;
                    if (lv_is_c[in->dst]) lv_cv[in->dst] = in->imm;
                    lv_ld[in->dst] = in->op == LI_LOAD && in->ty == LT_I64 && in->a <= cur_nv
                                      ? v_sa5c[in->a] : UINT32_MAX;
                    if (lv_ld[in->dst] != UINT32_MAX && !slot_ok5c[lv_ld[in->dst]])
                        lv_ld[in->dst] = UINT32_MAX;
                }
            }
            if (!slot_ok5c[l_i_slot] || ls_stored[l_i_slot]) continue;
            ls_stored[l_i_slot] = true; /* written by the increment */
            uint32_t cmp_ii = lv_def[cond_v];
            if (cmp_ii >= cont->insts.len) continue;
            const LirInst *cmp = &cont->insts.items[cmp_ii];
            if (cmp->op != LI_ICMP || cmp->cond != LC_EQ || cmp->src_ty != LT_I64 ||
                !cmp->a || !cmp->b || cmp->a > cur_nv || cmp->b > cur_nv)
                continue;
            LirVReg b_endv = 0;
            if (lv_ld[cmp->a] == l_i_slot) b_endv = cmp->b;
            else if (lv_ld[cmp->b] == l_i_slot) b_endv = cmp->a;
            else continue;

            bool end_is_c = lv_is_c[b_endv];
            uint64_t end_c = end_is_c ? lv_cv[b_endv] : 0;
            uint32_t end_slot = end_is_c ? UINT32_MAX : lv_ld[b_endv];
            if (!end_is_c && (end_slot == UINT32_MAX || end_slot == l_i_slot || ls_stored[end_slot]))
                continue;

            /* Inspect preheader `pre_bi`: verify `i_slot` is initialized to a constant `init_c`
             * (0 for `0..n`, or `lo <= end_c` for `lo..=hi`), and check if `end_slot` was
             * computed as `LI_SUB_OVF(len, 1)` or stored with a hoisted constant `end_c`. */
            const LirBlock *pre = &f->blocks.items[pre_bi];
            bool pre_init_c = false;
            uint64_t init_c = 0;
            bool pre_init_zero = false;
            bool known_len_c = (end_is_c && end_c < UINT64_MAX);
            uint64_t len_c = known_len_c ? (end_c + 1u) : 0;
            uint32_t known_len_slot = UINT32_MAX;
            LirVReg length_value = 0;
            bool *pre_sc = arena_alloc(arena, (cur_nslots + 1) * sizeof *pre_sc);
            uint64_t *pre_sv = arena_alloc(arena, (cur_nslots + 1) * sizeof *pre_sv);
            memset(pre_sc, 0, (cur_nslots + 1) * sizeof *pre_sc);
            for (uint32_t ii = 0; ii < pre->insts.len; ii++) {
                const LirInst *in = &pre->insts.items[ii];
                if (in->dst && in->dst <= cur_nv) {
                    lv_sa[in->dst] = UINT32_MAX; lv_ld[in->dst] = UINT32_MAX;
                    lv_def[in->dst] = ii; lv_is_c[in->dst] = false;
                }
                if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < cur_nslots && slot_ok5c[in->slot]) {
                    if (in->dst && in->dst <= cur_nv) lv_sa[in->dst] = in->slot;
                } else if (in->op == LI_CONST) {
                    if (in->dst && in->dst <= cur_nv) { lv_is_c[in->dst] = true; lv_cv[in->dst] = in->imm; }
                } else if (in->op == LI_LOAD && in->ty == LT_I64 && in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                    if (in->dst && in->dst <= cur_nv) lv_ld[in->dst] = lv_sa[in->a];
                } else if (in->op == LI_STORE && in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                    uint32_t s = lv_sa[in->a];
                    if (in->b && in->b <= cur_nv && lv_is_c[in->b] && !ls_stored[s]) {
                        pre_sc[s] = true; pre_sv[s] = lv_cv[in->b];
                    } else {
                        pre_sc[s] = false;
                    }
                    if (s == l_i_slot) {
                        pre_init_c = (in->b && in->b <= cur_nv && lv_is_c[in->b]);
                        init_c = pre_init_c ? lv_cv[in->b] : 0;
                        pre_init_zero = (pre_init_c && init_c == 0);
                    } else if (!end_is_c && s == end_slot) {
                        known_len_c = false;
                        length_value = 0;
                        known_len_slot = UINT32_MAX;
                        if (in->b && in->b <= cur_nv && lv_is_c[in->b]) {
                            end_is_c = true;
                            end_c = lv_cv[in->b];
                            known_len_c = (end_c < UINT64_MAX);
                            len_c = known_len_c ? (end_c + 1u) : 0;
                        } else if (in->b && in->b <= cur_nv && lv_def[in->b] < pre->insts.len) {
                            const LirInst *sub = &pre->insts.items[lv_def[in->b]];
                            if (sub->dst == in->b && (sub->op == LI_SUB_OVF || sub->op == LI_SUB) && !sub->cond && sub->ty == LT_I64 &&
                                sub->a <= cur_nv && sub->b <= cur_nv &&
                                lv_is_c[sub->b] && lv_cv[sub->b] == 1) {
                                uint32_t source = lv_ld[sub->a];
                                /* The slot and its snapshot can only be equated while
                                 * the loaded value is still current. */
                                if (source != UINT32_MAX) {
                                    uint32_t at = lv_def[sub->a];
                                    if (at >= ii || pre->insts.items[at].dst != sub->a)
                                        source = UINT32_MAX;
                                    for (uint32_t j = at + 1; source != UINT32_MAX && j < ii; j++) {
                                        const LirInst *st = &pre->insts.items[j];
                                        if (st->op == LI_STORE && st->a <= cur_nv && v_sa5c[st->a] == source)
                                            source = UINT32_MAX;
                                    }
                                }
                                bool no_underflow = sub->op == LI_SUB_OVF ||
                                                    (lv_is_c[sub->a] && lv_cv[sub->a] != 0);
                                if (!no_underflow && source != UINT32_MAX && pcnt5c[pre_bi] == 1) {
                                    no_underflow = nonempty_length_edge(&f->blocks.items[pred0[pre_bi]],
                                                                        pre_bi, source, v_sa5c, cur_nv);
                                    for (uint32_t j = 0; j < lv_def[sub->a] && no_underflow; j++) {
                                        const LirInst *st = &pre->insts.items[j];
                                        if (st->op == LI_STORE && st->a <= cur_nv && v_sa5c[st->a] == source)
                                            no_underflow = false;
                                    }
                                }
                                if (no_underflow) {
                                    if (lv_is_c[sub->a] && lv_cv[sub->a] > 0) {
                                        known_len_c = true;
                                        len_c = lv_cv[sub->a];
                                    } else if (source != UINT32_MAX && !ls_stored[source]) {
                                        known_len_slot = source;
                                        length_value = sub->a;
                                    }
                                }
                            }
                        }
                    } else if (s == known_len_slot) {
                        known_len_slot = UINT32_MAX;
                    }
                }
            }
            /* 0b. 2D Column-Strided Pointer Strength Reduction:
             * In a canonical 2-block counted loop (`body` + `latch` incrementing `l_i_slot += 1`)
             * with `LTERM_JMP` preheader `pre_bi`, strength-reduce
             * `(&arr[0][0] + (k + C) * row_stride) + j * elem_sz` (where `j` is loop-invariant)
             * into a loop-carried pointer slot initialized in `pre_bi` and stepped by `+= row_stride`
             * in `latch` (eliminating per-iteration `madd` + `mov #stride` + scaled index!). */
            if (!split_body && pre->term.kind == LTERM_JMP && pre->term.target == bi) {
                uint32_t *c_sa = arena_alloc(arena, (cur_nv + 1) * sizeof *c_sa);
                uint32_t *c_ld = arena_alloc(arena, (cur_nv + 1) * sizeof *c_ld);
                bool *c_ic = arena_alloc(arena, (cur_nv + 1) * sizeof *c_ic);
                uint64_t *c_iv = arena_alloc(arena, (cur_nv + 1) * sizeof *c_iv);
                uint64_t *c_kadd = arena_alloc(arena, (cur_nv + 1) * sizeof *c_kadd);
                bool *c_isk = arena_alloc(arena, (cur_nv + 1) * sizeof *c_isk);
                uint64_t *c_rmul_kadd = arena_alloc(arena, (cur_nv + 1) * sizeof *c_rmul_kadd);
                uint64_t *c_rmul_st = arena_alloc(arena, (cur_nv + 1) * sizeof *c_rmul_st);
                uint32_t *c_rptr_arr = arena_alloc(arena, (cur_nv + 1) * sizeof *c_rptr_arr);
                uint64_t *c_rptr_kadd = arena_alloc(arena, (cur_nv + 1) * sizeof *c_rptr_kadd);
                uint64_t *c_rptr_st = arena_alloc(arena, (cur_nv + 1) * sizeof *c_rptr_st);
                uint32_t *c_coff_js = arena_alloc(arena, (cur_nv + 1) * sizeof *c_coff_js);
                uint64_t *c_coff_sz = arena_alloc(arena, (cur_nv + 1) * sizeof *c_coff_sz);
                for (uint32_t v = 0; v <= cur_nv; v++) {
                    c_sa[v] = UINT32_MAX; c_ld[v] = UINT32_MAX; c_ic[v] = false; c_iv[v] = 0;
                    c_kadd[v] = 0; c_isk[v] = false; c_rmul_kadd[v] = 0; c_rmul_st[v] = 0;
                    c_rptr_arr[v] = UINT32_MAX; c_rptr_kadd[v] = 0; c_rptr_st[v] = 0;
                    c_coff_js[v] = UINT32_MAX; c_coff_sz[v] = 0;
                }
                uint32_t sr_ii = UINT32_MAX;
                uint32_t sr_arr = UINT32_MAX, sr_js = UINT32_MAX;
                uint64_t sr_kadd = 0, sr_stride = 0, sr_esz = 0;
                for (uint32_t ii = 0; ii < bn; ii++) {
                    const LirInst *in = &body->insts.items[ii];
                    if (!in->dst || in->dst > cur_nv) continue;
                    if (in->op == LI_CONST) { c_ic[in->dst] = true; c_iv[in->dst] = in->imm; }
                    else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < cur_nslots) {
                        c_sa[in->dst] = in->slot;
                    } else if (in->op == LI_LOAD && in->ty == LT_I64 &&
                               in->a && in->a <= cur_nv && c_sa[in->a] != UINT32_MAX &&
                               slot_ok5c[c_sa[in->a]]) {
                        c_ld[in->dst] = c_sa[in->a];
                        if (c_sa[in->a] == l_i_slot) { c_isk[in->dst] = true; c_kadd[in->dst] = 0; }
                    } else if (in->op == LI_ADD && in->ty == LT_I64 &&
                               in->a && in->a <= cur_nv && in->b && in->b <= cur_nv) {
                        if (c_isk[in->a] && c_ic[in->b]) { c_isk[in->dst] = true; c_kadd[in->dst] = c_kadd[in->a] + c_iv[in->b]; }
                        else if (c_isk[in->b] && c_ic[in->a]) { c_isk[in->dst] = true; c_kadd[in->dst] = c_kadd[in->b] + c_iv[in->a]; }
                    } else if (in->op == LI_MUL && in->ty == LT_I64 &&
                               in->a && in->a <= cur_nv && in->b && in->b <= cur_nv) {
                        if (c_isk[in->a] && c_ic[in->b] && c_iv[in->b] >= 16 && c_iv[in->b] <= 4095) {
                            c_rmul_kadd[in->dst] = c_kadd[in->a]; c_rmul_st[in->dst] = c_iv[in->b];
                        } else if (c_isk[in->b] && c_ic[in->a] && c_iv[in->a] >= 16 && c_iv[in->a] <= 4095) {
                            c_rmul_kadd[in->dst] = c_kadd[in->b]; c_rmul_st[in->dst] = c_iv[in->a];
                        } else if (c_ld[in->a] != UINT32_MAX && !ls_stored[c_ld[in->a]] && c_ld[in->a] != l_i_slot &&
                                   c_ic[in->b] && c_iv[in->b] > 0 && c_iv[in->b] <= 16) {
                            c_coff_js[in->dst] = c_ld[in->a]; c_coff_sz[in->dst] = c_iv[in->b];
                        } else if (c_ld[in->b] != UINT32_MAX && !ls_stored[c_ld[in->b]] && c_ld[in->b] != l_i_slot &&
                                   c_ic[in->a] && c_iv[in->a] > 0 && c_iv[in->a] <= 16) {
                            c_coff_js[in->dst] = c_ld[in->b]; c_coff_sz[in->dst] = c_iv[in->a];
                        }
                    } else if (in->op == LI_SHL && in->ty == LT_I64 &&
                               in->a && in->a <= cur_nv && in->b && in->b <= cur_nv &&
                               c_ld[in->a] != UINT32_MAX && !ls_stored[c_ld[in->a]] && c_ld[in->a] != l_i_slot &&
                               c_ic[in->b] && c_iv[in->b] >= 1 && c_iv[in->b] <= 4) {
                        c_coff_js[in->dst] = c_ld[in->a]; c_coff_sz[in->dst] = 1ULL << c_iv[in->b];
                    } else if (in->op == LI_ADD && in->ty == LT_PTR &&
                               in->a && in->a <= cur_nv && in->b && in->b <= cur_nv) {
                        if (c_sa[in->a] != UINT32_MAX && c_rmul_st[in->b] > 0) {
                            c_rptr_arr[in->dst] = c_sa[in->a]; c_rptr_kadd[in->dst] = c_rmul_kadd[in->b]; c_rptr_st[in->dst] = c_rmul_st[in->b];
                        } else if (c_sa[in->b] != UINT32_MAX && c_rmul_st[in->a] > 0) {
                            c_rptr_arr[in->dst] = c_sa[in->b]; c_rptr_kadd[in->dst] = c_rmul_kadd[in->a]; c_rptr_st[in->dst] = c_rmul_st[in->a];
                        } else if (sr_ii == UINT32_MAX) {
                            if (c_rptr_arr[in->a] != UINT32_MAX && c_coff_js[in->b] != UINT32_MAX) {
                                sr_ii = ii; sr_arr = c_rptr_arr[in->a]; sr_kadd = c_rptr_kadd[in->a];
                                sr_stride = c_rptr_st[in->a]; sr_js = c_coff_js[in->b]; sr_esz = c_coff_sz[in->b];
                            } else if (c_rptr_arr[in->b] != UINT32_MAX && c_coff_js[in->a] != UINT32_MAX) {
                                sr_ii = ii; sr_arr = c_rptr_arr[in->b]; sr_kadd = c_rptr_kadd[in->b];
                                sr_stride = c_rptr_st[in->b]; sr_js = c_coff_js[in->a]; sr_esz = c_coff_sz[in->a];
                            }
                        }
                    }
                }
                if (sr_ii != UINT32_MAX) {
                    LirSlotId cp_s = f->slots.len;
                    vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
                    LirBlock *pre_m = &f->blocks.items[pre_bi];
                    LirVReg pk = ++f->nvregs, vk = ++f->nvregs;
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pk, .slot = l_i_slot }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vk, .a = pk }));
                    if (sr_kadd > 0) {
                        LirVReg cka = ++f->nvregs, vk2 = ++f->nvregs;
                        vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cka, .imm = sr_kadd }));
                        vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vk2, .a = vk, .b = cka }));
                        vk = vk2;
                    }
                    LirVReg cst = ++f->nvregs, vro = ++f->nvregs, parr = ++f->nvregs, vrp = ++f->nvregs;
                    LirVReg pj = ++f->nvregs, vj = ++f->nvregs, ces = ++f->nvregs, vco = ++f->nvregs;
                    LirVReg vep = ++f->nvregs, pcp = ++f->nvregs;
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cst, .imm = sr_stride }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = vro, .a = vk, .b = cst }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = parr, .slot = sr_arr }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vrp, .a = parr, .b = vro }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pj, .slot = sr_js }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vj, .a = pj }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ces, .imm = sr_esz }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = vco, .a = vj, .b = ces }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vep, .a = vrp, .b = vco }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pcp, .slot = cp_s }));
                    vec_push(arena, &pre_m->insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = pcp, .b = vep }));

                    /* Replace `elem_ptr` in `body` with `LI_LOAD(cp_s)`. */
                    LirVReg orig_dst = body->insts.items[sr_ii].dst;
                    uint32_t fl_id = body->insts.items[sr_ii].file_id, ln = body->insts.items[sr_ii].line;
                    Vec(LirInst) bout = { 0 };
                    for (uint32_t ii = 0; ii < bn; ii++) {
                        if (ii == sr_ii) {
                            LirVReg pcp2 = ++f->nvregs;
                            vec_push(arena, &bout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pcp2, .slot = cp_s, .file_id = fl_id, .line = ln }));
                            vec_push(arena, &bout, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = orig_dst, .a = pcp2, .file_id = fl_id, .line = ln }));
                        } else {
                            vec_push(arena, &bout, body->insts.items[ii]);
                        }
                    }
                    body->insts.items = bout.items;
                    body->insts.len = bout.len;
                    body->insts.cap = bout.cap;
                    bn = bout.len;

                    /* Step `cp_s += sr_stride` in `latch`. */
                    LirVReg lp1 = ++f->nvregs, lv1 = ++f->nvregs, lc1 = ++f->nvregs, lv2 = ++f->nvregs;
                    vec_push(arena, &latch->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lp1, .slot = cp_s }));
                    vec_push(arena, &latch->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lv1, .a = lp1 }));
                    vec_push(arena, &latch->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lc1, .imm = sr_stride }));
                    vec_push(arena, &latch->insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = lv2, .a = lv1, .b = lc1 }));
                    vec_push(arena, &latch->insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = lp1, .b = lv2 }));
                    continue;
                }
            }
            if (!pre_init_zero && !(pre_init_c && end_is_c && init_c <= end_c)) continue;

            /* Also find an equivalent slot for `known_len_slot` stored with the exact same vreg in
             * `pred0[pre_bi]` (e.g. `for (i in 0..xs.len())` copies `xs.len` into `range.hi`),
             * or proved equal by a guarding `a.len == b.len` / `a.len != b.len` branch in `pred0[pred0[pre_bi]]`
             * (e.g. `if (a.len() != b.len()) return false; for (i in 0..a.len()) { a[i] ... b[i] }`). */
            uint32_t alt_len_slot = UINT32_MAX;
            uint32_t alt_len_slot2 = UINT32_MAX;
            if (known_len_slot != UINT32_MAX && pcnt5c[pre_bi] == 1 && pred0[pre_bi] < orig_nb) {
                uint32_t gp_bi = pred0[pre_bi];
                const LirBlock *gp = &f->blocks.items[gp_bi];
                LirVReg klen_val = 0;
                for (uint32_t gi = 0; gi < gp->insts.len; gi++) {
                    const LirInst *gin = &gp->insts.items[gi];
                    if (gin->dst && gin->dst <= cur_nv) lv_sa[gin->dst] = UINT32_MAX;
                    if (gin->op == LI_SLOT_ADDR && gin->imm == 0 && gin->slot < cur_nslots && slot_ok[gin->slot]) {
                        if (gin->dst && gin->dst <= cur_nv) lv_sa[gin->dst] = gin->slot;
                    } else if (gin->op == LI_STORE && gin->a && gin->a <= cur_nv &&
                               lv_sa[gin->a] == known_len_slot) {
                        klen_val = gin->b;
                    }
                }
                if (klen_val) {
                    for (uint32_t gi = 0; gi < gp->insts.len; gi++) {
                        const LirInst *gin = &gp->insts.items[gi];
                        if (gin->op == LI_STORE && gin->a && gin->a <= cur_nv &&
                            lv_sa[gin->a] != UINT32_MAX && lv_sa[gin->a] != known_len_slot &&
                            !ls_stored[lv_sa[gin->a]] && gin->b == klen_val) {
                            alt_len_slot = lv_sa[gin->a];
                            break;
                        }
                    }
                }
                /* Check `pred0[gp_bi]` for a guarding `len_a == len_b` / `len_a != len_b` branch. */
                if (pcnt5c[gp_bi] == 1 && pred0[gp_bi] < orig_nb) {
                    const LirBlock *gp2 = &f->blocks.items[pred0[gp_bi]];
                    if (gp2->term.kind == LTERM_BR && gp2->term.val && gp2->term.val <= cur_nv) {
                        for (uint32_t gi = 0; gi < gp2->insts.len; gi++) {
                            const LirInst *gin = &gp2->insts.items[gi];
                            if (gin->dst && gin->dst <= cur_nv) { lv_sa[gin->dst] = UINT32_MAX; lv_ld[gin->dst] = UINT32_MAX; }
                            if (gin->op == LI_SLOT_ADDR && gin->imm == 0 && gin->slot < cur_nslots && slot_ok[gin->slot]) {
                                if (gin->dst && gin->dst <= cur_nv) lv_sa[gin->dst] = gin->slot;
                            } else if (gin->op == LI_LOAD && gin->a && gin->a <= cur_nv && lv_sa[gin->a] != UINT32_MAX) {
                                if (gin->dst && gin->dst <= cur_nv) lv_ld[gin->dst] = lv_sa[gin->a];
                            } else if (gin->dst == gp2->term.val && gin->op == LI_ICMP && gin->src_ty == LT_I64 &&
                                       gin->a && gin->b && gin->a <= cur_nv && gin->b <= cur_nv &&
                                       ((gin->cond == LC_EQ && gp2->term.target == gp_bi) ||
                                        (gin->cond == LC_NE && gp2->term.other == gp_bi))) {
                                uint32_t sa = lv_ld[gin->a], sb = lv_ld[gin->b];
                                if ((sa == known_len_slot || (alt_len_slot != UINT32_MAX && sa == alt_len_slot)) &&
                                    sb != UINT32_MAX && !ls_stored[sb])
                                    alt_len_slot2 = sb;
                                else if ((sb == known_len_slot || (alt_len_slot != UINT32_MAX && sb == alt_len_slot)) &&
                                         sa != UINT32_MAX && !ls_stored[sa])
                                    alt_len_slot2 = sa;
                            }
                        }
                    }
                }
            }

            /* LICM can save the very same length SSA value in the
             * preheader for indexed accesses. Track its final stored copy. */
            uint32_t saved_len = UINT32_MAX;
            if (known_len_slot != UINT32_MAX && length_value) {
                for (uint32_t i = 0; i < pre->insts.len; i++) {
                    const LirInst *in = &pre->insts.items[i];
                    if (in->op != LI_STORE || in->a > cur_nv) continue;
                    uint32_t slot = v_sa5c[in->a];
                    if (slot != UINT32_MAX && slot_ok5c[slot] && !ls_stored[slot] &&
                        slot != l_i_slot && in->ty == LT_I64 && in->b == length_value)
                        saved_len = slot;
                    else if (slot == saved_len) saved_len = UINT32_MAX;
                }
            }

            /* 1. Proven induction invariant `0 <= i <= end_incl`: eliminate `LI_ADD_OVF` in latch! */
            if (l_ovf_ii != UINT32_MAX) {
                latch->insts.items[l_ovf_ii].op = LI_ADD;
                latch->insts.items[l_ovf_ii].cond = 0;
                if (stats) stats->ovf_eliminated++;
            }

            /* Re-populate body maps (preheader scan overwrote lv_*). */
            for (uint32_t ii = 0; ii < bn; ii++) {
                const LirInst *in = &body->insts.items[ii];
                if (in->dst && in->dst <= cur_nv) {
                    lv_sa[in->dst] = UINT32_MAX; lv_ld[in->dst] = UINT32_MAX;
                    lv_def[in->dst] = ii; lv_is_c[in->dst] = false;
                }
                if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < cur_nslots && slot_ok5c[in->slot]) {
                    if (in->dst && in->dst <= cur_nv) lv_sa[in->dst] = in->slot;
                } else if (in->op == LI_CONST) {
                    if (in->dst && in->dst <= cur_nv) { lv_is_c[in->dst] = true; lv_cv[in->dst] = in->imm; }
                } else if (in->op == LI_LOAD && in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                    if (in->dst && in->dst <= cur_nv) lv_ld[in->dst] = lv_sa[in->a];
                }
            }

            /* 2. Proven `i < len`: eliminate redundant `LI_CHECK_BOUNDS(i, len)` in body! */
            if (known_len_c || known_len_slot != UINT32_MAX) {
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bn; ii++) {
                    LirInst in = body->insts.items[ii];
                    if (in.op == LI_CHECK_BOUNDS && in.a && in.b && in.a <= cur_nv && in.b <= cur_nv &&
                        lv_ld[in.a] == l_i_slot) {
                        bool bnd_ok = (known_len_c && lv_is_c[in.b] && lv_cv[in.b] >= len_c) ||
                                      (known_len_c && lv_ld[in.b] != UINT32_MAX && pre_sc[lv_ld[in.b]] &&
                                       pre_sv[lv_ld[in.b]] >= len_c) ||
                                      (known_len_slot != UINT32_MAX && lv_ld[in.b] == known_len_slot) ||
                                      (alt_len_slot != UINT32_MAX && lv_ld[in.b] == alt_len_slot) ||
                                      (alt_len_slot2 != UINT32_MAX && lv_ld[in.b] == alt_len_slot2) ||
                                      (saved_len != UINT32_MAX && lv_ld[in.b] == saved_len);
                        if (bnd_ok) {
                            if (stats) stats->bounds_eliminated++;
                            continue;
                        }
                    }
                    body->insts.items[out_n++] = in;
                }
                body->insts.len = out_n;
                bn = out_n;
            }

            /* 3. Check if `body` is a clean contiguous wrapping-integer reduction (`acc = acc +% xs[i]`)
             * OR a contiguous signed i32 min/max-add update (`a[i] = min/max(a[i], via +_ovf b[i])`). */
            if (split_body || bn < 6 || bn > 64) continue;
            bool red_ok = true;
            uint32_t n_slot_st = 0, n_mem_st = 0, n_mem_ld = 0;
            uint32_t acc_st_ii = UINT32_MAX, mem_ld_ii = UINT32_MAX, mem_st_ii = UINT32_MAX;
            uint32_t mem_ld_iis[2] = { UINT32_MAX, UINT32_MAX };
            for (uint32_t ii = 0; ii < bn; ii++) {
                const LirInst *in = &body->insts.items[ii];
                if (in->dst && in->dst <= cur_nv) {
                    lv_sa[in->dst] = UINT32_MAX; lv_ld[in->dst] = UINT32_MAX;
                    lv_def[in->dst] = ii; lv_is_c[in->dst] = false;
                    if (v_use_bb[in->dst] != UINT32_MAX && v_use_bb[in->dst] != bi) { red_ok = false; break; }
                }
                if (in->op == LI_SLOT_ADDR) {
                    if (in->imm == 0 && in->slot < cur_nslots && slot_ok5c[in->slot] &&
                        in->dst && in->dst <= cur_nv)
                        lv_sa[in->dst] = in->slot;
                } else if (in->op == LI_CONST) {
                    if (in->dst && in->dst <= cur_nv) { lv_is_c[in->dst] = true; lv_cv[in->dst] = in->imm; }
                } else if (in->op == LI_LOAD) {
                    if (in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                        if (in->dst && in->dst <= cur_nv) lv_ld[in->dst] = lv_sa[in->a];
                    } else {
                        if (n_mem_ld < 2) mem_ld_iis[n_mem_ld] = ii;
                        mem_ld_ii = ii;
                        n_mem_ld++;
                    }
                } else if (in->op == LI_STORE) {
                    if (in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                        acc_st_ii = ii;
                        n_slot_st++;
                    } else {
                        mem_st_ii = ii;
                        n_mem_st++;
                    }
                } else if (in->op == LI_ADD || in->op == LI_MUL || in->op == LI_SHL ||
                           in->op == LI_ICMP || in->op == LI_SELECT || in->op == LI_ZEXT ||
                           (in->op == LI_ADD_OVF && in->cond == 1 && in->ty == LT_I32)) {
                    /* allowed */
                } else {
                    red_ok = false; break;
                }
            }
            /* 3a. Contiguous signed i32 min/max-add update (`a[i] = min/max(a[i], via +_ovf b[i])`),
             * e.g. Floyd-Warshall `dist[i][j] = min(dist[i][j], via + dist[k][j])`.
             * Vectorizes 2x-unrolled (8x i32/iter) using `ADD.4S + SQADD.4S + CMEQ + UMINV` for
             * exact signed-overflow trap detection and `SMIN.4S`/`SMAX.4S`. */
            if (pre_init_zero && red_ok && n_slot_st == 0 && n_mem_st == 1 && n_mem_ld == 2) {
                const LirInst *mst = &body->insts.items[mem_st_ii];
                const LirInst *ld0 = &body->insts.items[mem_ld_iis[0]];
                const LirInst *ld1 = &body->insts.items[mem_ld_iis[1]];
                if (mst->ty == LT_I32 && ld0->ty == LT_I32 && ld1->ty == LT_I32 &&
                    mst->b && mst->b <= cur_nv && lv_def[mst->b] < bn) {
                    const LirInst *sel = &body->insts.items[lv_def[mst->b]];
                    const LirInst *lda = (mst->a == ld0->a) ? ld0 : (mst->a == ld1->a ? ld1 : NULL);
                    const LirInst *ldb = (lda == ld0) ? ld1 : (lda == ld1 ? ld0 : NULL);
                    if (lda && ldb && sel->op == LI_SELECT && sel->ty == LT_I32 && sel->nargs == 1) {
                        LirVReg cv = f->call_args.items[sel->first_arg];
                        if (cv && cv <= cur_nv && lv_def[cv] < bn) {
                            const LirInst *ci = &body->insts.items[lv_def[cv]];
                            uint8_t vminmax = 255;
                            LirVReg sum_v = 0;
                            if (ci->op == LI_ICMP && ci->src_ty == LT_I32 &&
                                sel->a == lda->dst && ci->a == lda->dst && ci->b == sel->b) {
                                if (ci->cond == LC_SLT) { vminmax = LI_VSMIN; sum_v = sel->b; }
                                else if (ci->cond == LC_SGT) { vminmax = LI_VSMAX; sum_v = sel->b; }
                            } else if (ci->op == LI_ICMP && ci->src_ty == LT_I32 &&
                                       sel->b == lda->dst && ci->b == lda->dst && ci->a == sel->a) {
                                if (ci->cond == LC_SLT) { vminmax = LI_VSMIN; sum_v = sel->a; }
                                else if (ci->cond == LC_SGT) { vminmax = LI_VSMAX; sum_v = sel->a; }
                            }
                            if (vminmax != 255 && sum_v && sum_v <= cur_nv && lv_def[sum_v] < bn) {
                                const LirInst *add_in = &body->insts.items[lv_def[sum_v]];
                                uint32_t via_slot = UINT32_MAX;
                                bool add_is_ovf = (add_in->op == LI_ADD_OVF && add_in->cond == 1);
                                if ((add_is_ovf || add_in->op == LI_ADD) && add_in->ty == LT_I32) {
                                    if (add_in->b == ldb->dst && add_in->a && add_in->a <= cur_nv &&
                                        lv_ld[add_in->a] != UINT32_MAX && !ls_stored[lv_ld[add_in->a]])
                                        via_slot = lv_ld[add_in->a];
                                    else if (add_in->a == ldb->dst && add_in->b && add_in->b <= cur_nv &&
                                             lv_ld[add_in->b] != UINT32_MAX && !ls_stored[lv_ld[add_in->b]])
                                        via_slot = lv_ld[add_in->b];
                                }
                                uint32_t ps_a = UINT32_MAX, ps_b = UINT32_MAX;
                                if (via_slot != UINT32_MAX) {
                                    const LirInst *lds[2] = { lda, ldb };
                                    uint32_t *pss[2] = { &ps_a, &ps_b };
                                    for (int w = 0; w < 2; w++) {
                                        if (lds[w]->a && lds[w]->a <= cur_nv && lv_def[lds[w]->a] < bn) {
                                            const LirInst *ai = &body->insts.items[lv_def[lds[w]->a]];
                                            if (ai->op == LI_ADD && ai->a && ai->b && ai->a <= cur_nv && ai->b <= cur_nv) {
                                                for (int ord = 0; ord < 2; ord++) {
                                                    LirVReg pv = ord == 0 ? ai->a : ai->b;
                                                    LirVReg ov = ord == 0 ? ai->b : ai->a;
                                                    uint32_t ps = lv_ld[pv];
                                                    if (ps == UINT32_MAX || ls_stored[ps]) continue;
                                                    if (lv_def[ov] < bn) {
                                                        const LirInst *oi = &body->insts.items[lv_def[ov]];
                                                        bool ok4 = (oi->op == LI_MUL && oi->a <= cur_nv && oi->b <= cur_nv &&
                                                                    ((lv_ld[oi->a] == l_i_slot && lv_is_c[oi->b] && lv_cv[oi->b] == 4) ||
                                                                     (lv_ld[oi->b] == l_i_slot && lv_is_c[oi->a] && lv_cv[oi->a] == 4))) ||
                                                                   (oi->op == LI_SHL && oi->a <= cur_nv && lv_ld[oi->a] == l_i_slot &&
                                                                    oi->b <= cur_nv && lv_is_c[oi->b] && lv_cv[oi->b] == 2);
                                                        if (ok4) { *pss[w] = ps; break; }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                                if (ps_a != UINT32_MAX && ps_b != UINT32_MAX &&
                                    ps_a != l_i_slot && ps_b != l_i_slot && via_slot != l_i_slot) {
                                    uint32_t fl_id = add_in->file_id, ln = add_in->line;
                                    LirBlock scalar_blk = { 0 };
                                    for (uint32_t ii = 0; ii < bn; ii++)
                                        vec_push(arena, &scalar_blk.insts, body->insts.items[ii]);
                                    scalar_blk.term = body->term;

                                    LirSlotId lim_s = f->slots.len;
                                    vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
                                    LirSlotId vvia_s = f->slots.len;
                                    vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16 }));

                                    uint32_t b_alias = f->blocks.len;
                                    uint32_t b_init  = b_alias + 1;
                                    uint32_t b_loop  = b_alias + 2;
                                    uint32_t b_tail  = b_alias + 3;
                                    uint32_t b_scal  = b_alias + 4;
                                    LirBlock *lb = &f->blocks.items[latch_bi];
                                    lb->term.target = b_scal;

                                    /* entry_blk: if (len >= 8) goto b_alias else goto b_scal */
                                    LirBlock entry_blk = { 0 };
                                    LirVReg vl = 0;
                                    if (known_len_c) {
                                        vl = ++f->nvregs;
                                        vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vl, .imm = len_c }));
                                    } else {
                                        LirVReg ep = ++f->nvregs, ev = ++f->nvregs, c1 = ++f->nvregs;
                                        vl = ++f->nvregs;
                                        vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ep, .slot = end_slot }));
                                        vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ev, .a = ep }));
                                        vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c1, .imm = 1 }));
                                        vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vl, .a = ev, .b = c1 }));
                                    }
                                    LirVReg c8 = ++f->nvregs, ok_len = ++f->nvregs;
                                    vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c8, .imm = 8 }));
                                    vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = ok_len, .a = vl, .b = c8 }));
                                    entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = ok_len, .target = b_alias, .other = b_scal };

                                    /* alias_blk: safe if `ps_a == ps_b` OR `(ps_a - ps_b >= len*4 && ps_b - ps_a >= len*4)` */
                                    LirBlock alias_blk = { 0 };
                                    LirVReg pa = ++f->nvregs, va = ++f->nvregs, pb = ++f->nvregs, vb = ++f->nvregs;
                                    LirVReg eq_ab = ++f->nvregs, d1 = ++f->nvregs, d2 = ++f->nvregs;
                                    LirVReg cbytes = ++f->nvregs, c4 = ++f->nvregs, vl2 = 0;
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ps_a }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = va, .a = pa }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pb, .slot = ps_b }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vb, .a = pb }));
                                    if (known_len_c) {
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cbytes, .imm = len_c * 4u }));
                                    } else {
                                        LirVReg ep = ++f->nvregs, ev = ++f->nvregs, c1 = ++f->nvregs;
                                        vl2 = ++f->nvregs;
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ep, .slot = end_slot }));
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ev, .a = ep }));
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c1, .imm = 1 }));
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vl2, .a = ev, .b = c1 }));
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c4, .imm = 4 }));
                                        vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = cbytes, .a = vl2, .b = c4 }));
                                    }
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_EQ, .dst = eq_ab, .a = va, .b = vb }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = d1, .a = va, .b = vb }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = d2, .a = vb, .b = va }));
                                    LirVReg g1 = ++f->nvregs, g2 = ++f->nvregs, disj = ++f->nvregs, safe_ab = ++f->nvregs;
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = g1, .a = d1, .b = cbytes }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = g2, .a = d2, .b = cbytes }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_AND, .ty = LT_I8, .dst = disj, .a = g1, .b = g2 }));
                                    vec_push(arena, &alias_blk.insts, ((LirInst){ .op = LI_OR, .ty = LT_I8, .dst = safe_ab, .a = eq_ab, .b = disj }));
                                    alias_blk.term = (LirTerm){ .kind = LTERM_BR, .val = safe_ab, .target = b_init, .other = b_scal };

                                    /* init_blk: lim = len & ~7; vvia = dup.4s(via); goto b_loop */
                                    LirBlock init_blk = { 0 };
                                    LirVReg vlim = ++f->nvregs;
                                    if (known_len_c) {
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vlim, .imm = len_c & ~7ULL }));
                                    } else {
                                        LirVReg ep = ++f->nvregs, ev = ++f->nvregs, c1 = ++f->nvregs, vlen = ++f->nvregs, cm = ++f->nvregs;
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ep, .slot = end_slot }));
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ev, .a = ep }));
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c1, .imm = 1 }));
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vlen, .a = ev, .b = c1 }));
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cm, .imm = ~7ULL }));
                                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_AND, .ty = LT_I64, .dst = vlim, .a = vlen, .b = cm }));
                                    }
                                    LirVReg plim = ++f->nvregs, pvia = ++f->nvregs, vvia_sc = ++f->nvregs, vvia_q = ++f->nvregs, pvvia = ++f->nvregs;
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = plim, .slot = lim_s }));
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = plim, .b = vlim }));
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pvia, .slot = via_slot }));
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = vvia_sc, .a = pvia }));
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = LT_I32, .dst = vvia_q, .a = vvia_sc }));
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pvvia, .slot = vvia_s }));
                                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = pvvia, .b = vvia_q }));
                                    init_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_loop };

                                    /* loop_blk: 2x-unrolled 8xi32/iter NEON checked add + smin/smax */
                                    LirBlock loop_blk = { 0 };
                                    LirVReg pi = ++f->nvregs, vi = ++f->nvregs, c2 = ++f->nvregs, voff = ++f->nvregs;
                                    LirVReg ppa = ++f->nvregs, vpa = ++f->nvregs, ppb = ++f->nvregs, vpb = ++f->nvregs;
                                    LirVReg pvv = ++f->nvregs, vvv = ++f->nvregs;
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pi, .slot = l_i_slot }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = pi }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c2, .imm = 2 }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = voff, .a = vi, .b = c2 }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ppa, .slot = ps_a }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vpa, .a = ppa }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ppb, .slot = ps_b }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vpb, .a = ppb }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pvv, .slot = vvia_s }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vvv, .a = pvv }));
                                    LirVReg base_a = ++f->nvregs, base_b = ++f->nvregs;
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = base_a, .a = vpa, .b = voff }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = base_b, .a = vpb, .b = voff }));
                                    for (uint32_t u = 0; u < 2; u++) {
                                        LirVReg aa = base_a, ab = base_b;
                                        if (u == 1) {
                                            LirVReg c16 = ++f->nvregs;
                                            aa = ++f->nvregs; ab = ++f->nvregs;
                                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c16, .imm = 16 }));
                                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = aa, .a = base_a, .b = c16 }));
                                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = ab, .a = base_b, .b = c16 }));
                                        }
                                        LirVReg qa = ++f->nvregs, qb = ++f->nvregs, qs = ++f->nvregs, qr = ++f->nvregs;
                                        vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = qa, .a = aa, .file_id = fl_id, .line = ln }));
                                        vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = qb, .a = ab, .file_id = fl_id, .line = ln }));
                                        vec_push(arena, &loop_blk.insts, ((LirInst){ .op = add_is_ovf ? LI_VADD_OVF : LI_VADD, .ty = LT_V128, .src_ty = LT_I32, .dst = qs, .a = vvv, .b = qb, .file_id = fl_id, .line = ln }));
                                        vec_push(arena, &loop_blk.insts, ((LirInst){ .op = vminmax, .ty = LT_V128, .src_ty = LT_I32, .dst = qr, .a = qa, .b = qs, .file_id = fl_id, .line = ln }));
                                        vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = aa, .b = qr, .file_id = fl_id, .line = ln }));
                                    }
                                    LirVReg cs = ++f->nvregs, vni = ++f->nvregs, pl2 = ++f->nvregs, vl3 = ++f->nvregs, vgo = ++f->nvregs;
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cs, .imm = 8 }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vni, .a = vi, .b = cs }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = pi, .b = vni }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pl2, .slot = lim_s }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vl3, .a = pl2 }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT, .dst = vgo, .a = vni, .b = vl3 }));
                                    loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vgo, .target = b_loop, .other = b_tail };

                                    /* tail_blk: if (i <= end_incl) goto b_scal else goto exit_bb */
                                    LirBlock tail_blk = { 0 };
                                    if (known_len_c && (len_c & 7ULL) == 0) {
                                        tail_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = exit_bb };
                                    } else {
                                        LirVReg tpi = ++f->nvregs, tvi = ++f->nvregs, tev = 0, tgo = ++f->nvregs;
                                        vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tpi, .slot = l_i_slot }));
                                        vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tvi, .a = tpi }));
                                        if (known_len_c) {
                                            tev = ++f->nvregs;
                                            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = tev, .imm = end_c }));
                                        } else {
                                            LirVReg tep = ++f->nvregs;
                                            tev = ++f->nvregs;
                                            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tep, .slot = end_slot }));
                                            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tev, .a = tep }));
                                        }
                                        vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = tgo, .a = tvi, .b = tev }));
                                        tail_blk.term = (LirTerm){ .kind = LTERM_BR, .val = tgo, .target = b_scal, .other = exit_bb };
                                    }

                                    f->blocks.items[bi] = entry_blk;
                                    vec_push(arena, &f->blocks, alias_blk);
                                    vec_push(arena, &f->blocks, init_blk);
                                    vec_push(arena, &f->blocks, loop_blk);
                                    vec_push(arena, &f->blocks, tail_blk);
                                    vec_push(arena, &f->blocks, scalar_blk);
                                    if (stats) stats->loops_vectorized++;
                                    continue;
                                }
                            }
                        }
                    }
                }
            }
            if (!red_ok || n_slot_st != 1 || n_mem_st != 0 || n_mem_ld != 1) continue;

            /* 3b. Contiguous u8/bool byte-count reduction:
             * `for (i in lo..=hi) { if (arr[i] == C) { count += 1; } }` (or `!= C`, or `if (arr[i])`),
             * vectorized to 64 bytes/iter (4x16B NEON `CMEQ.16B` + `USHR #7` + `VADD.16B` + `ADDV B`)! */
            if (pre_init_c && end_is_c && init_c <= end_c && (end_c - init_c + 1u) >= 64) {
                const LirInst *ld = &body->insts.items[mem_ld_ii];
                const LirInst *acc_st = &body->insts.items[acc_st_ii];
                if (ld->ty == LT_I8 && acc_st->ty == LT_I32 &&
                    acc_st->b && acc_st->b <= cur_nv && lv_def[acc_st->b] < bn) {
                    uint32_t acc_slot = lv_sa[acc_st->a];
                    const LirInst *red = &body->insts.items[lv_def[acc_st->b]];
                    bool red_is_ovf = (red->op == LI_ADD_OVF && red->cond == 1);
                    if (acc_slot != l_i_slot && acc_slot != end_slot &&
                        (red_is_ovf || red->op == LI_ADD) && red->ty == LT_I32 &&
                        red->a <= cur_nv && red->b <= cur_nv) {
                        LirVReg dv = 0;
                        if (lv_ld[red->a] == acc_slot) dv = red->b;
                        else if (lv_ld[red->b] == acc_slot) dv = red->a;
                        bool match_cnt = false;
                        uint8_t cmp_byte = 0;
                        bool cmp_ne = false;
                        if (dv && dv <= cur_nv && lv_def[dv] < bn) {
                            const LirInst *din = &body->insts.items[lv_def[dv]];
                            LirVReg cv = 0;
                            bool flip = false;
                            if (din->op == LI_ZEXT && din->src_ty == LT_I8) {
                                cv = din->a;
                            } else if (din->op == LI_SELECT && din->nargs == 1 &&
                                       din->a <= cur_nv && din->b <= cur_nv &&
                                       lv_is_c[din->a] && lv_is_c[din->b]) {
                                if (lv_cv[din->a] == 1 && lv_cv[din->b] == 0) {
                                    cv = f->call_args.items[din->first_arg];
                                } else if (lv_cv[din->a] == 0 && lv_cv[din->b] == 1) {
                                    cv = f->call_args.items[din->first_arg];
                                    flip = true;
                                }
                            }
                            if (cv == ld->dst) {
                                match_cnt = true;
                                cmp_byte = 0;
                                cmp_ne = !flip;
                            } else if (cv && cv <= cur_nv && lv_def[cv] < bn) {
                                const LirInst *cin = &body->insts.items[lv_def[cv]];
                                if (cin->op == LI_ICMP && cin->src_ty == LT_I8 &&
                                    (cin->cond == LC_EQ || cin->cond == LC_NE) &&
                                    cin->a <= cur_nv && cin->b <= cur_nv) {
                                    if (cin->a == ld->dst && lv_is_c[cin->b] && lv_cv[cin->b] <= 255) {
                                        match_cnt = true;
                                        cmp_byte = (uint8_t)lv_cv[cin->b];
                                        cmp_ne = (cin->cond == LC_NE) ^ flip;
                                    } else if (cin->b == ld->dst && lv_is_c[cin->a] && lv_cv[cin->a] <= 255) {
                                        match_cnt = true;
                                        cmp_byte = (uint8_t)lv_cv[cin->a];
                                        cmp_ne = (cin->cond == LC_NE) ^ flip;
                                    }
                                }
                            }
                        }
                        /* Match contiguous byte address `slot_addr(arr_s, 0) + i` (or `ptr_slot + i`). */
                        uint32_t arr_s = UINT32_MAX;
                        uint32_t arr_ptr_s = UINT32_MAX;
                        if (match_cnt && ld->a && ld->a <= cur_nv && lv_def[ld->a] < bn) {
                            const LirInst *addp = &body->insts.items[lv_def[ld->a]];
                            if (addp->op == LI_ADD && addp->ty == LT_PTR &&
                                addp->a <= cur_nv && addp->b <= cur_nv) {
                                LirVReg bv = 0;
                                if (lv_ld[addp->b] == l_i_slot) bv = addp->a;
                                else if (lv_ld[addp->a] == l_i_slot) bv = addp->b;
                                if (bv && bv <= cur_nv && lv_def[bv] < bn) {
                                    const LirInst *bin = &body->insts.items[lv_def[bv]];
                                    if (bin->op == LI_SLOT_ADDR && bin->imm == 0 &&
                                        bin->slot < cur_nslots &&
                                        f->slots.items[bin->slot].size >= end_c + 1u) {
                                        arr_s = bin->slot;
                                    } else if (lv_ld[bv] != UINT32_MAX && !ls_stored[lv_ld[bv]]) {
                                        arr_ptr_s = lv_ld[bv];
                                    }
                                }
                            }
                        }
                        if (match_cnt && (arr_s != UINT32_MAX || arr_ptr_s != UINT32_MAX)) {
                            uint32_t fl_id = red->file_id, ln = red->line;
                            LirSlotId cmp_vslot = f->slots.len;
                            vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16 }));

                            LirBlock scalar_blk = *body;
                            uint32_t b_loop = f->blocks.len;
                            uint32_t b_tail = b_loop + 1;
                            uint32_t b_scal = b_loop + 2;
                            latch->term.target = b_scal;

                            /* init_blk (replaces bi): broadcast cmp_byte into cmp_vslot, jump to b_loop. */
                            LirBlock init_blk = { 0 };
                            LirVReg vcb = ++f->nvregs, vdup = ++f->nvregs, pcv = ++f->nvregs;
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I8, .dst = vcb, .imm = cmp_byte }));
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = LT_I8, .dst = vdup, .a = vcb }));
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pcv, .slot = cmp_vslot }));
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = pcv, .b = vdup }));
                            init_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_loop };

                            /* loop_blk: 64 bytes/iter NEON CMEQ.16B + USHR #7 + VADD.16B + ADDV B. */
                            LirBlock loop_blk = { 0 };
                            LirVReg pi = ++f->nvregs, vi = ++f->nvregs, pbase = ++f->nvregs, p0 = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pi, .slot = l_i_slot }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = pi }));
                            if (arr_s != UINT32_MAX) {
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pbase, .slot = arr_s }));
                            } else {
                                LirVReg pps = ++f->nvregs;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pps, .slot = arr_ptr_s }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = pbase, .a = pps }));
                            }
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = p0, .a = pbase, .b = vi }));
                            LirVReg pcv2 = ++f->nvregs, vc = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pcv2, .slot = cmp_vslot }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vc, .a = pcv2 }));
                            LirVReg ms[4];
                            for (uint32_t u = 0; u < 4; u++) {
                                LirVReg pu = p0;
                                if (u > 0) {
                                    LirVReg coff = ++f->nvregs;
                                    pu = ++f->nvregs;
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = coff, .imm = (uint64_t)u * 16u }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = pu, .a = p0, .b = coff }));
                                }
                                LirVReg qv = ++f->nvregs;
                                ms[u] = ++f->nvregs;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = qv, .a = pu, .file_id = fl_id, .line = ln }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VCMEQ_U8, .ty = LT_V128, .cond = cmp_ne ? 1 : 0, .dst = ms[u], .a = qv, .b = vc }));
                            }
                            LirVReg s01 = ++f->nvregs, s23 = ++f->nvregs, sall = ++f->nvregs, vsum = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = LT_I8, .dst = s01, .a = ms[0], .b = ms[1] }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = LT_I8, .dst = s23, .a = ms[2], .b = ms[3] }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = LT_I8, .dst = sall, .a = s01, .b = s23 }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADDV, .ty = LT_I8, .dst = vsum, .a = sall }));
                            LirVReg pa = ++f->nvregs, va = ++f->nvregs, va2 = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = acc_slot }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = va, .a = pa }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){
                                .op = red_is_ovf ? LI_ADD_OVF : LI_ADD, .ty = LT_I32,
                                .cond = red_is_ovf ? 1 : 0, .dst = va2, .a = va, .b = vsum,
                                .file_id = fl_id, .line = ln,
                            }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I32, .a = pa, .b = va2 }));
                            LirVReg c64 = ++f->nvregs, vni = ++f->nvregs, clim = ++f->nvregs, vgo = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c64, .imm = 64 }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vni, .a = vi, .b = c64 }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = pi, .b = vni }));
                            uint64_t vec_lim = end_c - 63u;
                            if (vec_lim >= 4096u) {
                                LirSlotId lim_slot = f->slots.len;
                                vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
                                LirVReg p_lim0 = ++f->nvregs, c_lim0 = ++f->nvregs, p_lim1 = ++f->nvregs;
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c_lim0, .imm = vec_lim }));
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p_lim0, .slot = lim_slot }));
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = p_lim0, .b = c_lim0 }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p_lim1, .slot = lim_slot }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = clim, .a = p_lim1 }));
                            } else {
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = clim, .imm = vec_lim }));
                            }
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = vgo, .a = vni, .b = clim }));
                            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vgo, .target = b_loop, .other = b_tail };

                            LirBlock tail_blk = { 0 };
                            if (((end_c - init_c + 1u) & 63ULL) == 0)
                                tail_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = exit_bb };
                            else
                                tail_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_scal };

                            f->blocks.items[bi] = init_blk;
                            vec_push(arena, &f->blocks, loop_blk);
                            vec_push(arena, &f->blocks, tail_blk);
                            vec_push(arena, &f->blocks, scalar_blk);
                            if (stats) stats->loops_vectorized++;
                            continue;
                        }
                    }
                }
            }
            if (!pre_init_zero) continue;

            const LirInst *ld = &body->insts.items[mem_ld_ii];
            const LirInst *acc_st = &body->insts.items[acc_st_ii];
            uint8_t ety = ld->ty;
            if (ety != LT_I8 && ety != LT_I16 && ety != LT_I32 && ety != LT_I64) continue;
            uint32_t esz = lir_type_size(ety);
            uint32_t acc_slot = lv_sa[acc_st->a];
            if (acc_slot == l_i_slot || acc_slot == end_slot || acc_st->ty != ety ||
                !acc_st->b || acc_st->b > cur_nv || lv_def[acc_st->b] >= bn) continue;
            const LirInst *red = &body->insts.items[lv_def[acc_st->b]];
            if (red->op != LI_ADD || red->ty != ety ||
                !((red->a == ld->dst && red->b <= cur_nv && lv_ld[red->b] == acc_slot) ||
                  (red->b == ld->dst && red->a <= cur_nv && lv_ld[red->a] == acc_slot)))
                continue;

            /* Match contiguous address `ptr_slot + i * esz`. */
            uint32_t ptr_slot = UINT32_MAX;
            if (ld->a && ld->a <= cur_nv && lv_def[ld->a] < bn) {
                const LirInst *ai = &body->insts.items[lv_def[ld->a]];
                if (ai->op == LI_ADD && ai->a && ai->b && ai->a <= cur_nv && ai->b <= cur_nv) {
                    for (int ord = 0; ord < 2; ord++) {
                        LirVReg pv = ord == 0 ? ai->a : ai->b;
                        LirVReg ov = ord == 0 ? ai->b : ai->a;
                        uint32_t ps = lv_ld[pv];
                        if (ps == UINT32_MAX || ls_stored[ps]) continue;
                        bool off_ok = false;
                        if (esz == 1 && lv_ld[ov] == l_i_slot) {
                            off_ok = true;
                        } else if (lv_def[ov] < bn) {
                            const LirInst *oi = &body->insts.items[lv_def[ov]];
                            if (oi->op == LI_MUL && oi->a <= cur_nv && oi->b <= cur_nv) {
                                if ((lv_ld[oi->a] == l_i_slot && lv_is_c[oi->b] && lv_cv[oi->b] == esz) ||
                                    (lv_ld[oi->b] == l_i_slot && lv_is_c[oi->a] && lv_cv[oi->a] == esz))
                                    off_ok = true;
                            } else if (oi->op == LI_SHL && oi->a <= cur_nv && lv_ld[oi->a] == l_i_slot &&
                                       oi->b <= cur_nv && lv_is_c[oi->b] && lv_cv[oi->b] < 4 &&
                                       (1ULL << lv_cv[oi->b]) == esz) {
                                off_ok = true;
                            }
                        }
                        if (off_ok) { ptr_slot = ps; break; }
                    }
                }
            }
            if (ptr_slot == UINT32_MAX || ptr_slot == l_i_slot || ptr_slot == acc_slot) continue;

            /* Matched `for (i in 0..n)` reduction! Transform `bi` into 4x-unrolled NEON loop + scalar tail. */
            uint32_t lanes = 16u / esz;
            uint32_t step = lanes * 4u; /* 64 bytes/iter */
            uint32_t fl_id = ld->file_id, ln = ld->line;

            LirBlock scalar_blk = { 0 };
            for (uint32_t ii = 0; ii < bn; ii++)
                vec_push(arena, &scalar_blk.insts, body->insts.items[ii]);
            scalar_blk.term = body->term;

            LirSlotId va_s[4];
            for (int u = 0; u < 4; u++) {
                va_s[u] = f->slots.len;
                vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16, .offset = 0 }));
            }
            LirSlotId lim_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));

            uint32_t b_init = f->blocks.len;
            uint32_t b_loop = b_init + 1;
            uint32_t b_red  = b_init + 2;
            uint32_t b_scal = b_init + 3;
            /* Redirect latch back to `b_scal` so scalar tail stays intact! */
            f->blocks.items[latch_bi].term.target = b_scal;
            scalar_blk.term.target = exit_bb;
            scalar_blk.term.other = latch_bi;

            /* vec_init_bb: zero accumulators, compute `vec_limit = end_incl - (step - 1)`. */
            LirBlock init_blk = { 0 };
            for (int u = 0; u < 4; u++) {
                LirVReg vz = ++f->nvregs, vp = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VZERO, .ty = LT_V128, .dst = vz, .file_id = fl_id, .line = ln }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vp, .slot = va_s[u] }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = vp, .b = vz }));
            }
            LirVReg ve_init;
            if (end_is_c) {
                ve_init = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ve_init, .imm = end_c }));
            } else {
                LirVReg vep = ++f->nvregs;
                ve_init = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vep, .slot = end_slot }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ve_init, .a = vep }));
            }
            LirVReg vsm1 = ++f->nvregs, vlim_i = ++f->nvregs, vlim_p = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vsm1, .imm = step - 1u }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vlim_i, .a = ve_init, .b = vsm1 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlim_p, .slot = lim_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vlim_p, .b = vlim_i }));
            init_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_loop };

            /* vec_loop_bb: 4x unrolled NEON. */
            LirBlock loop_blk = { 0 };
            LirVReg vip = ++f->nvregs, vi = ++f->nvregs;
            LirVReg vpp = ++f->nvregs, vptr = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vip, .slot = l_i_slot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = vip }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vpp, .slot = ptr_slot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vptr, .a = vpp }));
            LirVReg vboff = vi;
            if (esz > 1) {
                LirVReg vsh = ++f->nvregs;
                vboff = ++f->nvregs;
                uint64_t sh = (esz == 2) ? 1 : (esz == 4) ? 2 : 3;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vsh, .imm = sh }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = vboff, .a = vi, .b = vsh }));
            }
            LirVReg vp0 = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vp0, .a = vptr, .b = vboff }));
            LirVReg vlds[4];
            for (int u = 0; u < 4; u++) {
                LirVReg vpu = vp0;
                if (u > 0) {
                    LirVReg vc = ++f->nvregs;
                    vpu = ++f->nvregs;
                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = (uint64_t)(u * 16) }));
                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vpu, .a = vp0, .b = vc }));
                }
                vlds[u] = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vlds[u], .a = vpu, .file_id = fl_id, .line = ln }));
            }
            for (int u = 0; u < 4; u++) {
                LirVReg vsap = ++f->nvregs, vcur = ++f->nvregs, vnxt = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vsap, .slot = va_s[u] }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vcur, .a = vsap }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vnxt, .a = vcur, .b = vlds[u] }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = vsap, .b = vnxt }));
            }
            LirVReg vstep_l = ++f->nvregs, vinxt = ++f->nvregs;
            LirVReg vlim_pl = ++f->nvregs, vlim_l = ++f->nvregs, vcmp_l = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstep_l, .imm = step }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vinxt, .a = vi, .b = vstep_l }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vip, .b = vinxt }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlim_pl, .slot = lim_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vlim_l, .a = vlim_pl }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = vcmp_l, .a = vinxt, .b = vlim_l }));
            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmp_l, .target = b_loop, .other = b_red };

            /* vec_reduce_bb: horizontal sum + `if (i <= end_incl) goto b_scal else goto exit_bb`. */
            LirBlock red_blk = { 0 };
            LirVReg vr[4];
            for (int u = 0; u < 4; u++) {
                LirVReg vp = ++f->nvregs;
                vr[u] = ++f->nvregs;
                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vp, .slot = va_s[u] }));
                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vr[u], .a = vp }));
            }
            LirVReg vs01 = ++f->nvregs, vs23 = ++f->nvregs, vsall = ++f->nvregs, vhsum = ++f->nvregs;
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vs01, .a = vr[0], .b = vr[1] }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vs23, .a = vr[2], .b = vr[3] }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vsall, .a = vs01, .b = vs23 }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADDV, .ty = ety, .src_ty = ety, .dst = vhsum, .a = vsall }));
            LirVReg vacp = ++f->nvregs, vac = ++f->nvregs, vac2 = ++f->nvregs;
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vacp, .slot = acc_slot }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = ety, .dst = vac, .a = vacp }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_ADD, .ty = ety, .dst = vac2, .a = vac, .b = vhsum }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_STORE, .ty = ety, .a = vacp, .b = vac2 }));
            LirVReg virp = ++f->nvregs, vir = ++f->nvregs, ver;
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = virp, .slot = l_i_slot }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vir, .a = virp }));
            if (end_is_c) {
                ver = ++f->nvregs;
                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ver, .imm = end_c }));
            } else {
                LirVReg verp = ++f->nvregs;
                ver = ++f->nvregs;
                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = verp, .slot = end_slot }));
                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ver, .a = verp }));
            }
            LirVReg vcmpr = ++f->nvregs;
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = vcmpr, .a = vir, .b = ver }));
            red_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmpr, .target = b_scal, .other = exit_bb };

            /* Entry check `bi`: `if (end_incl - i >= step - 1) goto b_init else goto b_scal`. */
            LirBlock entry_blk = { 0 };
            LirVReg veip = ++f->nvregs, vei = ++f->nvregs, vee;
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = veip, .slot = l_i_slot }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vei, .a = veip }));
            if (end_is_c) {
                vee = ++f->nvregs;
                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vee, .imm = end_c }));
            } else {
                LirVReg veep = ++f->nvregs;
                vee = ++f->nvregs;
                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = veep, .slot = end_slot }));
                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vee, .a = veep }));
            }
            LirVReg vdiff = ++f->nvregs, vsm1_e = ++f->nvregs, vcmpe = ++f->nvregs;
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vdiff, .a = vee, .b = vei }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vsm1_e, .imm = step - 1u }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = vcmpe, .a = vdiff, .b = vsm1_e }));
            entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmpe, .target = b_init, .other = b_scal };

            f->blocks.items[bi] = entry_blk;
            vec_push(arena, &f->blocks, init_blk);
            vec_push(arena, &f->blocks, loop_blk);
            vec_push(arena, &f->blocks, red_blk);
            vec_push(arena, &f->blocks, scalar_blk);
            if (stats) stats->loops_vectorized++;
        }
    }

    /* Pass 5c: Ordinary Scalar Loop Auto-Vectorizer.
     * Vectorizes canonical single-block counted self-loops (`while (i < n)` / `for (i in 0..n)`):
     *   - Pattern A: Contiguous wrapping-integer reductions (`acc = acc +% xs[i]`) -> 4x unrolled NEON
     *     (64 bytes/iter: 4x LDR q + 4x ADD v + ADDV/ADDP horizontal reduction + scalar tail).
     *   - Pattern B: Contiguous elementwise binary loops (`dst[i] = a[i] op b[i]`) -> 2x unrolled NEON
     *     with runtime no-partial-overlap guard + scalar tail.
     * Strict floating-point reductions are intentionally NOT vectorized (source-order contract). */
    {
        uint32_t orig_nb = f->blocks.len;
        uint32_t cur_nv = f->nvregs;
        uint32_t cur_nslots = f->slots.len;

        /* Precompute vreg use-block bit/marker to verify no vreg defined inside a candidate loop
         * escapes to another block (LIR cross-block values travel through slots). */
        uint32_t *v_use_bb = arena_alloc(arena, (cur_nv + 1) * sizeof *v_use_bb);
        for (uint32_t v = 0; v <= cur_nv; v++) v_use_bb[v] = UINT32_MAX;
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                LirVReg ops[2] = { in->a, in->b };
                for (int k = 0; k < 2; k++) {
                    LirVReg ov = ops[k];
                    if (ov && ov <= cur_nv) {
                        if (v_use_bb[ov] == UINT32_MAX) v_use_bb[ov] = bi;
                        else if (v_use_bb[ov] != bi) v_use_bb[ov] = UINT32_MAX - 1u;
                    }
                }
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= cur_nv) {
                            if (v_use_bb[av] == UINT32_MAX) v_use_bb[av] = bi;
                            else if (v_use_bb[av] != bi) v_use_bb[av] = UINT32_MAX - 1u;
                        }
                    }
                }
            }
            LirVReg tv[2] = { bb->term.val, bb->term.val2 };
            for (int k = 0; k < 2; k++) {
                if (tv[k] && tv[k] <= cur_nv) {
                    if (v_use_bb[tv[k]] == UINT32_MAX) v_use_bb[tv[k]] = bi;
                    else if (v_use_bb[tv[k]] != bi) v_use_bb[tv[k]] = UINT32_MAX - 1u;
                }
            }
        }

        uint32_t *lv_sa = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_sa);
        uint32_t *lv_ld = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_ld);
        uint32_t *lv_def = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_def);
        bool *lv_is_c = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_is_c);
        uint64_t *lv_cv = arena_alloc(arena, (cur_nv + 1) * sizeof *lv_cv);
        bool *ls_stored = arena_alloc(arena, (cur_nslots + 1) * sizeof *ls_stored);
        bool *slot_ok5c = arena_alloc(arena, (cur_nslots + 1) * sizeof *slot_ok5c);
        for (uint32_t s = 0; s < cur_nslots; s++)
            slot_ok5c[s] = (f->slots.items[s].size > 0 && f->slots.items[s].size <= 8);
        uint32_t *v_sa5c = arena_alloc(arena, (cur_nv + 1) * sizeof *v_sa5c);
        for (uint32_t v = 0; v <= cur_nv; v++) v_sa5c[v] = UINT32_MAX;
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= cur_nv && in->slot < cur_nslots) {
                    if (in->imm != 0) slot_ok5c[in->slot] = false;
                    else v_sa5c[in->dst] = in->slot;
                }
            }
        }
        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD) continue;
                if (in->op == LI_STORE) {
                    if (in->b && in->b <= cur_nv && v_sa5c[in->b] != UINT32_MAX) slot_ok5c[v_sa5c[in->b]] = false;
                    continue;
                }
                if (in->a && in->a <= cur_nv && v_sa5c[in->a] != UINT32_MAX) slot_ok5c[v_sa5c[in->a]] = false;
                if (in->b && in->b <= cur_nv && v_sa5c[in->b] != UINT32_MAX) slot_ok5c[v_sa5c[in->b]] = false;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= cur_nv && v_sa5c[av] != UINT32_MAX) slot_ok5c[v_sa5c[av]] = false;
                    }
                }
            }
        }

        for (uint32_t bi = 0; bi < orig_nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            if (bb->term.kind != LTERM_BR || bb->term.target != bi || bb->term.other == bi)
                continue;
            uint32_t n = bb->insts.len;
            if (n < 6 || n > 64) continue;
            uint32_t exit_bb = bb->term.other;
            LirVReg cond_v = bb->term.val;
            if (!cond_v || cond_v > cur_nv) continue;

            /* Quick scan: reject any side effects, traps, calls, or escaping vregs. */
            bool ok = true;
            uint32_t n_slot_stores = 0, n_mem_stores = 0, n_mem_loads = 0;
            uint32_t slot_store_ii[4];
            uint32_t mem_store_ii = UINT32_MAX;
            uint32_t mem_load_ii[4];
            for (uint32_t ii = 0; ii < n; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->dst && in->dst <= cur_nv) {
                    lv_sa[in->dst] = UINT32_MAX;
                    lv_ld[in->dst] = UINT32_MAX;
                    lv_def[in->dst] = ii;
                    lv_is_c[in->dst] = false;
                    if (v_use_bb[in->dst] != UINT32_MAX && v_use_bb[in->dst] != bi) { ok = false; break; }
                }
                if (in->op == LI_SLOT_ADDR) {
                    if (in->imm != 0 || in->slot >= cur_nslots || !slot_ok[in->slot]) { ok = false; break; }
                    if (in->dst && in->dst <= cur_nv) {
                        lv_sa[in->dst] = in->slot;
                        ls_stored[in->slot] = false;
                    }
                } else if (in->op == LI_CONST) {
                    if (in->dst && in->dst <= cur_nv) { lv_is_c[in->dst] = true; lv_cv[in->dst] = in->imm; }
                } else if (in->op == LI_LOAD) {
                    if (in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                        if (in->dst && in->dst <= cur_nv) lv_ld[in->dst] = lv_sa[in->a];
                    } else {
                        if (n_mem_loads < 4) mem_load_ii[n_mem_loads] = ii;
                        n_mem_loads++;
                    }
                } else if (in->op == LI_STORE) {
                    if (in->a && in->a <= cur_nv && lv_sa[in->a] != UINT32_MAX) {
                        ls_stored[lv_sa[in->a]] = true;
                        if (n_slot_stores < 4) slot_store_ii[n_slot_stores] = ii;
                        n_slot_stores++;
                    } else {
                        mem_store_ii = ii;
                        n_mem_stores++;
                    }
                } else if (in->op == LI_ADD || in->op == LI_SUB || in->op == LI_MUL ||
                           in->op == LI_AND || in->op == LI_OR || in->op == LI_XOR ||
                           in->op == LI_SHL || in->op == LI_ICMP ||
                           in->op == LI_FADD || in->op == LI_FSUB || in->op == LI_FMUL || in->op == LI_FDIV) {
                    /* Allowed pure ALU / compare ops. */
                } else {
                    ok = false; break;
                }
            }
            if (!ok) continue;

            /* Recognize canonical counted IV: `cond_v = LI_ICMP(LC_ULT, LT_I64, i_next, len_v)`
             * where `i_next = LI_ADD(i_v, 1)` and `i_v = LI_LOAD(i_slot)`. */
            uint32_t cmp_ii = lv_def[cond_v];
            if (cmp_ii >= n) continue;
            const LirInst *cmp = &bb->insts.items[cmp_ii];
            if (cmp->op != LI_ICMP || cmp->cond != LC_ULT || cmp->src_ty != LT_I64 ||
                !cmp->a || !cmp->b || cmp->a > cur_nv || cmp->b > cur_nv)
                continue;
            LirVReg i_next_v = cmp->a;
            LirVReg len_v = cmp->b;
            uint32_t inc_ii = lv_def[i_next_v];
            if (inc_ii >= n) continue;
            const LirInst *inc = &bb->insts.items[inc_ii];
            if (inc->op != LI_ADD || inc->ty != LT_I64 || !inc->a || !inc->b ||
                inc->a > cur_nv || inc->b > cur_nv)
                continue;
            LirVReg i_v = 0;
            if (lv_is_c[inc->b] && lv_cv[inc->b] == 1) i_v = inc->a;
            else if (lv_is_c[inc->a] && lv_cv[inc->a] == 1) i_v = inc->b;
            else continue;
            uint32_t i_slot = lv_ld[i_v];
            if (i_slot == UINT32_MAX) continue;

            bool len_is_const = lv_is_c[len_v];
            uint64_t len_const = len_is_const ? lv_cv[len_v] : 0;
            uint32_t len_slot = len_is_const ? UINT32_MAX : lv_ld[len_v];
            if (!len_is_const && (len_slot == UINT32_MAX || len_slot == i_slot || ls_stored[len_slot]))
                continue;

            /* Verify `i_slot` is stored exactly once with `i_next_v`. */
            uint32_t i_store_cnt = 0;
            for (uint32_t k = 0; k < n_slot_stores; k++) {
                const LirInst *st = &bb->insts.items[slot_store_ii[k]];
                if (lv_sa[st->a] == i_slot) {
                    if (st->b != i_next_v || st->ty != LT_I64) { ok = false; break; }
                    i_store_cnt++;
                }
            }
            if (!ok || i_store_cnt != 1) continue;

            /* Helper macro to match `addr = ptr + i * elem_sz` (or `ptr + (i << sh)` or `ptr + i`). */
            #define MATCH_CONTIG_ADDR(ADDR_V, ELEM_SZ, OUT_PTR_SLOT) do { \
                (OUT_PTR_SLOT) = UINT32_MAX; \
                LirVReg _av = (ADDR_V); \
                if (_av && _av <= cur_nv && lv_def[_av] < n) { \
                    const LirInst *_ai = &bb->insts.items[lv_def[_av]]; \
                    if (_ai->op == LI_ADD && _ai->a && _ai->b && _ai->a <= cur_nv && _ai->b <= cur_nv) { \
                        for (int _ord = 0; _ord < 2; _ord++) { \
                            LirVReg _pv = _ord == 0 ? _ai->a : _ai->b; \
                            LirVReg _ov = _ord == 0 ? _ai->b : _ai->a; \
                            uint32_t _ps = lv_ld[_pv]; \
                            if (_ps == UINT32_MAX || ls_stored[_ps]) continue; \
                            bool _off_ok = false; \
                            if ((ELEM_SZ) == 1 && _ov == i_v) { \
                                _off_ok = true; \
                            } else if (lv_def[_ov] < n) { \
                                const LirInst *_oi = &bb->insts.items[lv_def[_ov]]; \
                                if (_oi->op == LI_MUL && _oi->a <= cur_nv && _oi->b <= cur_nv) { \
                                    if ((_oi->a == i_v && lv_is_c[_oi->b] && lv_cv[_oi->b] == (ELEM_SZ)) || \
                                        (_oi->b == i_v && lv_is_c[_oi->a] && lv_cv[_oi->a] == (ELEM_SZ))) \
                                        _off_ok = true; \
                                } else if (_oi->op == LI_SHL && _oi->a == i_v && _oi->b <= cur_nv && lv_is_c[_oi->b] && \
                                           lv_cv[_oi->b] < 4 && (1ULL << lv_cv[_oi->b]) == (ELEM_SZ)) { \
                                    _off_ok = true; \
                                } \
                            } \
                            if (_off_ok) { (OUT_PTR_SLOT) = _ps; break; } \
                        } \
                    } \
                } \
            } while (0)

            /* ---- Pattern A: Contiguous Wrapping-Integer Reduction (`acc = acc +% xs[i]`) ---- */
            if (n_slot_stores == 2 && n_mem_stores == 0 && n_mem_loads == 1) {
                const LirInst *ld = &bb->insts.items[mem_load_ii[0]];
                uint8_t ety = ld->ty;
                if (ety == LT_I8 || ety == LT_I16 || ety == LT_I32 || ety == LT_I64) {
                    uint32_t esz = lir_type_size(ety);
                    uint32_t ptr_slot = UINT32_MAX;
                    MATCH_CONTIG_ADDR(ld->a, esz, ptr_slot);
                    const LirInst *acc_st = &bb->insts.items[
                        lv_sa[bb->insts.items[slot_store_ii[0]].a] == i_slot ? slot_store_ii[1] : slot_store_ii[0]];
                    uint32_t acc_slot = lv_sa[acc_st->a];
                    if (ptr_slot != UINT32_MAX && ptr_slot != i_slot && ptr_slot != acc_slot &&
                        acc_slot != i_slot && acc_slot != len_slot && acc_st->ty == ety &&
                        acc_st->b && acc_st->b <= cur_nv && lv_def[acc_st->b] < n) {
                        const LirInst *red = &bb->insts.items[lv_def[acc_st->b]];
                        if (red->op == LI_ADD && red->ty == ety &&
                            ((red->a == ld->dst && red->b <= cur_nv && lv_ld[red->b] == acc_slot) ||
                             (red->b == ld->dst && red->a <= cur_nv && lv_ld[red->a] == acc_slot))) {
                            /* Matched! Transform `bi` into 4x-unrolled NEON reduction + scalar tail. */
                            uint32_t lanes = 16u / esz;
                            uint32_t step = lanes * 4u; /* 64 bytes/iter */
                            uint32_t fl_id = ld->file_id, ln = ld->line;

                            /* Clone original scalar loop block before mutating `f->blocks`. */
                            LirBlock scalar_blk = { 0 };
                            for (uint32_t ii = 0; ii < n; ii++)
                                vec_push(arena, &scalar_blk.insts, bb->insts.items[ii]);
                            scalar_blk.term = bb->term;

                            /* Allocate 4 LT_V128 accumulator slots + 1 LT_I64 limit slot. */
                            LirSlotId va_s[4];
                            for (int u = 0; u < 4; u++) {
                                va_s[u] = f->slots.len;
                                vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16, .offset = 0 }));
                            }
                            LirSlotId lim_s = f->slots.len;
                            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));

                            /* Reserve new block IDs: vec_init, vec_loop, vec_reduce, scalar_tail. */
                            uint32_t b_init = f->blocks.len;
                            uint32_t b_loop = b_init + 1;
                            uint32_t b_red  = b_init + 2;
                            uint32_t b_scal = b_init + 3;
                            scalar_blk.term.target = b_scal;
                            scalar_blk.term.other = exit_bb;

                            /* Build vec_init_bb. */
                            LirBlock init_blk = { 0 };
                            for (int u = 0; u < 4; u++) {
                                LirVReg vz = ++f->nvregs;
                                LirVReg vp = ++f->nvregs;
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VZERO, .ty = LT_V128, .dst = vz, .file_id = fl_id, .line = ln }));
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vp, .slot = va_s[u] }));
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = vp, .b = vz }));
                            }
                            LirVReg vl_init;
                            if (len_is_const) {
                                vl_init = ++f->nvregs;
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vl_init, .imm = len_const }));
                            } else {
                                LirVReg vlp = ++f->nvregs;
                                vl_init = ++f->nvregs;
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlp, .slot = len_slot }));
                                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vl_init, .a = vlp }));
                            }
                            LirVReg vstep_i = ++f->nvregs, vlim_i = ++f->nvregs, vlim_p = ++f->nvregs;
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstep_i, .imm = step }));
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vlim_i, .a = vl_init, .b = vstep_i }));
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlim_p, .slot = lim_s }));
                            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vlim_p, .b = vlim_i }));
                            init_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_loop };

                            /* Build vec_loop_bb (4x unrolled NEON). */
                            LirBlock loop_blk = { 0 };
                            LirVReg vip = ++f->nvregs, vi = ++f->nvregs;
                            LirVReg vpp = ++f->nvregs, vptr = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vip, .slot = i_slot }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = vip }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vpp, .slot = ptr_slot }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vptr, .a = vpp }));
                            LirVReg vboff = vi;
                            if (esz > 1) {
                                LirVReg vsh = ++f->nvregs;
                                vboff = ++f->nvregs;
                                uint64_t sh = (esz == 2) ? 1 : (esz == 4) ? 2 : 3;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vsh, .imm = sh }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = vboff, .a = vi, .b = vsh }));
                            }
                            LirVReg vp0 = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vp0, .a = vptr, .b = vboff }));
                            LirVReg vlds[4];
                            for (int u = 0; u < 4; u++) {
                                LirVReg vpu = vp0;
                                if (u > 0) {
                                    LirVReg vc = ++f->nvregs;
                                    vpu = ++f->nvregs;
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = (uint64_t)(u * 16) }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vpu, .a = vp0, .b = vc }));
                                }
                                vlds[u] = ++f->nvregs;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vlds[u], .a = vpu, .file_id = fl_id, .line = ln }));
                            }
                            for (int u = 0; u < 4; u++) {
                                LirVReg vsap = ++f->nvregs, vcur = ++f->nvregs, vnxt = ++f->nvregs;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vsap, .slot = va_s[u] }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vcur, .a = vsap }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vnxt, .a = vcur, .b = vlds[u] }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = vsap, .b = vnxt }));
                            }
                            LirVReg vstep_l = ++f->nvregs, vinxt = ++f->nvregs;
                            LirVReg vlim_pl = ++f->nvregs, vlim_l = ++f->nvregs, vcmp_l = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstep_l, .imm = step }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vinxt, .a = vi, .b = vstep_l }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vip, .b = vinxt }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlim_pl, .slot = lim_s }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vlim_l, .a = vlim_pl }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = vcmp_l, .a = vinxt, .b = vlim_l }));
                            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmp_l, .target = b_loop, .other = b_red };

                            /* Build vec_reduce_bb. */
                            LirBlock red_blk = { 0 };
                            LirVReg vr[4];
                            for (int u = 0; u < 4; u++) {
                                LirVReg vp = ++f->nvregs;
                                vr[u] = ++f->nvregs;
                                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vp, .slot = va_s[u] }));
                                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vr[u], .a = vp }));
                            }
                            LirVReg vs01 = ++f->nvregs, vs23 = ++f->nvregs, vsall = ++f->nvregs, vhsum = ++f->nvregs;
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vs01, .a = vr[0], .b = vr[1] }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vs23, .a = vr[2], .b = vr[3] }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = ety, .dst = vsall, .a = vs01, .b = vs23 }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VADDV, .ty = ety, .src_ty = ety, .dst = vhsum, .a = vsall }));
                            LirVReg vacp = ++f->nvregs, vac = ++f->nvregs, vac2 = ++f->nvregs;
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vacp, .slot = acc_slot }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = ety, .dst = vac, .a = vacp }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_ADD, .ty = ety, .dst = vac2, .a = vac, .b = vhsum }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_STORE, .ty = ety, .a = vacp, .b = vac2 }));
                            LirVReg virp = ++f->nvregs, vir = ++f->nvregs, vlr;
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = virp, .slot = i_slot }));
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vir, .a = virp }));
                            if (len_is_const) {
                                vlr = ++f->nvregs;
                                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vlr, .imm = len_const }));
                            } else {
                                LirVReg vlrp = ++f->nvregs;
                                vlr = ++f->nvregs;
                                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlrp, .slot = len_slot }));
                                vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vlr, .a = vlrp }));
                            }
                            LirVReg vcmpr = ++f->nvregs;
                            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT, .dst = vcmpr, .a = vir, .b = vlr }));
                            red_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmpr, .target = b_scal, .other = exit_bb };

                            /* Replace `bi` with entry check: `if (len - i >= step) goto b_init else goto b_scal`. */
                            LirBlock entry_blk = { 0 };
                            LirVReg veip = ++f->nvregs, vei = ++f->nvregs, vel;
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = veip, .slot = i_slot }));
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vei, .a = veip }));
                            if (len_is_const) {
                                vel = ++f->nvregs;
                                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vel, .imm = len_const }));
                            } else {
                                LirVReg velp = ++f->nvregs;
                                vel = ++f->nvregs;
                                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = velp, .slot = len_slot }));
                                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vel, .a = velp }));
                            }
                            LirVReg vrem = ++f->nvregs, vstep_e = ++f->nvregs, vcmpe = ++f->nvregs;
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vrem, .a = vel, .b = vei }));
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstep_e, .imm = step }));
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = vcmpe, .a = vrem, .b = vstep_e }));
                            entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmpe, .target = b_init, .other = b_scal };

                            f->blocks.items[bi] = entry_blk;
                            vec_push(arena, &f->blocks, init_blk);
                            vec_push(arena, &f->blocks, loop_blk);
                            vec_push(arena, &f->blocks, red_blk);
                            vec_push(arena, &f->blocks, scalar_blk);
                            if (stats) stats->loops_vectorized++;
                            continue;
                        }
                    }
                }
            }

            /* ---- Pattern B: Contiguous Elementwise Binary Loop (`dst[i] = a[i] op b[i]`) ---- */
            if (n_slot_stores == 1 && n_mem_stores == 1 && n_mem_loads == 2) {
                const LirInst *mst = &bb->insts.items[mem_store_ii];
                const LirInst *ld0 = &bb->insts.items[mem_load_ii[0]];
                const LirInst *ld1 = &bb->insts.items[mem_load_ii[1]];
                uint8_t ety = mst->ty;
                if (ld0->ty == ety && ld1->ty == ety &&
                    (ety == LT_I8 || ety == LT_I16 || ety == LT_I32 || ety == LT_I64 ||
                     ety == LT_F32 || ety == LT_F64) &&
                    mst->b && mst->b <= cur_nv && lv_def[mst->b] < n) {
                    const LirInst *op_in = &bb->insts.items[lv_def[mst->b]];
                    uint8_t vop = 255;
                    if (op_in->ty == ety) {
                        if (op_in->op == LI_ADD && ety <= LT_I64) vop = LI_VADD;
                        else if (op_in->op == LI_SUB && ety <= LT_I64) vop = LI_VSUB;
                        else if (op_in->op == LI_MUL && ety <= LT_I32) vop = LI_VMUL;
                        else if (op_in->op == LI_AND && ety <= LT_I64) vop = LI_VAND;
                        else if (op_in->op == LI_OR  && ety <= LT_I64) vop = LI_VOR;
                        else if (op_in->op == LI_XOR && ety <= LT_I64) vop = LI_VXOR;
                        else if (op_in->op == LI_FADD && (ety == LT_F32 || ety == LT_F64)) vop = LI_VFADD;
                        else if (op_in->op == LI_FSUB && (ety == LT_F32 || ety == LT_F64)) vop = LI_VFSUB;
                        else if (op_in->op == LI_FMUL && (ety == LT_F32 || ety == LT_F64)) vop = LI_VFMUL;
                        else if (op_in->op == LI_FDIV && (ety == LT_F32 || ety == LT_F64)) vop = LI_VFDIV;
                    }
                    bool args_match = (op_in->a == ld0->dst && op_in->b == ld1->dst) ||
                                      (op_in->a == ld1->dst && op_in->b == ld0->dst);
                    if (vop != 255 && args_match) {
                        const LirInst *la = (op_in->a == ld0->dst) ? ld0 : ld1;
                        const LirInst *lb = (op_in->a == ld0->dst) ? ld1 : ld0;
                        uint32_t esz = lir_type_size(ety);
                        uint32_t dst_ps = UINT32_MAX, a_ps = UINT32_MAX, b_ps = UINT32_MAX;
                        MATCH_CONTIG_ADDR(mst->a, esz, dst_ps);
                        MATCH_CONTIG_ADDR(la->a, esz, a_ps);
                        MATCH_CONTIG_ADDR(lb->a, esz, b_ps);
                        if (dst_ps != UINT32_MAX && a_ps != UINT32_MAX && b_ps != UINT32_MAX &&
                            dst_ps != i_slot && a_ps != i_slot && b_ps != i_slot) {
                            uint32_t lanes = 16u / esz;
                            uint32_t step = lanes * 2u; /* 32 bytes/iter */
                            uint32_t fl_id = mst->file_id, ln = mst->line;

                            LirBlock scalar_blk = { 0 };
                            for (uint32_t ii = 0; ii < n; ii++)
                                vec_push(arena, &scalar_blk.insts, bb->insts.items[ii]);
                            scalar_blk.term = bb->term;

                            LirSlotId lim_s = f->slots.len;
                            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));

                            uint32_t b_chk_a = f->blocks.len;
                            uint32_t b_chk_b = b_chk_a + 1;
                            uint32_t b_loop  = b_chk_a + 2;
                            uint32_t b_tail  = b_chk_a + 3;
                            uint32_t b_scal  = b_chk_a + 4;
                            scalar_blk.term.target = b_scal;
                            scalar_blk.term.other = exit_bb;

                            /* Helper to emit no-partial-overlap check: dst == src || (dst-src >= bytes && src-dst >= bytes).
                             * Conservatively checks `dst == src` or `((dst - src) >= bytes && (src - dst) >= bytes)`. */
                            LirBlock chk_a = { 0 }, chk_b = { 0 };
                            for (int which = 0; which < 2; which++) {
                                LirBlock *cb = (which == 0) ? &chk_a : &chk_b;
                                uint32_t src_ps = (which == 0) ? a_ps : b_ps;
                                uint32_t next_ok = (which == 0) ? b_chk_b : b_loop;
                                LirVReg vdp = ++f->nvregs, vd = ++f->nvregs;
                                LirVReg vsp = ++f->nvregs, vs = ++f->nvregs;
                                LirVReg vip = ++f->nvregs, vi = ++f->nvregs, vl;
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vdp, .slot = dst_ps }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vd, .a = vdp }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vsp, .slot = src_ps }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vs, .a = vsp }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vip, .slot = i_slot }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = vip }));
                                if (len_is_const) {
                                    vl = ++f->nvregs;
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vl, .imm = len_const }));
                                } else {
                                    LirVReg vlp = ++f->nvregs;
                                    vl = ++f->nvregs;
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlp, .slot = len_slot }));
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vl, .a = vlp }));
                                }
                                if (which == 0) {
                                    /* Store vec_limit = len - step here once. */
                                    LirVReg vstp = ++f->nvregs, vlim = ++f->nvregs, vlimp = ++f->nvregs;
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstp, .imm = step }));
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vlim, .a = vl, .b = vstp }));
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlimp, .slot = lim_s }));
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vlimp, .b = vlim }));
                                }
                                LirVReg vbytes = vl;
                                if (esz > 1) {
                                    LirVReg vsh = ++f->nvregs;
                                    vbytes = ++f->nvregs;
                                    uint64_t sh = (esz == 2) ? 1 : (esz == 4) ? 2 : 3;
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vsh, .imm = sh }));
                                    vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = vbytes, .a = vl, .b = vsh }));
                                }
                                LirVReg vd1 = ++f->nvregs, vd2 = ++f->nvregs, veq = ++f->nvregs;
                                LirVReg vc1 = ++f->nvregs, vc2 = ++f->nvregs, vdisj = ++f->nvregs, vok = ++f->nvregs;
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vd1, .a = vd, .b = vs }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vd2, .a = vs, .b = vd }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_EQ, .dst = veq, .a = vd, .b = vs }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = vc1, .a = vd1, .b = vbytes }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = vc2, .a = vd2, .b = vbytes }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_AND, .ty = LT_I8, .dst = vdisj, .a = vc1, .b = vc2 }));
                                vec_push(arena, &cb->insts, ((LirInst){ .op = LI_OR, .ty = LT_I8, .dst = vok, .a = veq, .b = vdisj }));
                                cb->term = (LirTerm){ .kind = LTERM_BR, .val = vok, .target = next_ok, .other = b_scal };
                            }

                            /* Build 2x-unrolled NEON elementwise loop. */
                            LirBlock loop_blk = { 0 };
                            LirVReg vip = ++f->nvregs, vi = ++f->nvregs;
                            LirVReg vdp = ++f->nvregs, vd = ++f->nvregs;
                            LirVReg vap = ++f->nvregs, va = ++f->nvregs;
                            LirVReg vbp = ++f->nvregs, vb = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vip, .slot = i_slot }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vi, .a = vip }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vdp, .slot = dst_ps }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vd, .a = vdp }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vap, .slot = a_ps }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = va, .a = vap }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vbp, .slot = b_ps }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = vb, .a = vbp }));
                            LirVReg vboff = vi;
                            if (esz > 1) {
                                LirVReg vsh = ++f->nvregs;
                                vboff = ++f->nvregs;
                                uint64_t sh = (esz == 2) ? 1 : (esz == 4) ? 2 : 3;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vsh, .imm = sh }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = vboff, .a = vi, .b = vsh }));
                            }
                            LirVReg vd0 = ++f->nvregs, va0 = ++f->nvregs, vb0 = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vd0, .a = vd, .b = vboff }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = va0, .a = va, .b = vboff }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vb0, .a = vb, .b = vboff }));
                            for (int u = 0; u < 2; u++) {
                                LirVReg vdu = vd0, vau = va0, vbu = vb0;
                                if (u > 0) {
                                    LirVReg vc = ++f->nvregs;
                                    vdu = ++f->nvregs; vau = ++f->nvregs; vbu = ++f->nvregs;
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vc, .imm = 16 }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vdu, .a = vd0, .b = vc }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vau, .a = va0, .b = vc }));
                                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = vbu, .a = vb0, .b = vc }));
                                }
                                LirVReg vla = ++f->nvregs, vlb = ++f->nvregs, vres = ++f->nvregs;
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vla, .a = vau, .file_id = fl_id, .line = ln }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vlb, .a = vbu, .file_id = fl_id, .line = ln }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = vop, .ty = LT_V128, .src_ty = ety, .dst = vres, .a = vla, .b = vlb }));
                                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = vdu, .b = vres, .file_id = fl_id, .line = ln }));
                            }
                            LirVReg vstep_l = ++f->nvregs, vinxt = ++f->nvregs;
                            LirVReg vlim_pl = ++f->nvregs, vlim_l = ++f->nvregs, vcmp_l = ++f->nvregs;
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstep_l, .imm = step }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = vinxt, .a = vi, .b = vstep_l }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = vip, .b = vinxt }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vlim_pl, .slot = lim_s }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vlim_l, .a = vlim_pl }));
                            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = vcmp_l, .a = vinxt, .b = vlim_l }));
                            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmp_l, .target = b_loop, .other = b_tail };

                            /* Tail check block: `if (i < len) goto b_scal else goto exit_bb`. */
                            LirBlock tail_blk = { 0 };
                            LirVReg vitp = ++f->nvregs, vit = ++f->nvregs, vlt;
                            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vitp, .slot = i_slot }));
                            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vit, .a = vitp }));
                            if (len_is_const) {
                                vlt = ++f->nvregs;
                                vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vlt, .imm = len_const }));
                            } else {
                                LirVReg vltp = ++f->nvregs;
                                vlt = ++f->nvregs;
                                vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vltp, .slot = len_slot }));
                                vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vlt, .a = vltp }));
                            }
                            LirVReg vcmpt = ++f->nvregs;
                            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULT, .dst = vcmpt, .a = vit, .b = vlt }));
                            tail_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmpt, .target = b_scal, .other = exit_bb };

                            /* Entry block `bi`: `if (len - i >= step) goto b_chk_a else goto b_scal`. */
                            LirBlock entry_blk = { 0 };
                            LirVReg veip = ++f->nvregs, vei = ++f->nvregs, vel;
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = veip, .slot = i_slot }));
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vei, .a = veip }));
                            if (len_is_const) {
                                vel = ++f->nvregs;
                                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vel, .imm = len_const }));
                            } else {
                                LirVReg velp = ++f->nvregs;
                                vel = ++f->nvregs;
                                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = velp, .slot = len_slot }));
                                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = vel, .a = velp }));
                            }
                            LirVReg vrem = ++f->nvregs, vstep_e = ++f->nvregs, vcmpe = ++f->nvregs;
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = vrem, .a = vel, .b = vei }));
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = vstep_e, .imm = step }));
                            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = vcmpe, .a = vrem, .b = vstep_e }));
                            entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = vcmpe, .target = b_chk_a, .other = b_scal };

                            f->blocks.items[bi] = entry_blk;
                            vec_push(arena, &f->blocks, chk_a);
                            vec_push(arena, &f->blocks, chk_b);
                            vec_push(arena, &f->blocks, loop_blk);
                            vec_push(arena, &f->blocks, tail_blk);
                            vec_push(arena, &f->blocks, scalar_blk);
                            if (stats) stats->loops_vectorized++;
                            continue;
                        }
                    }
                }
            }
            #undef MATCH_CONTIG_ADDR
        }
    }

}

void lir_opt_vec_i32_minmax(Arena *arena, LirFunc *f, LirOptStats *stats)
{
    /* Pass 5e: Countdown contiguous signed i32 min/max-add vectorization:
     * `while (cap > w) { cap -= 1; a[cap] = min/max(a[cap], a[cap - w] + val); }`
     * Guards on `w >= 4 && cap - w >= 4` (so `a[cap-4..cap-1]` and `a[cap-4-w..cap-1-w]`
     * never overlap) and runs 4-wide SIMD with scalar tail fallback. */
    {
        uint32_t nb5e = f->blocks.len;
        for (uint32_t bi = 0; bi < nb5e; bi++) {
            const LirBlock *body = &f->blocks.items[bi];
            if (body->term.kind != LTERM_BR) continue;
            bool back_on_true = (body->term.target == bi && body->term.other != bi);
            bool back_on_false = (body->term.other == bi && body->term.target != bi);
            if (!back_on_true && !back_on_false) continue;
            uint32_t exit_bb = back_on_true ? body->term.other : body->term.target;
            uint32_t bn = body->insts.len;
            if (bn < 12 || bn > 64) continue;

            uint32_t nv = f->nvregs, ns = f->slots.len;
            uint32_t *vdef = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vdef);
            uint32_t *vsa  = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vsa);
            uint32_t *vld  = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vld);
            bool *visc     = arena_alloc(arena, ((size_t)nv + 1) * sizeof *visc);
            uint64_t *vcv  = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vcv);
            bool *sst      = arena_alloc(arena, ((size_t)ns + 1) * sizeof *sst);
            for (uint32_t v = 0; v <= nv; v++) { vdef[v] = UINT32_MAX; vsa[v] = UINT32_MAX; vld[v] = UINT32_MAX; visc[v] = false; vcv[v] = 0; }
            memset(sst, 0, ((size_t)ns + 1) * sizeof *sst);

            bool ok = true;
            uint32_t n_slot_st = 0, slot_st_ii = UINT32_MAX;
            uint32_t n_mem_st = 0, mem_st_ii = UINT32_MAX;
            uint32_t n_mem_ld = 0, mem_ld_iis[4] = {0};
            for (uint32_t ii = 0; ii < bn; ii++) {
                const LirInst *in = &body->insts.items[ii];
                if (in->dst && in->dst <= nv) vdef[in->dst] = ii;
                if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                    visc[in->dst] = true; vcv[in->dst] = in->imm;
                } else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->dst && in->dst <= nv && in->slot < ns) {
                    vsa[in->dst] = in->slot;
                } else if (in->op == LI_LOAD) {
                    if (in->a && in->a <= nv && vsa[in->a] != UINT32_MAX) {
                        if (in->dst && in->dst <= nv) vld[in->dst] = vsa[in->a];
                    } else {
                        if (n_mem_ld >= 2) { ok = false; break; }
                        mem_ld_iis[n_mem_ld++] = ii;
                    }
                } else if (in->op == LI_STORE) {
                    if (in->a && in->a <= nv && vsa[in->a] != UINT32_MAX) {
                        sst[vsa[in->a]] = true;
                        slot_st_ii = ii; n_slot_st++;
                    } else {
                        mem_st_ii = ii; n_mem_st++;
                    }
                } else if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT || in->op == LI_TRAP ||
                           in->op == LI_CHECK_BOUNDS || in->op == LI_CHECK_SOME ||
                           in->op == LI_MEMCPY || in->op == LI_MEMZERO) {
                    ok = false; break;
                }
            }
            if (!ok || n_slot_st != 1 || n_mem_st != 1 || n_mem_ld != 2) continue;

            /* Check `cap1 = load(cap_slot) - 1; store(cap_slot, cap1)` */
            const LirInst *cst = &body->insts.items[slot_st_ii];
            uint32_t cap_slot = vsa[cst->a];
            if (cst->ty != LT_I64 || !cst->b || cst->b > nv || vdef[cst->b] == UINT32_MAX) continue;
            const LirInst *csub = &body->insts.items[vdef[cst->b]];
            if (csub->op != LI_SUB || csub->ty != LT_I64 ||
                !csub->a || csub->a > nv || vld[csub->a] != cap_slot ||
                !csub->b || csub->b > nv || !visc[csub->b] || vcv[csub->b] != 1) continue;
            LirVReg cap1_v = csub->dst;

            /* Check branch condition: `cap1 > w` (or negated `cap1 <= w`). */
            if (!body->term.val || body->term.val > nv || vdef[body->term.val] == UINT32_MAX) continue;
            const LirInst *bcmp = &body->insts.items[vdef[body->term.val]];
            uint32_t w_slot = UINT32_MAX;
            if (bcmp->op == LI_ICMP && bcmp->src_ty == LT_I64) {
                if (back_on_true && bcmp->cond == LC_UGT && bcmp->a == cap1_v && bcmp->b <= nv)
                    w_slot = vld[bcmp->b];
                else if (back_on_true && bcmp->cond == LC_ULT && bcmp->b == cap1_v && bcmp->a <= nv)
                    w_slot = vld[bcmp->a];
                else if (back_on_false && bcmp->cond == LC_ULE && bcmp->a == cap1_v && bcmp->b <= nv)
                    w_slot = vld[bcmp->b];
                else if (back_on_false && bcmp->cond == LC_UGE && bcmp->b == cap1_v && bcmp->a <= nv)
                    w_slot = vld[bcmp->a];
            }
            if (w_slot == UINT32_MAX || sst[w_slot] || w_slot == cap_slot) continue;

            /* Check `a[cap1] = min/max(a[cap1], a[cap1 - w] + val)` */
            const LirInst *mst = &body->insts.items[mem_st_ii];
            const LirInst *ld0 = &body->insts.items[mem_ld_iis[0]];
            const LirInst *ld1 = &body->insts.items[mem_ld_iis[1]];
            if (mst->ty != LT_I32 || ld0->ty != LT_I32 || ld1->ty != LT_I32) continue;
            const LirInst *lda = (mst->a == ld0->a) ? ld0 : (mst->a == ld1->a ? ld1 : NULL);
            const LirInst *ldb = (lda == ld0) ? ld1 : (lda == ld1 ? ld0 : NULL);
            if (!lda || !ldb || !mst->b || mst->b > nv || vdef[mst->b] == UINT32_MAX) continue;
            const LirInst *sel = &body->insts.items[vdef[mst->b]];
            if (sel->op != LI_SELECT || sel->ty != LT_I32 || sel->nargs != 1) continue;
            LirVReg cv = f->call_args.items[sel->first_arg];
            if (!cv || cv > nv || vdef[cv] == UINT32_MAX) continue;
            const LirInst *ci = &body->insts.items[vdef[cv]];
            uint8_t vminmax = 255;
            LirVReg sum_v = 0;
            if (ci->op == LI_ICMP && ci->src_ty == LT_I32 &&
                sel->a == lda->dst && ci->a == lda->dst && ci->b == sel->b) {
                if (ci->cond == LC_SLT) { vminmax = LI_VSMIN; sum_v = sel->b; }
                else if (ci->cond == LC_SGT) { vminmax = LI_VSMAX; sum_v = sel->b; }
            } else if (ci->op == LI_ICMP && ci->src_ty == LT_I32 &&
                       sel->b == lda->dst && ci->b == lda->dst && ci->a == sel->a) {
                if (ci->cond == LC_SLT) { vminmax = LI_VSMIN; sum_v = sel->a; }
                else if (ci->cond == LC_SGT) { vminmax = LI_VSMAX; sum_v = sel->a; }
            }
            if (vminmax == 255 || !sum_v || sum_v > nv || vdef[sum_v] == UINT32_MAX) continue;
            const LirInst *add_in = &body->insts.items[vdef[sum_v]];
            bool add_is_ovf = (add_in->op == LI_ADD_OVF && add_in->cond == 1);
            uint32_t val_slot = UINT32_MAX;
            if ((add_is_ovf || add_in->op == LI_ADD) && add_in->ty == LT_I32) {
                if (add_in->a == ldb->dst && add_in->b && add_in->b <= nv && vld[add_in->b] != UINT32_MAX && !sst[vld[add_in->b]])
                    val_slot = vld[add_in->b];
                else if (add_in->b == ldb->dst && add_in->a && add_in->a <= nv && vld[add_in->a] != UINT32_MAX && !sst[vld[add_in->a]])
                    val_slot = vld[add_in->a];
            }
            if (val_slot == UINT32_MAX || val_slot == cap_slot) continue;

            /* Match `lda->a = base + cap1 * 4` and `ldb->a = base + (cap1 - w) * 4`. */
            uint32_t base_slot = UINT32_MAX;
            bool base_is_addr = false;
            LirVReg addrs[2] = { lda->a, ldb->a };
            LirVReg idxs[2] = { 0, 0 };
            uint32_t bases[2] = { UINT32_MAX, UINT32_MAX };
            bool base_addrs[2] = { false, false };
            for (int k = 0; k < 2; k++) {
                if (!addrs[k] || addrs[k] > nv || vdef[addrs[k]] == UINT32_MAX) break;
                const LirInst *ai = &body->insts.items[vdef[addrs[k]]];
                if (ai->op != LI_ADD || !ai->a || !ai->b || ai->a > nv || ai->b > nv) break;
                for (int ord = 0; ord < 2; ord++) {
                    LirVReg pv = ord == 0 ? ai->a : ai->b;
                    LirVReg ov = ord == 0 ? ai->b : ai->a;
                    uint32_t bs = UINT32_MAX;
                    bool is_sa = false;
                    if (vsa[pv] != UINT32_MAX) { bs = vsa[pv]; is_sa = true; }
                    else if (vld[pv] != UINT32_MAX && !sst[vld[pv]]) { bs = vld[pv]; is_sa = false; }
                    if (bs == UINT32_MAX || vdef[ov] == UINT32_MAX) continue;
                    const LirInst *oi = &body->insts.items[vdef[ov]];
                    LirVReg iv = 0;
                    if (oi->op == LI_MUL && oi->a <= nv && oi->b <= nv) {
                        if (visc[oi->b] && vcv[oi->b] == 4) iv = oi->a;
                        else if (visc[oi->a] && vcv[oi->a] == 4) iv = oi->b;
                    } else if (oi->op == LI_SHL && oi->a <= nv && oi->b <= nv && visc[oi->b] && vcv[oi->b] == 2) {
                        iv = oi->a;
                    }
                    if (iv) { bases[k] = bs; base_addrs[k] = is_sa; idxs[k] = iv; break; }
                }
            }
            if (bases[0] == UINT32_MAX || bases[0] != bases[1] || base_addrs[0] != base_addrs[1]) continue;
            if (idxs[0] != cap1_v || !idxs[1] || idxs[1] > nv || vdef[idxs[1]] == UINT32_MAX) continue;
            const LirInst *bsub = &body->insts.items[vdef[idxs[1]]];
            if (bsub->op != LI_SUB || bsub->ty != LT_I64 || bsub->a != cap1_v ||
                !bsub->b || bsub->b > nv || vld[bsub->b] != w_slot) continue;
            base_slot = bases[0];
            base_is_addr = base_addrs[0];

            /* All checks passed! Emit guarded 4-wide SIMD countdown loop + scalar tail. */
            uint32_t fl_id = add_in->file_id, ln = add_in->line;
            LirBlock scalar_blk = { 0 };
            for (uint32_t ii = 0; ii < bn; ii++) vec_push(arena, &scalar_blk.insts, body->insts.items[ii]);
            scalar_blk.term = body->term;

            LirSlotId base_w_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId vlim_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId vval_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16 }));

            uint32_t b_init = f->blocks.len;
            uint32_t b_loop = b_init + 1;
            uint32_t b_tail = b_init + 2;
            uint32_t b_scal = b_init + 3;
            if (back_on_true) scalar_blk.term.target = b_scal;
            else scalar_blk.term.other = b_scal;

            /* entry_blk: if (w >= 4 && cap - w >= 4) goto b_init else goto b_scal */
            LirBlock entry_blk = { 0 };
            LirVReg epc = ++f->nvregs, ec = ++f->nvregs, epw = ++f->nvregs, ew = ++f->nvregs;
            LirVReg erem = ++f->nvregs, ec4 = ++f->nvregs, eok1 = ++f->nvregs, eok2 = ++f->nvregs, eok = ++f->nvregs;
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = epc, .slot = cap_slot }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ec, .a = epc }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = epw, .slot = w_slot }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ew, .a = epw }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = erem, .a = ec, .b = ew }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ec4, .imm = 4 }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = eok1, .a = ew, .b = ec4 }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = eok2, .a = erem, .b = ec4 }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_AND, .ty = LT_I8, .dst = eok, .a = eok1, .b = eok2 }));
            entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = eok, .target = b_init, .other = b_scal };

            /* init_blk: base_w = base - w*4; vlim = w + 4; vval = dup.4s(val); goto b_loop */
            LirBlock init_blk = { 0 };
            LirVReg ibase = ++f->nvregs;
            if (base_is_addr) {
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ibase, .slot = base_slot }));
            } else {
                LirVReg ibp = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ibp, .slot = base_slot }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ibase, .a = ibp }));
            }
            LirVReg ipw = ++f->nvregs, iw = ++f->nvregs, ic4 = ++f->nvregs, iwb = ++f->nvregs, ibw = ++f->nvregs, ipbw = ++f->nvregs;
            LirVReg ilim = ++f->nvregs, iplim = ++f->nvregs, ipval = ++f->nvregs, ival = ++f->nvregs, ivq = ++f->nvregs, ipvv = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipw, .slot = w_slot }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = iw, .a = ipw }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ic4, .imm = 4 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = iwb, .a = iw, .b = ic4 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_PTR, .dst = ibw, .a = ibase, .b = iwb }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipbw, .slot = base_w_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = ipbw, .b = ibw }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = ilim, .a = iw, .b = ic4 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = iplim, .slot = vlim_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = iplim, .b = ilim }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipval, .slot = val_slot }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = ival, .a = ipval }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = LT_I32, .dst = ivq, .a = ival }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipvv, .slot = vval_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = ipvv, .b = ivq }));
            init_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_loop };

            /* loop_blk: cap -= 4; a[cap..cap+3] = min/max(a[cap..cap+3], a_w[cap..cap+3] + vval) */
            LirBlock loop_blk = { 0 };
            LirVReg lpc = ++f->nvregs, lc = ++f->nvregs, lc4 = ++f->nvregs, lnc = ++f->nvregs;
            LirVReg lbase = ++f->nvregs, lpbw = ++f->nvregs, lbw = ++f->nvregs, loff = ++f->nvregs;
            LirVReg laa = ++f->nvregs, lab = ++f->nvregs, lqa = ++f->nvregs, lqb = ++f->nvregs;
            LirVReg lpvv = ++f->nvregs, lvv = ++f->nvregs, lqs = ++f->nvregs, lqr = ++f->nvregs;
            LirVReg lplim = ++f->nvregs, llim = ++f->nvregs, lgo = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpc, .slot = cap_slot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lc, .a = lpc }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lc4, .imm = 4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = lnc, .a = lc, .b = lc4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = lpc, .b = lnc }));
            if (base_is_addr) {
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lbase, .slot = base_slot }));
            } else {
                LirVReg lbp = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lbp, .slot = base_slot }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lbase, .a = lbp }));
            }
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpbw, .slot = base_w_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lbw, .a = lpbw }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = loff, .a = lnc, .b = lc4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = laa, .a = lbase, .b = loff }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = lab, .a = lbw, .b = loff }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lqa, .a = laa, .file_id = fl_id, .line = ln }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lqb, .a = lab, .file_id = fl_id, .line = ln }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpvv, .slot = vval_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lvv, .a = lpvv }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = add_is_ovf ? LI_VADD_OVF : LI_VADD, .ty = LT_V128, .src_ty = LT_I32, .dst = lqs, .a = lqb, .b = lvv, .file_id = fl_id, .line = ln }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = vminmax, .ty = LT_V128, .src_ty = LT_I32, .dst = lqr, .a = lqa, .b = lqs, .file_id = fl_id, .line = ln }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = laa, .b = lqr, .file_id = fl_id, .line = ln }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lplim, .slot = vlim_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = llim, .a = lplim }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = lgo, .a = lnc, .b = llim }));
            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = lgo, .target = b_loop, .other = b_tail };

            /* tail_blk: if (cap > w) goto b_scal else goto exit_bb */
            LirBlock tail_blk = { 0 };
            LirVReg tpc = ++f->nvregs, tc = ++f->nvregs, tpw = ++f->nvregs, tw = ++f->nvregs, tgo = ++f->nvregs;
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tpc, .slot = cap_slot }));
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tc, .a = tpc }));
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tpw, .slot = w_slot }));
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tw, .a = tpw }));
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGT, .dst = tgo, .a = tc, .b = tw }));
            tail_blk.term = (LirTerm){ .kind = LTERM_BR, .val = tgo, .target = b_scal, .other = exit_bb };

            f->blocks.items[bi] = entry_blk;
            vec_push(arena, &f->blocks, init_blk);
            vec_push(arena, &f->blocks, loop_blk);
            vec_push(arena, &f->blocks, tail_blk);
            vec_push(arena, &f->blocks, scalar_blk);
            if (stats) stats->loops_vectorized++;
        }
    }

    /* Pass 5f: Scalar signed i32 min/max reduction with contiguous + strided loads:
     * `for (k in lo..=hi) { acc = min/max(acc, a[k] + *col_ptr + c[k+off] * inv); col_ptr += stride; }`
     * Vectorizes 4-wide using `LI_LOAD.v128`, `LI_VPACK4_I32`, `LI_VMUL`, `LI_VADD`,
     * `LI_VSMIN`/`LI_VSMAX`, and horizontal `LI_VSMINV`, with scalar tail fallback. */
    {
        uint32_t nb5f = f->blocks.len;
        for (uint32_t bi = 0; bi < nb5f; bi++) {
            const LirBlock *body = &f->blocks.items[bi];
            if (body->term.kind != LTERM_BR) continue;
            uint32_t exit_bb = body->term.target;
            uint32_t latch_bi = body->term.other;
            if (latch_bi >= nb5f || latch_bi == bi || exit_bb == bi) continue;
            const LirBlock *latch = &f->blocks.items[latch_bi];
            if (latch->term.kind != LTERM_JMP || latch->term.target != bi) continue;
            uint32_t bn = body->insts.len, ln_i = latch->insts.len;
            if (bn < 15 || bn > 80 || ln_i < 8 || ln_i > 24) continue;

            uint32_t nv = f->nvregs, ns = f->slots.len;
            /* Parse latch: must update exactly 2 slots: `iv_slot += 1` (i64) and `col_slot += stride` (ptr). */
            uint32_t iv_slot = UINT32_MAX, col_slot = UINT32_MAX;
            uint64_t col_stride = 0;
            {
                uint32_t l_sa[32], l_ld[32];
                bool l_isc[32]; uint64_t l_cv[32];
                uint32_t l_st_cnt = 0;
                bool l_ok = true;
                for (uint32_t ii = 0; ii < ln_i; ii++) {
                    const LirInst *in = &latch->insts.items[ii];
                    l_sa[ii] = UINT32_MAX; l_ld[ii] = UINT32_MAX; l_isc[ii] = false; l_cv[ii] = 0;
                    if (in->op == LI_CONST) { l_isc[ii] = true; l_cv[ii] = in->imm; }
                    else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < ns) l_sa[ii] = in->slot;
                    else if (in->op == LI_LOAD) {
                        uint32_t s = UINT32_MAX;
                        for (int32_t k = (int32_t)ii - 1; k >= 0; k--)
                            if (latch->insts.items[k].dst == in->a) { s = l_sa[k]; break; }
                        if (s == UINT32_MAX) { l_ok = false; break; }
                        l_ld[ii] = s;
                    } else if (in->op == LI_STORE) {
                        uint32_t s = UINT32_MAX;
                        int32_t vi = -1;
                        for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                            if (latch->insts.items[k].dst == in->a) s = l_sa[k];
                            if (latch->insts.items[k].dst == in->b) vi = k;
                        }
                        if (s == UINT32_MAX || vi < 0) { l_ok = false; break; }
                        const LirInst *add = &latch->insts.items[vi];
                        if (add->op != LI_ADD) { l_ok = false; break; }
                        uint32_t ls = UINT32_MAX; bool has_c = false; uint64_t cv = 0;
                        for (int32_t k = vi - 1; k >= 0; k--) {
                            if (latch->insts.items[k].dst == add->a && l_ld[k] == s) ls = s;
                            if (latch->insts.items[k].dst == add->b && l_isc[k]) { has_c = true; cv = l_cv[k]; }
                        }
                        if (ls != s || !has_c || cv == 0) { l_ok = false; break; }
                        if (in->ty == LT_I64 && cv == 1 && iv_slot == UINT32_MAX) iv_slot = s;
                        else if (in->ty == LT_PTR && cv > 0 && cv <= 4096 && col_slot == UINT32_MAX) { col_slot = s; col_stride = cv; }
                        else { l_ok = false; break; }
                        l_st_cnt++;
                    } else if (in->op != LI_ADD) { l_ok = false; break; }
                }
                if (!l_ok || l_st_cnt != 2 || iv_slot == UINT32_MAX || col_slot == UINT32_MAX) continue;
            }

            /* Parse body block. */
            uint32_t *vdef = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vdef);
            uint32_t *vsa  = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vsa);
            uint32_t *vld  = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vld);
            bool *visc     = arena_alloc(arena, ((size_t)nv + 1) * sizeof *visc);
            uint64_t *vcv  = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vcv);
            bool *sst      = arena_alloc(arena, ((size_t)ns + 1) * sizeof *sst);
            for (uint32_t v = 0; v <= nv; v++) { vdef[v] = UINT32_MAX; vsa[v] = UINT32_MAX; vld[v] = UINT32_MAX; visc[v] = false; vcv[v] = 0; }
            memset(sst, 0, ((size_t)ns + 1) * sizeof *sst);

            bool ok = true;
            uint32_t n_slot_st = 0, slot_st_ii = UINT32_MAX;
            uint32_t n_mem_ld = 0, mem_ld_iis[4] = {0};
            for (uint32_t ii = 0; ii < bn; ii++) {
                const LirInst *in = &body->insts.items[ii];
                if (in->dst && in->dst <= nv) vdef[in->dst] = ii;
                if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                    visc[in->dst] = true; vcv[in->dst] = in->imm;
                } else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->dst && in->dst <= nv && in->slot < ns) {
                    vsa[in->dst] = in->slot;
                } else if (in->op == LI_LOAD) {
                    if (in->a && in->a <= nv && vsa[in->a] != UINT32_MAX) {
                        if (in->dst && in->dst <= nv) vld[in->dst] = vsa[in->a];
                    } else {
                        if (n_mem_ld >= 3 || in->ty != LT_I32) { ok = false; break; }
                        mem_ld_iis[n_mem_ld++] = ii;
                    }
                } else if (in->op == LI_STORE) {
                    if (in->a && in->a <= nv && vsa[in->a] != UINT32_MAX) {
                        sst[vsa[in->a]] = true; slot_st_ii = ii; n_slot_st++;
                    } else { ok = false; break; }
                } else if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT || in->op == LI_TRAP ||
                           in->op == LI_CHECK_BOUNDS || in->op == LI_CHECK_SOME ||
                           in->op == LI_MEMCPY || in->op == LI_MEMZERO) {
                    ok = false; break;
                }
            }
            if (!ok || n_slot_st != 1 || n_mem_ld != 3) continue;

            /* Check branch condition: `load(iv_slot) == load(end_slot)` exits to exit_bb. */
            if (!body->term.val || body->term.val > nv || vdef[body->term.val] == UINT32_MAX) continue;
            const LirInst *bcmp = &body->insts.items[vdef[body->term.val]];
            uint32_t end_slot = UINT32_MAX;
            if (bcmp->op == LI_ICMP && bcmp->src_ty == LT_I64 && bcmp->cond == LC_EQ) {
                if (bcmp->a <= nv && bcmp->b <= nv && vld[bcmp->a] == iv_slot && vld[bcmp->b] != UINT32_MAX)
                    end_slot = vld[bcmp->b];
                else if (bcmp->a <= nv && bcmp->b <= nv && vld[bcmp->b] == iv_slot && vld[bcmp->a] != UINT32_MAX)
                    end_slot = vld[bcmp->a];
            }
            if (end_slot == UINT32_MAX || sst[end_slot] || end_slot == iv_slot || end_slot == col_slot) continue;

            /* Check `acc = min/max(acc, tot)` */
            const LirInst *ast = &body->insts.items[slot_st_ii];
            uint32_t acc_slot = vsa[ast->a];
            if (ast->ty != LT_I32 || acc_slot == iv_slot || acc_slot == col_slot || acc_slot == end_slot) continue;
            if (!ast->b || ast->b > nv || vdef[ast->b] == UINT32_MAX) continue;
            const LirInst *sel = &body->insts.items[vdef[ast->b]];
            if (sel->op != LI_SELECT || sel->ty != LT_I32 || sel->nargs != 1) continue;
            LirVReg cv = f->call_args.items[sel->first_arg];
            if (!cv || cv > nv || vdef[cv] == UINT32_MAX) continue;
            const LirInst *ci = &body->insts.items[vdef[cv]];
            uint8_t vminmax = 255;
            uint8_t red_cond = 0;
            LirVReg tot_v = 0;
            if (ci->op == LI_ICMP && ci->src_ty == LT_I32 &&
                sel->a <= nv && vld[sel->a] == acc_slot && ci->a == sel->a && ci->b == sel->b) {
                if (ci->cond == LC_SLT) { vminmax = LI_VSMIN; red_cond = 0; tot_v = sel->b; }
                else if (ci->cond == LC_SGT) { vminmax = LI_VSMAX; red_cond = 1; tot_v = sel->b; }
            } else if (ci->op == LI_ICMP && ci->src_ty == LT_I32 &&
                       sel->b <= nv && vld[sel->b] == acc_slot && ci->b == sel->b && ci->a == sel->a) {
                if (ci->cond == LC_SLT) { vminmax = LI_VSMIN; red_cond = 0; tot_v = sel->a; }
                else if (ci->cond == LC_SGT) { vminmax = LI_VSMAX; red_cond = 1; tot_v = sel->a; }
            }
            if (vminmax == 255 || !tot_v || tot_v > nv || vdef[tot_v] == UINT32_MAX) continue;

            /* Classify the 3 i32 loads: 1 strided (`*load(col_slot)`) + 2 contiguous (`base + (k + off) * 4`). */
            LirVReg ld_col_v = 0, ld_a_v = 0, ld_c_v = 0;
            uint32_t base_a_s = UINT32_MAX, base_c_s = UINT32_MAX;
            bool base_a_sa = false, base_c_sa = false;
            uint64_t off_a = 0, off_c = 0;
            bool cls_ok = true;
            for (uint32_t m = 0; m < 3; m++) {
                const LirInst *ld = &body->insts.items[mem_ld_iis[m]];
                if (ld->a && ld->a <= nv && vld[ld->a] == col_slot) {
                    if (ld_col_v) { cls_ok = false; break; }
                    ld_col_v = ld->dst;
                    continue;
                }
                if (!ld->a || ld->a > nv || vdef[ld->a] == UINT32_MAX) { cls_ok = false; break; }
                const LirInst *ai = &body->insts.items[vdef[ld->a]];
                if (ai->op != LI_ADD || !ai->a || !ai->b || ai->a > nv || ai->b > nv) { cls_ok = false; break; }
                uint32_t bs = UINT32_MAX; bool is_sa = false; uint64_t coff = 0; bool matched = false;
                for (int ord = 0; ord < 2 && !matched; ord++) {
                    LirVReg pv = ord == 0 ? ai->a : ai->b;
                    LirVReg ov = ord == 0 ? ai->b : ai->a;
                    if (vsa[pv] != UINT32_MAX) { bs = vsa[pv]; is_sa = true; }
                    else if (vld[pv] != UINT32_MAX && !sst[vld[pv]]) { bs = vld[pv]; is_sa = false; }
                    else continue;
                    if (vdef[ov] == UINT32_MAX) continue;
                    const LirInst *oi = &body->insts.items[vdef[ov]];
                    LirVReg iv = 0;
                    if (oi->op == LI_MUL && oi->a <= nv && oi->b <= nv) {
                        if (visc[oi->b] && vcv[oi->b] == 4) iv = oi->a;
                        else if (visc[oi->a] && vcv[oi->a] == 4) iv = oi->b;
                    } else if (oi->op == LI_SHL && oi->a <= nv && oi->b <= nv && visc[oi->b] && vcv[oi->b] == 2) {
                        iv = oi->a;
                    }
                    if (!iv || iv > nv) continue;
                    if (vld[iv] == iv_slot) { coff = 0; matched = true; }
                    else if (vdef[iv] != UINT32_MAX) {
                        const LirInst *ia = &body->insts.items[vdef[iv]];
                        if (ia->op == LI_ADD && ia->a <= nv && ia->b <= nv) {
                            if (vld[ia->a] == iv_slot && visc[ia->b] && vcv[ia->b] <= 16) { coff = vcv[ia->b]; matched = true; }
                            else if (vld[ia->b] == iv_slot && visc[ia->a] && vcv[ia->a] <= 16) { coff = vcv[ia->a]; matched = true; }
                        }
                    }
                }
                if (!matched) { cls_ok = false; break; }
                if (!ld_a_v) { ld_a_v = ld->dst; base_a_s = bs; base_a_sa = is_sa; off_a = coff; }
                else if (!ld_c_v) { ld_c_v = ld->dst; base_c_s = bs; base_c_sa = is_sa; off_c = coff; }
                else { cls_ok = false; break; }
            }
            if (!cls_ok || !ld_col_v || !ld_a_v || !ld_c_v) continue;

            /* Match `tot = (ld_a + ld_col) + (ld_c * inv_mul)` (swapping ld_a/ld_c if needed). */
            const LirInst *tadd = &body->insts.items[vdef[tot_v]];
            if (tadd->op != LI_ADD || tadd->ty != LT_I32 || !tadd->a || !tadd->b || tadd->a > nv || tadd->b > nv) continue;
            LirVReg mul_v = 0, sum_v = 0;
            if (vdef[tadd->a] != UINT32_MAX && body->insts.items[vdef[tadd->a]].op == LI_MUL &&
                vdef[tadd->b] != UINT32_MAX && body->insts.items[vdef[tadd->b]].op == LI_ADD) {
                mul_v = tadd->a; sum_v = tadd->b;
            } else if (vdef[tadd->b] != UINT32_MAX && body->insts.items[vdef[tadd->b]].op == LI_MUL &&
                       vdef[tadd->a] != UINT32_MAX && body->insts.items[vdef[tadd->a]].op == LI_ADD) {
                mul_v = tadd->b; sum_v = tadd->a;
            }
            if (!mul_v || !sum_v) continue;
            const LirInst *minst = &body->insts.items[vdef[mul_v]];
            const LirInst *sinst = &body->insts.items[vdef[sum_v]];
            if (minst->ty != LT_I32 || sinst->ty != LT_I32) continue;
            /* Ensure `ld_c` is the one multiplied by `inv_mul`, and `ld_a` + `ld_col` are summed. */
            if (minst->a == ld_a_v || minst->b == ld_a_v) {
                LirVReg tv = ld_a_v; ld_a_v = ld_c_v; ld_c_v = tv;
                uint32_t ts = base_a_s; base_a_s = base_c_s; base_c_s = ts;
                bool tsa = base_a_sa; base_a_sa = base_c_sa; base_c_sa = tsa;
                uint64_t to = off_a; off_a = off_c; off_c = to;
            }
            if (!((sinst->a == ld_a_v && sinst->b == ld_col_v) || (sinst->a == ld_col_v && sinst->b == ld_a_v))) continue;
            LirVReg inv_v = 0;
            uint32_t inv_slot = UINT32_MAX;
            if (minst->a == ld_c_v && minst->b && minst->b <= nv) inv_v = minst->b;
            else if (minst->b == ld_c_v && minst->a && minst->a <= nv) inv_v = minst->a;
            else continue;
            if (vdef[inv_v] != UINT32_MAX) {
                if (vld[inv_v] != UINT32_MAX && !sst[vld[inv_v]]) { inv_slot = vld[inv_v]; inv_v = 0; }
                else continue; /* not loop-invariant */
            }

            /* All checks passed! Emit 4-wide SIMD reduction loop + horizontal reduce + scalar tail. */
            LirBlock scalar_blk = { 0 };
            for (uint32_t ii = 0; ii < bn; ii++) vec_push(arena, &scalar_blk.insts, body->insts.items[ii]);
            scalar_blk.term = body->term;

            LirSlotId vbest_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16 }));
            LirSlotId vinv_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 16, .align = 16 }));
            LirSlotId endv_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId bc_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId ba_s = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));

            uint32_t b_init = f->blocks.len;
            uint32_t b_loop = b_init + 1;
            uint32_t b_red  = b_init + 2;
            uint32_t b_scal = b_init + 3;
            f->blocks.items[latch_bi].term.target = b_scal;

            /* entry_blk: if (end_incl - k >= 3) goto b_init else goto b_scal */
            LirBlock entry_blk = { 0 };
            LirVReg epk = ++f->nvregs, ek = ++f->nvregs, epe = ++f->nvregs, ee = ++f->nvregs;
            LirVReg ediff = ++f->nvregs, ec3 = ++f->nvregs, eok = ++f->nvregs;
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = epk, .slot = iv_slot }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ek, .a = epk }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = epe, .slot = end_slot }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ee, .a = epe }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = ediff, .a = ee, .b = ek }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ec3, .imm = 3 }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_UGE, .dst = eok, .a = ediff, .b = ec3 }));
            entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = eok, .target = b_init, .other = b_scal };

            /* init_blk: vbest = dup(acc), vinv = dup(inv_mul), end_vec = end - 3, base_a_off, base_c_off */
            LirBlock init_blk = { 0 };
            LirVReg ipa = ++f->nvregs, ia = ++f->nvregs, ivb = ++f->nvregs, ipvb = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipa, .slot = acc_slot }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = ia, .a = ipa }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = LT_I32, .dst = ivb, .a = ia }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipvb, .slot = vbest_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = ipvb, .b = ivb }));
            LirVReg iinv = inv_v;
            if (inv_slot != UINT32_MAX) {
                LirVReg ipi = ++f->nvregs; iinv = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipi, .slot = inv_slot }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = iinv, .a = ipi }));
            }
            LirVReg ivi = ++f->nvregs, ipvi = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = LT_I32, .dst = ivi, .a = iinv }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipvi, .slot = vinv_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = ipvi, .b = ivi }));
            LirVReg ipe = ++f->nvregs, ie = ++f->nvregs, ic3 = ++f->nvregs, iev = ++f->nvregs, ipev = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipe, .slot = end_slot }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ie, .a = ipe }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ic3, .imm = 3 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = iev, .a = ie, .b = ic3 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipev, .slot = endv_s }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ipev, .b = iev }));
            /* Hoist base_a + off_a*4 and base_c + off_c*4 */
            for (int which = 0; which < 2; which++) {
                uint32_t bs = which == 0 ? base_a_s : base_c_s;
                bool is_sa = which == 0 ? base_a_sa : base_c_sa;
                uint64_t off = (which == 0 ? off_a : off_c) * 4u;
                LirSlotId dst_s = which == 0 ? ba_s : bc_s;
                LirVReg ib = ++f->nvregs;
                if (is_sa) {
                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ib, .slot = bs, .imm = off }));
                } else {
                    LirVReg ibp = ++f->nvregs;
                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ibp, .slot = bs }));
                    vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ib, .a = ibp }));
                    if (off) {
                        LirVReg ico = ++f->nvregs, ib2 = ++f->nvregs;
                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ico, .imm = off }));
                        vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = ib2, .a = ib, .b = ico }));
                        ib = ib2;
                    }
                }
                LirVReg idp = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = idp, .slot = dst_s }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = idp, .b = ib }));
            }
            init_blk.term = (LirTerm){ .kind = LTERM_JMP, .target = b_loop };

            /* loop_blk: 4-wide NEON/SSE2 min/max reduction */
            LirBlock loop_blk = { 0 };
            LirVReg lpk = ++f->nvregs, lk = ++f->nvregs, lc4 = ++f->nvregs, loff = ++f->nvregs;
            LirVReg lpba = ++f->nvregs, lba = ++f->nvregs, laa = ++f->nvregs, lqa = ++f->nvregs;
            LirVReg lpbc = ++f->nvregs, lbc = ++f->nvregs, lac = ++f->nvregs, lqc = ++f->nvregs;
            LirVReg lpcp = ++f->nvregs, lcp = ++f->nvregs;
            LirVReg lqcol = ++f->nvregs, lpvi = ++f->nvregs, lvi = ++f->nvregs, lqmul = ++f->nvregs;
            LirVReg lqsum = ++f->nvregs, lqtot = ++f->nvregs, lpvb = ++f->nvregs, lvb = ++f->nvregs, lvb2 = ++f->nvregs;
            LirVReg lk4 = ++f->nvregs, lcs4 = ++f->nvregs, lcp4 = ++f->nvregs, lpev = ++f->nvregs, lev = ++f->nvregs, lgo = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpk, .slot = iv_slot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lk, .a = lpk }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lc4, .imm = 4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = loff, .a = lk, .b = lc4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpba, .slot = ba_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lba, .a = lpba }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = laa, .a = lba, .b = loff }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lqa, .a = laa }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpbc, .slot = bc_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lbc, .a = lpbc }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = lac, .a = lbc, .b = loff }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lqc, .a = lac }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpcp, .slot = col_slot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lcp, .a = lpcp }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VGATHER4_I32, .ty = LT_V128, .dst = lqcol, .a = lcp, .imm = col_stride }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpvi, .slot = vinv_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lvi, .a = lpvi }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VMUL, .ty = LT_V128, .src_ty = LT_I32, .dst = lqmul, .a = lqc, .b = lvi }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = LT_I32, .dst = lqsum, .a = lqa, .b = lqcol }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_VADD, .ty = LT_V128, .src_ty = LT_I32, .dst = lqtot, .a = lqsum, .b = lqmul }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpvb, .slot = vbest_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = lvb, .a = lpvb }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = vminmax, .ty = LT_V128, .src_ty = LT_I32, .dst = lvb2, .a = lvb, .b = lqtot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_V128, .a = lpvb, .b = lvb2 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = lk4, .a = lk, .b = lc4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = lpk, .b = lk4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lcs4, .imm = col_stride * 4u }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = lcp4, .a = lcp, .b = lcs4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = lpcp, .b = lcp4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpev, .slot = endv_s }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lev, .a = lpev }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = lgo, .a = lk4, .b = lev }));
            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = lgo, .target = b_loop, .other = b_red };

            /* red_blk: acc = sminv/smaxv(vbest); if (k <= end_incl) goto b_scal else goto exit_bb */
            LirBlock red_blk = { 0 };
            LirVReg rpvb = ++f->nvregs, rvb = ++f->nvregs, rres = ++f->nvregs, rpa = ++f->nvregs;
            LirVReg rpk = ++f->nvregs, rk = ++f->nvregs, rpe = ++f->nvregs, re = ++f->nvregs, rgo = ++f->nvregs;
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rpvb, .slot = vbest_s }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = rvb, .a = rpvb }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_VSMINV, .ty = LT_I32, .cond = red_cond, .dst = rres, .a = rvb }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rpa, .slot = acc_slot }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I32, .a = rpa, .b = rres }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rpk, .slot = iv_slot }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = rk, .a = rpk }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rpe, .slot = end_slot }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = re, .a = rpe }));
            vec_push(arena, &red_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = rgo, .a = rk, .b = re }));
            red_blk.term = (LirTerm){ .kind = LTERM_BR, .val = rgo, .target = b_scal, .other = exit_bb };

            f->blocks.items[bi] = entry_blk;
            vec_push(arena, &f->blocks, init_blk);
            vec_push(arena, &f->blocks, loop_blk);
            vec_push(arena, &f->blocks, red_blk);
            vec_push(arena, &f->blocks, scalar_blk);
            if (stats) stats->loops_vectorized++;
        }
    }

    /* Pass 5f: General 4x unrolling of tight single-block bottom-tested strided-store loops:
     *   do { base[idx] = val; idx += step; } while (idx <= limit);   (or idx < limit, unsigned)
     * Breaks the 1-taken-branch-per-cycle bottleneck on scalar strided fills (e.g. sieve loops)
     * and hoists non-zero constant store values into a preheader slot. */
    {
        uint32_t nb5f = f->blocks.len;
        for (uint32_t bi = 0; bi < nb5f; bi++) {
            const LirBlock *body = &f->blocks.items[bi];
            if (body->term.kind != LTERM_BR) continue;
            bool back_on_true = (body->term.target == bi && body->term.other != bi);
            bool back_on_false = (body->term.other == bi && body->term.target != bi);
            if (!back_on_true && !back_on_false) continue;
            uint32_t exit_bb = back_on_true ? body->term.other : body->term.target;
            uint32_t bn = body->insts.len;
            if (bn < 8 || bn > 24) continue;

            uint32_t nv = f->nvregs;
            uint32_t *vdef = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vdef);
            uint32_t *vsa = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vsa);
            uint32_t *vld = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vld);
            bool *visc = arena_alloc(arena, ((size_t)nv + 1) * sizeof *visc);
            uint64_t *vcv = arena_alloc(arena, ((size_t)nv + 1) * sizeof *vcv);
            for (uint32_t v = 0; v <= nv; v++) {
                vdef[v] = UINT32_MAX; vsa[v] = UINT32_MAX; vld[v] = UINT32_MAX;
                visc[v] = false; vcv[v] = 0;
            }

            bool ok = true;
            uint32_t n_slot_st = 0, slot_st_ii = UINT32_MAX;
            uint32_t n_mem_st = 0, mem_st_ii = UINT32_MAX;
            for (uint32_t ii = 0; ii < bn; ii++) {
                const LirInst *in = &body->insts.items[ii];
                if (in->dst && in->dst <= nv) vdef[in->dst] = ii;
                if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->dst && in->dst <= nv) {
                    vsa[in->dst] = in->slot;
                } else if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                    visc[in->dst] = true;
                    vcv[in->dst] = in->imm;
                } else if (in->op == LI_LOAD) {
                    if (in->a && in->a <= nv && vsa[in->a] != UINT32_MAX) {
                        if (in->dst && in->dst <= nv) vld[in->dst] = vsa[in->a];
                    } else {
                        ok = false; break;
                    }
                } else if (in->op == LI_STORE) {
                    if (in->a && in->a <= nv && vsa[in->a] != UINT32_MAX) {
                        n_slot_st++; slot_st_ii = ii;
                    } else {
                        n_mem_st++; mem_st_ii = ii;
                    }
                } else if (in->op == LI_ADD || in->op == LI_MUL || in->op == LI_SHL || in->op == LI_ICMP) {
                    /* allowed pure ops */
                } else {
                    ok = false; break;
                }
            }
            if (!ok || n_slot_st != 1 || n_mem_st != 1) continue;

            const LirInst *st_idx = &body->insts.items[slot_st_ii];
            const LirInst *st_mem = &body->insts.items[mem_st_ii];
            if (st_idx->ty != LT_I64) continue;
            uint32_t idx_slot = vsa[st_idx->a];
            uint8_t st_ty = st_mem->ty;
            uint64_t elem_sz = 0;
            uint32_t elem_sh = 0;
            if (st_ty == LT_I8) { elem_sz = 1; elem_sh = 0; }
            else if (st_ty == LT_I16) { elem_sz = 2; elem_sh = 1; }
            else if (st_ty == LT_I32) { elem_sz = 4; elem_sh = 2; }
            else if (st_ty == LT_I64) { elem_sz = 8; elem_sh = 3; }
            else continue;

            /* idx_next = idx + step */
            LirVReg idx_next_v = st_idx->b;
            if (!idx_next_v || idx_next_v > nv || vdef[idx_next_v] == UINT32_MAX) continue;
            const LirInst *add_idx = &body->insts.items[vdef[idx_next_v]];
            if (add_idx->op != LI_ADD || add_idx->ty != LT_I64) continue;
            LirVReg idx_v = 0, step_v = 0;
            if (add_idx->a <= nv && vld[add_idx->a] == idx_slot) {
                idx_v = add_idx->a; step_v = add_idx->b;
            } else if (add_idx->b <= nv && vld[add_idx->b] == idx_slot) {
                idx_v = add_idx->b; step_v = add_idx->a;
            } else continue;
            if (!step_v || step_v > nv) continue;
            bool step_is_const = visc[step_v];
            uint64_t step_c = vcv[step_v];
            uint32_t step_slot = vld[step_v];
            if (!step_is_const && (step_slot == UINT32_MAX || step_slot == idx_slot)) continue;
            if (step_is_const && step_c == 0) continue;

            /* st_mem address: base + scale(idx) */
            LirVReg addr_v = st_mem->a;
            if (!addr_v || addr_v > nv || vdef[addr_v] == UINT32_MAX) continue;
            const LirInst *add_addr = &body->insts.items[vdef[addr_v]];
            if (add_addr->op != LI_ADD) continue;
            LirVReg base_v = 0, off_v = 0;
            for (int side = 0; side < 2; side++) {
                LirVReg cand_base = side == 0 ? add_addr->a : add_addr->b;
                LirVReg cand_off  = side == 0 ? add_addr->b : add_addr->a;
                bool base_ok = (cand_base <= nv && (vsa[cand_base] != UINT32_MAX ||
                                (vld[cand_base] != UINT32_MAX && vld[cand_base] != idx_slot)));
                bool off_ok = false;
                if (elem_sz == 1) {
                    off_ok = (cand_off == idx_v || (cand_off <= nv && vld[cand_off] == idx_slot));
                } else if (cand_off <= nv && vdef[cand_off] != UINT32_MAX) {
                    const LirInst *oi = &body->insts.items[vdef[cand_off]];
                    if (oi->op == LI_MUL && oi->ty == LT_I64) {
                        if ((oi->a == idx_v || (oi->a <= nv && vld[oi->a] == idx_slot)) &&
                            oi->b <= nv && visc[oi->b] && vcv[oi->b] == elem_sz) off_ok = true;
                        else if ((oi->b == idx_v || (oi->b <= nv && vld[oi->b] == idx_slot)) &&
                            oi->a <= nv && visc[oi->a] && vcv[oi->a] == elem_sz) off_ok = true;
                    } else if (oi->op == LI_SHL && oi->ty == LT_I64) {
                        if ((oi->a == idx_v || (oi->a <= nv && vld[oi->a] == idx_slot)) &&
                            oi->b <= nv && visc[oi->b] && vcv[oi->b] == elem_sh) off_ok = true;
                    }
                }
                if (base_ok && off_ok) { base_v = cand_base; off_v = cand_off; break; }
            }
            if (!base_v || !off_v) continue;
            bool base_is_slot_addr = (vsa[base_v] != UINT32_MAX);
            uint32_t base_slot = base_is_slot_addr ? vsa[base_v] : vld[base_v];

            /* st_mem value: const or invariant slot load */
            LirVReg val_v = st_mem->b;
            if (!val_v || val_v > nv) continue;
            bool val_is_const = visc[val_v];
            uint64_t val_c = vcv[val_v];
            uint32_t val_slot = vld[val_v];
            if (!val_is_const && (val_slot == UINT32_MAX || val_slot == idx_slot)) continue;

            /* branch condition: unsigned idx_next <= limit or idx_next < limit */
            LirVReg cv = body->term.val;
            if (!cv || cv > nv || vdef[cv] == UINT32_MAX) continue;
            const LirInst *ci = &body->insts.items[vdef[cv]];
            if (ci->op != LI_ICMP || ci->src_ty != LT_I64) continue;
            uint8_t cond = ci->cond;
            LirVReg lim_v = 0;
            if (ci->a == idx_next_v) {
                lim_v = ci->b;
            } else if (ci->b == idx_next_v) {
                lim_v = ci->a;
                if (cond == LC_ULT) cond = LC_UGT;
                else if (cond == LC_ULE) cond = LC_UGE;
                else if (cond == LC_UGT) cond = LC_ULT;
                else if (cond == LC_UGE) cond = LC_ULE;
                else continue;
            } else continue;
            if (back_on_false) {
                if (cond == LC_ULT) cond = LC_UGE;
                else if (cond == LC_ULE) cond = LC_UGT;
                else if (cond == LC_UGT) cond = LC_ULE;
                else if (cond == LC_UGE) cond = LC_ULT;
                else continue;
            }
            if (cond != LC_ULE && cond != LC_ULT) continue;
            if (!lim_v || lim_v > nv) continue;
            bool lim_is_const = visc[lim_v];
            uint64_t lim_c = vcv[lim_v];
            uint32_t lim_slot = vld[lim_v];
            if (!lim_is_const && (lim_slot == UINT32_MAX || lim_slot == idx_slot)) continue;

            /* Copy original body as scalar_blk (self-edge retargeted to b_scal). */
            uint32_t b_chk2 = f->blocks.len;
            uint32_t b_init = b_chk2 + 1;
            uint32_t b_loop = b_chk2 + 2;
            uint32_t b_tail = b_chk2 + 3;
            uint32_t b_scal = b_chk2 + 4;

            LirBlock scalar_blk = *body;
            if (scalar_blk.term.target == bi) scalar_blk.term.target = b_scal;
            if (scalar_blk.term.other == bi) scalar_blk.term.other = b_scal;

            /* Allocate hoisted slots for step2, step3, step4, lim4, and non-zero const val. */
            LirSlotId s_step2 = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId s_step3 = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId s_step4 = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            LirSlotId s_lim4 = f->slots.len;
            vec_push(arena, &f->slots, ((LirSlot){ .size = 8, .align = 8 }));
            bool hoist_val = (val_is_const && val_c != 0);
            LirSlotId s_val = UINT32_MAX;
            if (hoist_val) {
                s_val = f->slots.len;
                vec_push(arena, &f->slots, ((LirSlot){ .size = (uint32_t)elem_sz, .align = (uint32_t)elem_sz }));
            }

            /* entry_blk: check limit <= 0x7FFFFFFFFFFFFFFF */
            LirBlock entry_blk = { 0 };
            LirVReg elim = ++f->nvregs;
            if (lim_is_const) {
                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = elim, .imm = lim_c }));
            } else {
                LirVReg ep = ++f->nvregs;
                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ep, .slot = lim_slot }));
                vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = elim, .a = ep }));
            }
            LirVReg emax = ++f->nvregs, ecmp = ++f->nvregs;
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = emax, .imm = 0x7FFFFFFFFFFFFFFFULL }));
            vec_push(arena, &entry_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = ecmp, .a = elim, .b = emax }));
            entry_blk.term = (LirTerm){ .kind = LTERM_BR, .val = ecmp, .target = b_chk2, .other = b_scal };

            /* chk2_blk: check step <= (limit >> 2) */
            LirBlock chk2_blk = { 0 };
            LirVReg clim = ++f->nvregs, cstep = ++f->nvregs;
            if (lim_is_const) {
                vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = clim, .imm = lim_c }));
            } else {
                LirVReg cp = ++f->nvregs;
                vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = cp, .slot = lim_slot }));
                vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = clim, .a = cp }));
            }
            if (step_is_const) {
                vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = cstep, .imm = step_c }));
            } else {
                LirVReg cp = ++f->nvregs;
                vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = cp, .slot = step_slot }));
                vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = cstep, .a = cp }));
            }
            LirVReg c2 = ++f->nvregs, cq = ++f->nvregs, ccmp = ++f->nvregs;
            vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = c2, .imm = 2 }));
            vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_LSHR, .ty = LT_I64, .dst = cq, .a = clim, .b = c2 }));
            vec_push(arena, &chk2_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE, .dst = ccmp, .a = cstep, .b = cq }));
            chk2_blk.term = (LirTerm){ .kind = LTERM_BR, .val = ccmp, .target = b_init, .other = b_scal };

            /* init_blk: compute step2/3/4, lim4 = limit - step3, hoist val, check idx <=/< lim4 */
            LirBlock init_blk = { 0 };
            LirVReg ilim = ++f->nvregs, istep = ++f->nvregs;
            if (lim_is_const) {
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = ilim, .imm = lim_c }));
            } else {
                LirVReg ip = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ip, .slot = lim_slot }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = ilim, .a = ip }));
            }
            if (step_is_const) {
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = istep, .imm = step_c }));
            } else {
                LirVReg ip = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ip, .slot = step_slot }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = istep, .a = ip }));
            }
            LirVReg is2 = ++f->nvregs, is3 = ++f->nvregs, is4 = ++f->nvregs, ilim4 = ++f->nvregs;
            LirVReg ips2 = ++f->nvregs, ips3 = ++f->nvregs, ips4 = ++f->nvregs, ipl4 = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = is2, .a = istep, .b = istep }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = is3, .a = is2, .b = istep }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = is4, .a = is2, .b = is2 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = ilim4, .a = ilim, .b = is3 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ips2, .slot = s_step2 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ips2, .b = is2 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ips3, .slot = s_step3 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ips3, .b = is3 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ips4, .slot = s_step4 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ips4, .b = is4 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipl4, .slot = s_lim4 }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = ipl4, .b = ilim4 }));
            if (hoist_val) {
                LirVReg ivc = ++f->nvregs, ipv = ++f->nvregs;
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_CONST, .ty = st_ty, .dst = ivc, .imm = val_c }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipv, .slot = s_val }));
                vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_STORE, .ty = st_ty, .a = ipv, .b = ivc }));
            }
            LirVReg ipi = ++f->nvregs, iidx = ++f->nvregs, icmp = ++f->nvregs;
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ipi, .slot = idx_slot }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = iidx, .a = ipi }));
            vec_push(arena, &init_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = cond, .dst = icmp, .a = iidx, .b = ilim4 }));
            init_blk.term = (LirTerm){ .kind = LTERM_BR, .val = icmp, .target = b_loop, .other = b_scal };

            /* loop_blk: 4x unrolled strided stores with parallel index offsets */
            LirBlock loop_blk = { 0 };
            LirVReg lpi = ++f->nvregs, lidx = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpi, .slot = idx_slot }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lidx, .a = lpi }));
            LirVReg lbase = ++f->nvregs;
            if (base_is_slot_addr) {
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lbase, .slot = base_slot }));
            } else {
                LirVReg lpb = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpb, .slot = base_slot }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = lbase, .a = lpb }));
            }
            LirVReg lval = ++f->nvregs;
            if (hoist_val) {
                LirVReg lpv = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpv, .slot = s_val }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = st_ty, .dst = lval, .a = lpv }));
            } else if (val_is_const) {
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = st_ty, .dst = lval, .imm = val_c }));
            } else {
                LirVReg lpv = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpv, .slot = val_slot }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = st_ty, .dst = lval, .a = lpv }));
            }
            LirVReg lstep1 = ++f->nvregs;
            if (step_is_const) {
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lstep1, .imm = step_c }));
            } else {
                LirVReg lps1 = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lps1, .slot = step_slot }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lstep1, .a = lps1 }));
            }
            LirVReg lps2 = ++f->nvregs, lstep2 = ++f->nvregs;
            LirVReg lps3 = ++f->nvregs, lstep3 = ++f->nvregs;
            LirVReg lps4 = ++f->nvregs, lstep4 = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lps2, .slot = s_step2 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lstep2, .a = lps2 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lps3, .slot = s_step3 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lstep3, .a = lps3 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lps4, .slot = s_step4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = lstep4, .a = lps4 }));
            LirVReg lsz = 0;
            if (elem_sz > 1) {
                lsz = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = lsz, .imm = elem_sz }));
            }
            LirVReg lsteps[3] = { lstep1, lstep2, lstep3 };
            for (int k = 0; k < 4; k++) {
                LirVReg ik = lidx;
                if (k > 0) {
                    ik = ++f->nvregs;
                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = ik, .a = lidx, .b = lsteps[k - 1] }));
                }
                LirVReg offk = ik;
                if (elem_sz > 1) {
                    offk = ++f->nvregs;
                    vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = offk, .a = ik, .b = lsz }));
                }
                LirVReg ptrk = ++f->nvregs;
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = ptrk, .a = lbase, .b = offk }));
                vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = st_ty, .a = ptrk, .b = lval }));
            }
            LirVReg lnext = ++f->nvregs, lpl4 = ++f->nvregs, llim4 = ++f->nvregs, lgo = ++f->nvregs;
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ADD, .ty = LT_I64, .dst = lnext, .a = lidx, .b = lstep4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_STORE, .ty = LT_I64, .a = lpi, .b = lnext }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = lpl4, .slot = s_lim4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = llim4, .a = lpl4 }));
            vec_push(arena, &loop_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = cond, .dst = lgo, .a = lnext, .b = llim4 }));
            loop_blk.term = (LirTerm){ .kind = LTERM_BR, .val = lgo, .target = b_loop, .other = b_tail };

            /* tail_blk: check idx <=/< limit -> b_scal else exit_bb */
            LirBlock tail_blk = { 0 };
            LirVReg tpi = ++f->nvregs, tidx = ++f->nvregs, tlim = ++f->nvregs, tgo = ++f->nvregs;
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tpi, .slot = idx_slot }));
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tidx, .a = tpi }));
            if (lim_is_const) {
                vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_CONST, .ty = LT_I64, .dst = tlim, .imm = lim_c }));
            } else {
                LirVReg tpl = ++f->nvregs;
                vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tpl, .slot = lim_slot }));
                vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tlim, .a = tpl }));
            }
            vec_push(arena, &tail_blk.insts, ((LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = cond, .dst = tgo, .a = tidx, .b = tlim }));
            tail_blk.term = (LirTerm){ .kind = LTERM_BR, .val = tgo, .target = b_scal, .other = exit_bb };

            f->blocks.items[bi] = entry_blk;
            vec_push(arena, &f->blocks, chk2_blk);
            vec_push(arena, &f->blocks, init_blk);
            vec_push(arena, &f->blocks, loop_blk);
            vec_push(arena, &f->blocks, tail_blk);
            vec_push(arena, &f->blocks, scalar_blk);
        }
    }

}
