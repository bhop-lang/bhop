/* LIR memory, aggregate copy forwarding, sret elision, post-SROA,
 * pointer-offset reassociation, and local CSE passes (4b2, 5a/5, 5d). */
#include "lir_opt_internal.h"

void lir_opt_mem_sret_sroa(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                           bool **slot_ok_p, uint8_t **slot_ty_p, uint32_t **v_def_slot_p,
                           bool **v_known_c_p, uint64_t **v_known_v_p, LirOptStats *stats)
{
    uint32_t nb = f->blocks.len;
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    bool *slot_ok = *slot_ok_p;
    uint8_t *slot_ty = *slot_ty_p;
    uint32_t *v_def_slot = *v_def_slot_p;
    uint32_t *v_add_slot = arena_alloc(arena, (nv + 1) * sizeof *v_add_slot);
    bool *v_known_c = *v_known_c_p;
    uint64_t *v_known_v = *v_known_v_p;
    (void)nslots; (void)nv; (void)slot_ty; (void)stats;
    /* Pass 4b2 (Phase-ordered Dead-temp-copy redirection + sret call elision + post-SROA):
     * Runs AFTER Pass 3 (constant branch folding of `if (0) drop(tmp)`), Pass 4/4c/4d (DSE),
     * and Pass 4b (block merging), over REACHABLE blocks only — so dead drop blocks no longer
     * pin owned-struct move temporaries, and disjoint scalar drop-flag stores don't block
     * redirecting `T1 -> T2 -> ... -> dst` chains! */
    {
        bool *reach = arena_alloc(arena, (nb + 1) * sizeof *reach);
        memset(reach, 0, (nb + 1) * sizeof *reach);
        uint32_t *rq = arena_alloc(arena, (nb + 1) * sizeof *rq);
        uint32_t rh = 0, rt = 0;
        if (nb > 0) { reach[0] = true; rq[rt++] = 0; }
        while (rh < rt) {
            const LirTerm *t = &f->blocks.items[rq[rh++]].term;
            if (t->kind == LTERM_JMP && t->target < nb && !reach[t->target]) {
                reach[t->target] = true; rq[rt++] = t->target;
            } else if (t->kind == LTERM_BR) {
                if (t->target < nb && !reach[t->target]) { reach[t->target] = true; rq[rt++] = t->target; }
                if (t->other < nb && !reach[t->other]) { reach[t->other] = true; rq[rt++] = t->other; }
            }
        }
        bool any_2c_ever = false;
        bool bb0_has_pred = false;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi]) continue;
            const LirTerm *t = &f->blocks.items[bi].term;
            if ((t->kind == LTERM_JMP && t->target == 0) ||
                (t->kind == LTERM_BR && (t->target == 0 || t->other == 0))) {
                bb0_has_pred = true;
                break;
            }
        }
        for (;;) {
            uint32_t *t_bb = arena_alloc(arena, (nslots + 1) * sizeof *t_bb);
            bool *t_bad = arena_alloc(arena, (nslots + 1) * sizeof *t_bad);
            bool *s_addr_esc = arena_alloc(arena, (nslots + 1) * sizeof *s_addr_esc);
            for (uint32_t s = 0; s <= nslots; s++) {
                t_bb[s] = UINT32_MAX;
                t_bad[s] = (s < first_temp_slot);
                s_addr_esc[s] = (s < first_temp_slot);
            }
            for (uint32_t v = 0; v <= nv; v++) { v_def_slot[v] = UINT32_MAX; v_add_slot[v] = UINT32_MAX; }
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR) {
                        if (in->imm == 0 && in->slot < nslots) {
                            v_def_slot[in->dst] = in->slot;
                            if (t_bb[in->slot] == UINT32_MAX) t_bb[in->slot] = bi;
                            else if (t_bb[in->slot] != bi) t_bad[in->slot] = true;
                        } else if (in->slot < nslots) {
                            t_bad[in->slot] = true;
                        }
                    } else if (in->op == LI_ADD && in->a) {
                        uint32_t bs = v_def_slot[in->a] != UINT32_MAX ? v_def_slot[in->a] : v_add_slot[in->a];
                        if (bs != UINT32_MAX) v_add_slot[in->dst] = bs;
                    }
                }
                if (bb->term.val) {
                    uint32_t ts = v_def_slot[bb->term.val] != UINT32_MAX ? v_def_slot[bb->term.val] : v_add_slot[bb->term.val];
                    if (ts != UINT32_MAX) t_bad[ts] = true;
                }
            }
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE && in->b) {
                        uint32_t bs = v_def_slot[in->b] != UINT32_MAX ? v_def_slot[in->b] : v_add_slot[in->b];
                        if (bs != UINT32_MAX) s_addr_esc[bs] = true;
                    } else if (in->op == LI_CALL_INDIRECT ||
                               (in->op == LI_CALL && !(in->cond & LCF_READONLY))) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg av = f->call_args.items[in->first_arg + k];
                            uint32_t bs = av ? (v_def_slot[av] != UINT32_MAX ? v_def_slot[av] : v_add_slot[av]) : UINT32_MAX;
                            if (bs != UINT32_MAX) s_addr_esc[bs] = true;
                        }
                    }
                }
            }
            bool any_2c = false;
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                LirBlock *bb = &f->blocks.items[bi];
                if (bb->insts.len < 2) continue;
                for (uint32_t mc_idx = bb->insts.len; mc_idx-- > 1; ) {
                    const LirInst *mc = &bb->insts.items[mc_idx];
                    if (mc->op != LI_MEMCPY || !mc->a || !mc->b) continue;
                    uint32_t ts = v_def_slot[mc->b];
                    if (ts == UINT32_MAX || t_bad[ts] || t_bb[ts] != bi) continue;
                    if (mc->imm != f->slots.items[ts].size || mc->imm == 0) continue;
                    if (v_def_slot[mc->a] == ts || v_add_slot[mc->a] == ts) continue;
                    uint32_t first_idx = UINT32_MAX;
                    bool ok = true;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        bool touches = (in->op == LI_SLOT_ADDR && in->slot == ts) ||
                            (in->a && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts)) ||
                            (in->b && (v_def_slot[in->b] == ts || v_add_slot[in->b] == ts));
                        if (!touches && lir_has_call_args(in->op)) {
                            for (uint32_t k = 0; k < in->nargs; k++) {
                                LirVReg av = f->call_args.items[in->first_arg + k];
                                if (av && (v_def_slot[av] == ts || v_add_slot[av] == ts)) { touches = true; break; }
                            }
                        }
                        if (touches) {
                            if (ii > mc_idx) { ok = false; break; }
                            if (first_idx == UINT32_MAX) first_idx = ii;
                        }
                    }
                    if (!ok || first_idx == UINT32_MAX || first_idx >= mc_idx) continue;

                    LirVReg dst_v = mc->a;
                    uint32_t dst_slot = v_def_slot[dst_v] != UINT32_MAX ? v_def_slot[dst_v] : v_add_slot[dst_v];
                    uint32_t dst_def_idx = UINT32_MAX;
                    for (uint32_t ii = 0; ii < mc_idx; ii++) {
                        if (bb->insts.items[ii].dst == dst_v) { dst_def_idx = ii; break; }
                    }
                    uint32_t hoist_idx[3];
                    uint32_t nhoist = 0;
                    uint64_t dst_const_off = 0;
                    if (dst_def_idx != UINT32_MAX && dst_def_idx >= first_idx) {
                        const LirInst *di = &bb->insts.items[dst_def_idx];
                        if (di->op == LI_SLOT_ADDR && di->slot != ts) {
                            hoist_idx[nhoist++] = dst_def_idx;
                            dst_const_off = di->imm;
                        } else if (di->op == LI_LOAD && di->a && v_def_slot[di->a] != UINT32_MAX &&
                                   v_def_slot[di->a] != ts) {
                            uint32_t a_def = UINT32_MAX;
                            for (uint32_t ii = 0; ii < dst_def_idx; ii++) {
                                if (bb->insts.items[ii].dst == di->a) { a_def = ii; break; }
                            }
                            if (a_def != UINT32_MAX && a_def < first_idx) {
                                hoist_idx[nhoist++] = dst_def_idx;
                            } else if (a_def != UINT32_MAX && a_def >= first_idx &&
                                       bb->insts.items[a_def].op == LI_SLOT_ADDR) {
                                hoist_idx[nhoist++] = a_def;
                                hoist_idx[nhoist++] = dst_def_idx;
                            } else {
                                ok = false;
                            }
                        } else if (di->op == LI_ADD && di->ty == LT_PTR && di->a && di->b &&
                                   v_def_slot[di->a] != UINT32_MAX && v_def_slot[di->a] != ts) {
                            uint32_t a_def = UINT32_MAX, b_def = UINT32_MAX;
                            for (uint32_t ii = 0; ii < dst_def_idx; ii++) {
                                if (bb->insts.items[ii].dst == di->a) a_def = ii;
                                if (bb->insts.items[ii].dst == di->b) b_def = ii;
                            }
                            bool a_ok = (a_def != UINT32_MAX && (a_def < first_idx || bb->insts.items[a_def].op == LI_SLOT_ADDR));
                            bool b_ok = (b_def != UINT32_MAX && (b_def < first_idx || bb->insts.items[b_def].op == LI_CONST));
                            if (a_ok && b_ok) {
                                if (a_def >= first_idx) hoist_idx[nhoist++] = a_def;
                                if (b_def >= first_idx) hoist_idx[nhoist++] = b_def;
                                hoist_idx[nhoist++] = dst_def_idx;
                                if (v_known_c[di->b]) dst_const_off = v_known_v[di->b];
                            } else {
                                ok = false;
                            }
                        } else {
                            ok = false;
                        }
                    } else if (dst_def_idx != UINT32_MAX) {
                        const LirInst *di = &bb->insts.items[dst_def_idx];
                        if (di->op == LI_SLOT_ADDR && di->slot != ts) dst_const_off = di->imm;
                        else if (di->op == LI_ADD && di->ty == LT_PTR && di->a && di->b &&
                                 v_def_slot[di->a] != UINT32_MAX && v_known_c[di->b])
                            dst_const_off = v_known_v[di->b];
                    }
                    if (!ok) continue;

                    uint32_t sret_call_idx = UINT32_MAX;
                    for (uint32_t ii = first_idx; ii < mc_idx && ok; ii++) {
                        bool is_hoist = false;
                        for (uint32_t h = 0; h < nhoist; h++) if (hoist_idx[h] == ii) is_hoist = true;
                        if (is_hoist) continue;
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_TRAP || in->op == LI_CALL_INDIRECT) {
                            ok = false; break;
                        }
                        if (in->op == LI_CALL) {
                            if (sret_call_idx != UINT32_MAX || in->nargs == 0 ||
                                v_def_slot[f->call_args.items[in->first_arg]] != ts ||
                                dst_slot == UINT32_MAX || dst_slot < first_temp_slot) {
                                ok = false; break;
                            }
                            for (uint32_t k = 1; k < in->nargs; k++) {
                                LirVReg av = f->call_args.items[in->first_arg + k];
                                uint32_t as = av ? (v_def_slot[av] != UINT32_MAX ? v_def_slot[av] : v_add_slot[av]) : UINT32_MAX;
                                if (as == ts || as == dst_slot) { ok = false; break; }
                            }
                            if (!ok) break;
                            bool unaliased = !s_addr_esc[dst_slot];
                            if (!unaliased && bi == 0 && !bb0_has_pred) {
                                bool touched_before = false;
                                for (uint32_t pi = 0; pi < first_idx; pi++) {
                                    const LirInst *pin = &bb->insts.items[pi];
                                    if ((pin->op == LI_SLOT_ADDR && pin->slot == dst_slot) ||
                                        (pin->a && (v_def_slot[pin->a] == dst_slot || v_add_slot[pin->a] == dst_slot)) ||
                                        (pin->b && (v_def_slot[pin->b] == dst_slot || v_add_slot[pin->b] == dst_slot))) {
                                        touched_before = true; break;
                                    }
                                }
                                if (!touched_before) unaliased = true;
                            }
                            if (!unaliased) { ok = false; break; }
                            sret_call_idx = ii;
                            continue;
                        }
                        if (in->op == LI_STORE || in->op == LI_MEMCPY || in->op == LI_MEMZERO || in->op == LI_V16_BINOP || in->op == LI_VF_BINOP) {
                            uint32_t ws = in->a ? (v_def_slot[in->a] != UINT32_MAX ? v_def_slot[in->a] : v_add_slot[in->a]) : UINT32_MAX;
                            /* Allow disjoint non-escaping scalar stores (e.g. drop-flag updates),
                             * and disjoint tag stores at offset 0 of dst_slot when copying into dst_slot + dst_const_off! */
                            bool disj_tag = (in->op == LI_STORE && dst_slot != UINT32_MAX &&
                                             v_def_slot[in->a] == dst_slot && dst_const_off > 0 &&
                                             lir_type_size(in->ty) <= dst_const_off);
                            if (ws != ts && !disj_tag &&
                                !(in->op == LI_STORE && ws != UINT32_MAX && slot_ok[ws] && ws != dst_slot)) {
                                ok = false; break;
                            }
                        }
                        if (in->op == LI_LOAD) {
                            uint32_t rs = in->a ? (v_def_slot[in->a] != UINT32_MAX ? v_def_slot[in->a] : v_add_slot[in->a]) : UINT32_MAX;
                            bool safe_ext = (rs == UINT32_MAX && dst_slot != UINT32_MAX &&
                                             dst_slot >= first_temp_slot && !s_addr_esc[dst_slot]);
                            if ((rs == UINT32_MAX && !safe_ext) || (dst_slot != UINT32_MAX && rs == dst_slot)) { ok = false; break; }
                        }
                        if (in->op == LI_MEMCPY) {
                            uint32_t rs = in->b ? (v_def_slot[in->b] != UINT32_MAX ? v_def_slot[in->b] : v_add_slot[in->b]) : UINT32_MAX;
                            bool safe_ext = (rs == UINT32_MAX && dst_slot != UINT32_MAX &&
                                             dst_slot >= first_temp_slot && !s_addr_esc[dst_slot]);
                            if ((rs == UINT32_MAX && !safe_ext) || (dst_slot != UINT32_MAX && rs == dst_slot)) { ok = false; break; }
                        }
                    }
                    if (!ok) continue;

                    if (nhoist > 0) {
                        LirInst saved[3];
                        for (uint32_t h = 0; h < nhoist; h++) saved[h] = bb->insts.items[hoist_idx[h]];
                        LirInst *tmp_arr = arena_alloc(arena, (mc_idx - first_idx) * sizeof *tmp_arr);
                        uint32_t tn = 0;
                        for (uint32_t h = 0; h < nhoist; h++) tmp_arr[tn++] = saved[h];
                        for (uint32_t ii = first_idx; ii < mc_idx; ii++) {
                            bool skip = false;
                            for (uint32_t h = 0; h < nhoist; h++) if (hoist_idx[h] == ii) skip = true;
                            if (!skip) tmp_arr[tn++] = bb->insts.items[ii];
                        }
                        memcpy(&bb->insts.items[first_idx], tmp_arr, tn * sizeof *tmp_arr);
                        first_idx += nhoist;
                    }

                    bb->insts.items[mc_idx].op = 255;
                    for (uint32_t ii = first_idx; ii < mc_idx; ii++) {
                        LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot == ts) {
                            in->op = 255;
                            continue;
                        }
                        if (in->a && v_def_slot[in->a] == ts) in->a = dst_v;
                        if (in->b && v_def_slot[in->b] == ts) in->b = dst_v;
                        if (lir_has_call_args(in->op)) {
                            for (uint32_t k = 0; k < in->nargs; k++) {
                                LirVReg av = f->call_args.items[in->first_arg + k];
                                if (av && v_def_slot[av] == ts) f->call_args.items[in->first_arg + k] = dst_v;
                            }
                        }
                    }
                    uint32_t out_n = 0;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        if (bb->insts.items[ii].op != 255)
                            bb->insts.items[out_n++] = bb->insts.items[ii];
                    }
                    bb->insts.len = out_n;
                    t_bad[ts] = true;
                    any_2c = true;
                    any_2c_ever = true;
                    break;
                }
            }
            if (!any_2c) break;
        }

        /* Pass 2d: Read-only LI_MEMCPY forwarding (`memcpy(&ts, src, sz); ... load(&ts + off)`).
         * When a single-block non-escaping temp slot `ts` is only initialized by one whole-slot
         * LI_MEMCPY from `src` and only read via LI_LOAD before any aliasing store/call,
         * redirect the loads directly to `src` and delete the LI_MEMCPY (e.g. 208B Regex copies). */
        {
            /* Refresh v_def_slot / v_add_slot after Pass 2c may have rewritten LI_SLOT_ADDRs. */
            for (uint32_t v = 0; v <= nv; v++) { v_def_slot[v] = UINT32_MAX; v_add_slot[v] = UINT32_MAX; }
            uint8_t *definitions = arena_alloc(arena, (size_t)nv + 1);
            memset(definitions, 0, (size_t)nv + 1);
            /* Track nested field addresses through to their final loads, so a
             * source write between address calculation and load blocks forwarding. */
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->dst && in->dst <= nv && definitions[in->dst] < 2) definitions[in->dst]++;
                    if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots && in->dst && in->dst <= nv)
                        v_def_slot[in->dst] = in->slot;
                    else if (in->op == LI_ADD && in->dst && in->dst <= nv && in->a && in->a <= nv &&
                             in->ty == LT_PTR)
                        v_add_slot[in->dst] = v_def_slot[in->a] != UINT32_MAX
                            ? v_def_slot[in->a] : v_add_slot[in->a];
                }
            }
            uint32_t first_nonparam = (f->ret_ty != LT_VOID ? 1u : 0u);
            for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
                if (f->param_tys.items[pi] != LT_VOID) first_nonparam++;
            }
            uint32_t *t_bb = arena_alloc(arena, (nslots + 1) * sizeof *t_bb);
            bool *t_bad = arena_alloc(arena, (nslots + 1) * sizeof *t_bad);
            bool *ambiguous = arena_alloc(arena, (nslots + 1) * sizeof *ambiguous);
            memset(ambiguous, 0, (nslots + 1) * sizeof *ambiguous);
            for (uint32_t s = 0; s <= nslots; s++) { t_bb[s] = UINT32_MAX; t_bad[s] = (s < first_nonparam); }
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR && in->slot < nslots) {
                        if (in->dst > nv || definitions[in->dst] != 1) ambiguous[in->slot] = true;
                        if (in->imm == 0) {
                            if (t_bb[in->slot] == UINT32_MAX) t_bb[in->slot] = bi;
                            else if (t_bb[in->slot] != bi) t_bad[in->slot] = true;
                        } else {
                            t_bad[in->slot] = true;
                        }
                    }
                    uint32_t ua = in->a && in->a <= nv ? (v_def_slot[in->a] != UINT32_MAX ? v_def_slot[in->a] : v_add_slot[in->a]) : UINT32_MAX;
                    uint32_t ub = in->b && in->b <= nv ? (v_def_slot[in->b] != UINT32_MAX ? v_def_slot[in->b] : v_add_slot[in->b]) : UINT32_MAX;
                    if (ua < nslots) {
                        if (in->op == LI_ADD && (in->dst > nv || definitions[in->dst] != 1)) ambiguous[ua] = true;
                        if (t_bb[ua] == UINT32_MAX) t_bb[ua] = bi;
                        else if (t_bb[ua] != bi) t_bad[ua] = true;
                    }
                    if (ub < nslots) {
                        if (t_bb[ub] == UINT32_MAX) t_bb[ub] = bi;
                        else if (t_bb[ub] != bi) t_bad[ub] = true;
                    }
                    if (lir_has_call_args(in->op)) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg av = f->call_args.items[in->first_arg + k];
                            uint32_t us = av && av <= nv ? (v_def_slot[av] != UINT32_MAX ? v_def_slot[av] : v_add_slot[av]) : UINT32_MAX;
                            if (us < nslots) {
                                if (t_bb[us] == UINT32_MAX) t_bb[us] = bi;
                                else if (t_bb[us] != bi) t_bad[us] = true;
                            }
                        }
                    }
                }
                if (bb->term.val && bb->term.val <= nv) {
                    uint32_t ut = v_def_slot[bb->term.val] != UINT32_MAX ? v_def_slot[bb->term.val] : v_add_slot[bb->term.val];
                    if (ut < nslots) t_bad[ut] = true;
                }
                if (bb->term.val2 && bb->term.val2 <= nv) {
                    uint32_t ut = v_def_slot[bb->term.val2] != UINT32_MAX ? v_def_slot[bb->term.val2] : v_add_slot[bb->term.val2];
                    if (ut < nslots) t_bad[ut] = true;
                }
            }
            for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi]) continue;
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len < 2) continue;
            for (uint32_t mc_idx = 0; mc_idx < bb->insts.len; mc_idx++) {
                const LirInst *mc = &bb->insts.items[mc_idx];
                if (mc->op != LI_MEMCPY || !mc->a || mc->a > nv || !mc->b || mc->b > nv ||
                    definitions[mc->b] != 1) continue;
                uint32_t ts = v_def_slot[mc->a];
                if (ts == UINT32_MAX || ts < first_nonparam || ambiguous[ts] || t_bad[ts] || t_bb[ts] != bi) continue;
                if (mc->imm <= 8 || mc->imm != f->slots.items[ts].size) continue;
                uint32_t src_slot = v_def_slot[mc->b] != UINT32_MAX ? v_def_slot[mc->b] : v_add_slot[mc->b];
                if (src_slot == ts) continue;

                uint32_t last_use = mc_idx;
                bool ok = true;
                for (uint32_t ii = 0; ii < bb->insts.len && ok; ii++) {
                    if (ii == mc_idx) continue;
                    const LirInst *in = &bb->insts.items[ii];
                    bool touches = (in->op == LI_SLOT_ADDR && in->slot == ts) ||
                        (in->a && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts)) ||
                        (in->b && (v_def_slot[in->b] == ts || v_add_slot[in->b] == ts));
                    if (!touches && lir_has_call_args(in->op)) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg av = f->call_args.items[in->first_arg + k];
                            if (av && (v_def_slot[av] == ts || v_add_slot[av] == ts)) { touches = true; break; }
                        }
                    }
                    if (!touches) continue;
                    if (ii < mc_idx) {
                        /* Only allow the LI_SLOT_ADDR(ts, 0) defining mc->a before mc_idx. */
                        if (!(in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0)) ok = false;
                        continue;
                    }
                    if (in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0) {
                        if (ii > last_use) last_use = ii;
                    } else if (in->op == LI_ADD && in->a && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts) &&
                               in->dst && v_add_slot[in->dst] == ts) {
                        if (ii > last_use) last_use = ii;
                    } else if (in->op == LI_LOAD && in->a && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts)) {
                        if (ii > last_use) last_use = ii;
                    } else {
                        ok = false;
                    }
                }
                if (!ok) continue;
                /* Ensure no aliasing store or call occurs between mc_idx and last_use. */
                for (uint32_t ii = mc_idx + 1; ii <= last_use && ok; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (lir_inst_may_write_unknown_mem(in)) {
                        ok = false;
                    } else if (in->op == LI_STORE) {
                        uint32_t ws = in->a ? v_def_slot[in->a] : UINT32_MAX;
                        if (ws == UINT32_MAX || !slot_ok[ws] || (src_slot != UINT32_MAX && ws == src_slot)) ok = false;
                    }
                }
                if (!ok) continue;

                LirVReg src_v = mc->b;
                bb->insts.items[mc_idx].op = 255;
                for (uint32_t ii = 0; ii <= last_use; ii++) {
                    LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0) {
                        in->op = 255;
                        continue;
                    }
                    if (ii > mc_idx) {
                        if (in->a && v_def_slot[in->a] == ts) in->a = src_v;
                        if (in->b && v_def_slot[in->b] == ts) in->b = src_v;
                    }
                }
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    if (bb->insts.items[ii].op != 255)
                        bb->insts.items[out_n++] = bb->insts.items[ii];
                }
                bb->insts.len = out_n;
                t_bad[ts] = true;
                break;
            }
            /* Single-block payload-offset LI_MEMCPY forwarding (e.g. Option<T>/Result<T,E> from List.pop()):
             * `memcpy(&ts + poff, src, sz); store(&ts, tag_v); ... load(&ts) / load(&ts + poff + off)`
             * forwards tag loads to `tag_v` and payload loads directly to `src + off`, deleting the copy! */
            for (uint32_t mc_idx = 0; mc_idx < bb->insts.len; mc_idx++) {
                const LirInst *mc = &bb->insts.items[mc_idx];
                if (mc->op != LI_MEMCPY || !mc->a || !mc->b || mc->a > nv || mc->b > nv) continue;
                uint32_t ts = v_add_slot[mc->a];
                if (ts == UINT32_MAX || ts < first_nonparam || ambiguous[ts] || t_bad[ts] || t_bb[ts] != bi) continue;
                if (mc->imm <= 8) continue;
                /* Find constant payload offset `poff` of mc->a = LI_ADD(&ts, poff). */
                uint64_t poff = 0;
                bool poff_ok = false;
                for (uint32_t ii = 0; ii < mc_idx; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_ADD && in->dst == mc->a && in->a && in->a <= nv &&
                        v_def_slot[in->a] == ts && in->b && in->b <= nv && v_known_c[in->b] &&
                        v_known_v[in->b] > 0 && v_known_v[in->b] + mc->imm <= f->slots.items[ts].size) {
                        poff = v_known_v[in->b];
                        poff_ok = true;
                        break;
                    }
                }
                if (!poff_ok) continue;
                uint32_t src_slot = v_def_slot[mc->b] != UINT32_MAX ? v_def_slot[mc->b] : v_add_slot[mc->b];
                if (src_slot == ts) continue;

                uint32_t tag_st_idx = UINT32_MAX;
                LirVReg tag_v = 0;
                uint8_t tag_ty = 0;
                uint32_t first_wr = mc_idx, last_use = mc_idx;
                bool ok = true;
                for (uint32_t ii = 0; ii < bb->insts.len && ok; ii++) {
                    if (ii == mc_idx) continue;
                    const LirInst *in = &bb->insts.items[ii];
                    bool touches = (in->op == LI_SLOT_ADDR && in->slot == ts) ||
                        (in->a && in->a <= nv && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts)) ||
                        (in->b && in->b <= nv && (v_def_slot[in->b] == ts || v_add_slot[in->b] == ts));
                    if (!touches && lir_has_call_args(in->op)) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg av = f->call_args.items[in->first_arg + k];
                            if (av && av <= nv && (v_def_slot[av] == ts || v_add_slot[av] == ts)) { touches = true; break; }
                        }
                    }
                    if (!touches) continue;
                    if (in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0) {
                        if (ii > last_use) last_use = ii;
                    } else if (in->op == LI_ADD && in->a && in->a <= nv && v_def_slot[in->a] == ts &&
                               in->dst && in->dst <= nv && v_add_slot[in->dst] == ts &&
                               in->b && in->b <= nv && v_known_c[in->b] &&
                               v_known_v[in->b] >= poff && v_known_v[in->b] < poff + mc->imm) {
                        if (ii > last_use) last_use = ii;
                    } else if (in->op == LI_STORE && in->a && in->a <= nv && v_def_slot[in->a] == ts &&
                               tag_st_idx == UINT32_MAX && lir_type_size(in->ty) <= poff) {
                        tag_st_idx = ii;
                        tag_v = in->b;
                        tag_ty = in->ty;
                        if (ii < first_wr) first_wr = ii;
                        if (ii > last_use) last_use = ii;
                    } else if (in->op == LI_LOAD && in->a && in->a <= nv) {
                        if (v_def_slot[in->a] == ts) {
                            if (tag_st_idx == UINT32_MAX || ii < tag_st_idx || in->ty != tag_ty) ok = false;
                        } else if (v_add_slot[in->a] == ts) {
                            if (ii < mc_idx) ok = false;
                        } else {
                            ok = false;
                        }
                        if (ii > last_use) last_use = ii;
                    } else {
                        ok = false;
                    }
                }
                if (!ok) continue;
                for (uint32_t ii = first_wr + 1; ii <= last_use && ok; ii++) {
                    if (ii == mc_idx || ii == tag_st_idx) continue;
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CALL_INDIRECT || in->op == LI_MEMCPY ||
                        in->op == LI_MEMZERO || in->op == LI_V16_BINOP ||
                        (in->op == LI_CALL && !(in->cond & LCF_READONLY))) {
                        ok = false;
                    } else if (in->op == LI_STORE) {
                        uint32_t ws = (in->a && in->a <= nv) ? v_def_slot[in->a] : UINT32_MAX;
                        if (ws == UINT32_MAX || !slot_ok[ws] || (src_slot != UINT32_MAX && ws == src_slot)) ok = false;
                    }
                }
                if (!ok) continue;

                LirVReg src_v = mc->b;
                Vec(LirInst) pout = {0};
                LirVReg *vsub = NULL;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (vsub) {
                        if (in.a && in.a <= nv && vsub[in.a]) in.a = vsub[in.a];
                        if (in.b && in.b <= nv && vsub[in.b]) in.b = vsub[in.b];
                        if (lir_has_call_args(in.op)) {
                            for (uint32_t k = 0; k < in.nargs; k++) {
                                LirVReg av = f->call_args.items[in.first_arg + k];
                                if (av && av <= nv && vsub[av]) f->call_args.items[in.first_arg + k] = vsub[av];
                            }
                        }
                    }
                    if (ii == mc_idx || ii == tag_st_idx) continue;
                    if (in.op == LI_SLOT_ADDR && in.slot == ts && in.imm == 0) continue;
                    if (in.op == LI_ADD && in.a && in.a <= nv && v_def_slot[in.a] == ts &&
                        in.dst && in.dst <= nv && v_add_slot[in.dst] == ts) {
                        if (ii < mc_idx) continue; /* dead mc->a addr */
                        uint64_t adj = v_known_v[in.b] - poff;
                        if (adj == 0) {
                            if (!vsub) { vsub = arena_alloc(arena, (nv + 1) * sizeof *vsub); memset(vsub, 0, (nv + 1) * sizeof *vsub); }
                            vsub[in.dst] = src_v;
                            continue;
                        }
                        LirVReg kc = ++f->nvregs;
                        vec_push(arena, &pout, ((LirInst){
                            .op = LI_CONST, .ty = LT_I64, .dst = kc, .imm = adj,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        in.a = src_v;
                        in.b = kc;
                        vec_push(arena, &pout, in);
                        continue;
                    }
                    if (in.op == LI_LOAD && in.a && in.a <= nv && v_def_slot[in.a] == ts && tag_v) {
                        if (!vsub) { vsub = arena_alloc(arena, (nv + 1) * sizeof *vsub); memset(vsub, 0, (nv + 1) * sizeof *vsub); }
                        vsub[in.dst] = tag_v;
                        continue;
                    }
                    vec_push(arena, &pout, in);
                }
                if (vsub) {
                    if (bb->term.val && bb->term.val <= nv && vsub[bb->term.val]) bb->term.val = vsub[bb->term.val];
                    if (bb->term.val2 && bb->term.val2 <= nv && vsub[bb->term.val2]) bb->term.val2 = vsub[bb->term.val2];
                }
                bb->insts.items = pout.items;
                bb->insts.len = pout.len;
                bb->insts.cap = pout.cap;
                t_bad[ts] = true;
                break;
            }
        }
        /* Pass 2d-multi: Multi-block read-only LI_MEMCPY forwarding for large aggregate temp slots
         * copied from an immutable pointer param (`memcpy(&ts, *src_ptr_slot, sz)`), e.g. 152B Encoder
         * copies read across conditional blocks before any aliasing store/call. */
        {
            uint32_t *v_def_bb = arena_alloc(arena, (nv + 1) * sizeof *v_def_bb);
            uint32_t *v_load_pslot = arena_alloc(arena, (nv + 1) * sizeof *v_load_pslot);
            bool *s_wr_non0 = arena_alloc(arena, (nslots + 1) * sizeof *s_wr_non0);
            bool *blk_has_alias = arena_alloc(arena, (nb + 1) * sizeof *blk_has_alias);
            bool *ts_xblk_vreg = arena_alloc(arena, (nslots + 1) * sizeof *ts_xblk_vreg);
            for (uint32_t v = 0; v <= nv; v++) { v_def_bb[v] = UINT32_MAX; v_load_pslot[v] = UINT32_MAX; }
            memset(s_wr_non0, 0, (nslots + 1) * sizeof *s_wr_non0);
            memset(blk_has_alias, 0, (nb + 1) * sizeof *blk_has_alias);
            memset(ts_xblk_vreg, 0, (nslots + 1) * sizeof *ts_xblk_vreg);
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->dst && in->dst <= nv) v_def_bb[in->dst] = bi;
                    if (in->op == LI_LOAD && in->ty == LT_PTR && in->dst && in->dst <= nv &&
                        in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX && slot_ok[v_def_slot[in->a]])
                        v_load_pslot[in->dst] = v_def_slot[in->a];
                    if (in->op == LI_STORE && in->a && in->a <= nv) {
                        uint32_t ws = v_def_slot[in->a];
                        if (ws != UINT32_MAX && ws < nslots) {
                            if (bi != 0) s_wr_non0[ws] = true;
                            if (!slot_ok[ws]) blk_has_alias[bi] = true;
                        } else {
                            blk_has_alias[bi] = true;
                        }
                    } else if (in->op == LI_CALL_INDIRECT || in->op == LI_MEMCPY ||
                               in->op == LI_MEMZERO || in->op == LI_V16_BINOP ||
                               (in->op == LI_CALL && !(in->cond & LCF_READONLY))) {
                        blk_has_alias[bi] = true;
                    }
                }
            }
            /* Check if any slot's address vreg is used across blocks or with non-zero imm. */
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR && in->slot < nslots && in->imm != 0)
                        ts_xblk_vreg[in->slot] = true;
                    if (in->a && in->a <= nv && v_def_bb[in->a] != bi) {
                        uint32_t s = v_def_slot[in->a] != UINT32_MAX ? v_def_slot[in->a] : v_add_slot[in->a];
                        if (s < nslots) ts_xblk_vreg[s] = true;
                    }
                    if (in->b && in->b <= nv && v_def_bb[in->b] != bi) {
                        uint32_t s = v_def_slot[in->b] != UINT32_MAX ? v_def_slot[in->b] : v_add_slot[in->b];
                        if (s < nslots) ts_xblk_vreg[s] = true;
                    }
                }
                if (bb->term.val && bb->term.val <= nv) {
                    uint32_t s = v_def_slot[bb->term.val] != UINT32_MAX ? v_def_slot[bb->term.val] : v_add_slot[bb->term.val];
                    if (s < nslots) ts_xblk_vreg[s] = true;
                }
            }
            /* Build predecessor lists for backward reachability/dominance+alias checks. */
            uint32_t *pc2 = arena_alloc(arena, (nb + 1) * sizeof *pc2);
            memset(pc2, 0, (nb + 1) * sizeof *pc2);
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb) pc2[t->target]++;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pc2[t->target]++;
                    if (t->other < nb && t->other != t->target) pc2[t->other]++;
                }
            }
            uint32_t *po2 = arena_alloc(arena, (nb + 1) * sizeof *po2);
            po2[0] = 0;
            for (uint32_t bi = 0; bi < nb; bi++) po2[bi + 1] = po2[bi] + pc2[bi];
            uint32_t *pr2 = arena_alloc(arena, (po2[nb] + 1) * sizeof *pr2);
            uint32_t *pf2 = arena_alloc(arena, (nb + 1) * sizeof *pf2);
            memcpy(pf2, po2, (nb + 1) * sizeof *pf2);
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb) pr2[pf2[t->target]++] = bi;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pr2[pf2[t->target]++] = bi;
                    if (t->other < nb && t->other != t->target) pr2[pf2[t->other]++] = bi;
                }
            }
            uint32_t *bq = arena_alloc(arena, (nb + 1) * sizeof *bq);
            bool *bvis = arena_alloc(arena, (nb + 1) * sizeof *bvis);
            uint32_t *use_blks = arena_alloc(arena, (nb + 1) * sizeof *use_blks);
            for (uint32_t mc_bb = 0; mc_bb < nb; mc_bb++) {
                if (!reach[mc_bb]) continue;
                LirBlock *bb = &f->blocks.items[mc_bb];
                for (uint32_t mc_idx = 0; mc_idx < bb->insts.len; mc_idx++) {
                    const LirInst *mc = &bb->insts.items[mc_idx];
                    if (mc->op != LI_MEMCPY || !mc->a || !mc->b || mc->a > nv || mc->b > nv) continue;
                    uint32_t ts = v_def_slot[mc->a];
                    if (ts == UINT32_MAX || ts < first_nonparam || ambiguous[ts] || ts_xblk_vreg[ts] || !t_bad[ts]) continue;
                    if (mc->imm <= 8 || mc->imm != f->slots.items[ts].size) continue;
                    uint32_t pslot = v_load_pslot[mc->b];
                    if (pslot == UINT32_MAX || pslot == ts) continue;
                    /* Check no aliasing store/call after mc_idx in mc_bb, and only read uses of ts in mc_bb. */
                    bool ok = true;
                    for (uint32_t ii = 0; ii < bb->insts.len && ok; ii++) {
                        if (ii == mc_idx) continue;
                        const LirInst *in = &bb->insts.items[ii];
                        bool touches = (in->op == LI_SLOT_ADDR && in->slot == ts) ||
                            (in->a && in->a <= nv && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts)) ||
                            (in->b && in->b <= nv && (v_def_slot[in->b] == ts || v_add_slot[in->b] == ts));
                        if (!touches && lir_has_call_args(in->op)) {
                            for (uint32_t k = 0; k < in->nargs; k++) {
                                LirVReg av = f->call_args.items[in->first_arg + k];
                                if (av && av <= nv && (v_def_slot[av] == ts || v_add_slot[av] == ts)) { touches = true; break; }
                            }
                        }
                        if (touches) {
                            if (ii < mc_idx) {
                                if (!(in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0)) ok = false;
                            } else if (!(in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0) &&
                                       !(in->op == LI_ADD && in->a && in->a <= nv && v_def_slot[in->a] == ts &&
                                         in->dst && in->dst <= nv && v_add_slot[in->dst] == ts) &&
                                       !(in->op == LI_LOAD && in->a && in->a <= nv &&
                                         (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts))) {
                                ok = false;
                            }
                        }
                        if (ii > mc_idx) {
                            if (in->op == LI_CALL_INDIRECT || in->op == LI_MEMCPY ||
                                in->op == LI_MEMZERO || in->op == LI_V16_BINOP ||
                                (in->op == LI_CALL && !(in->cond & LCF_READONLY))) {
                                ok = false;
                            } else if (in->op == LI_STORE) {
                                uint32_t ws = (in->a && in->a <= nv) ? v_def_slot[in->a] : UINT32_MAX;
                                if (ws == UINT32_MAX || !slot_ok[ws] || ws == pslot) ok = false;
                            }
                        }
                    }
                    if (!ok) continue;
                    /* Scan all other reachable blocks for uses of ts. */
                    uint32_t nuse_blks = 0;
                    for (uint32_t ob = 0; ob < nb && ok; ob++) {
                        if (ob == mc_bb || !reach[ob]) continue;
                        const LirBlock *obb = &f->blocks.items[ob];
                        uint32_t last_u = UINT32_MAX;
                        for (uint32_t ii = 0; ii < obb->insts.len && ok; ii++) {
                            const LirInst *in = &obb->insts.items[ii];
                            bool touches = (in->op == LI_SLOT_ADDR && in->slot == ts) ||
                                (in->a && in->a <= nv && (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts)) ||
                                (in->b && in->b <= nv && (v_def_slot[in->b] == ts || v_add_slot[in->b] == ts));
                            if (!touches && lir_has_call_args(in->op)) {
                                for (uint32_t k = 0; k < in->nargs; k++) {
                                    LirVReg av = f->call_args.items[in->first_arg + k];
                                    if (av && av <= nv && (v_def_slot[av] == ts || v_add_slot[av] == ts)) { touches = true; break; }
                                }
                            }
                            if (!touches) continue;
                            if ((in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0) ||
                                (in->op == LI_ADD && in->a && in->a <= nv && v_def_slot[in->a] == ts &&
                                 in->dst && in->dst <= nv && v_add_slot[in->dst] == ts) ||
                                (in->op == LI_LOAD && in->a && in->a <= nv &&
                                 (v_def_slot[in->a] == ts || v_add_slot[in->a] == ts))) {
                                last_u = ii;
                            } else {
                                ok = false;
                            }
                        }
                        if (!ok || last_u == UINT32_MAX) continue;
                        /* Ensure no aliasing store/call occurs before last_u in ob. */
                        for (uint32_t ii = 0; ii <= last_u && ok; ii++) {
                            const LirInst *in = &obb->insts.items[ii];
                            if (in->op == LI_CALL_INDIRECT || in->op == LI_MEMCPY ||
                                in->op == LI_MEMZERO || in->op == LI_V16_BINOP ||
                                (in->op == LI_CALL && !(in->cond & LCF_READONLY))) {
                                ok = false;
                            } else if (in->op == LI_STORE) {
                                uint32_t ws = (in->a && in->a <= nv) ? v_def_slot[in->a] : UINT32_MAX;
                                if (ws == UINT32_MAX || !slot_ok[ws] || ws == pslot) ok = false;
                            }
                        }
                        if (!ok) break;
                        /* Backward BFS from ob: must hit mc_bb on EVERY path with zero aliasing intermediate blocks. */
                        memset(bvis, 0, nb * sizeof *bvis);
                        uint32_t qh = 0, qt = 0;
                        bvis[ob] = true;
                        bq[qt++] = ob;
                        while (qh < qt && ok) {
                            uint32_t cur = bq[qh++];
                            if (cur == 0 && mc_bb != 0) { ok = false; break; }
                            for (uint32_t pi = po2[cur]; pi < po2[cur + 1]; pi++) {
                                uint32_t pr = pr2[pi];
                                if (pr == mc_bb) continue;
                                if (blk_has_alias[pr]) { ok = false; break; }
                                const LirBlock *pbb = &f->blocks.items[pr];
                                for (uint32_t pii = 0; pii < pbb->insts.len; pii++) {
                                    const LirInst *pin = &pbb->insts.items[pii];
                                    if (pin->op == LI_STORE && pin->a && pin->a <= nv && v_def_slot[pin->a] == pslot) {
                                        ok = false; break;
                                    }
                                }
                                if (!ok) break;
                                if (!bvis[pr]) { bvis[pr] = true; bq[qt++] = pr; }
                            }
                        }
                        if (ok) use_blks[nuse_blks++] = ob;
                    }
                    if (!ok || nuse_blks == 0) continue;

                    /* Rewrite mc_bb: delete mc_idx and LI_SLOT_ADDR(ts, 0), redirect uses to src_v. */
                    LirVReg src_v = mc->b;
                    bb->insts.items[mc_idx].op = 255;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->slot == ts && in->imm == 0) {
                            in->op = 255;
                            continue;
                        }
                        if (ii > mc_idx) {
                            if (in->a && in->a <= nv && v_def_slot[in->a] == ts) in->a = src_v;
                            if (in->b && in->b <= nv && v_def_slot[in->b] == ts) in->b = src_v;
                        }
                    }
                    uint32_t out_n = 0;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        if (bb->insts.items[ii].op != 255)
                            bb->insts.items[out_n++] = bb->insts.items[ii];
                    }
                    bb->insts.len = out_n;

                    /* Rewrite each dominated reading block ob: reload src_ptr_slot at block top. */
                    for (uint32_t ui = 0; ui < nuse_blks; ui++) {
                        LirBlock *obb = &f->blocks.items[use_blks[ui]];
                        LirVReg pa = ++f->nvregs;
                        LirVReg pv = ++f->nvregs;
                        Vec(LirInst) oout = {0};
                        vec_push(arena, &oout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = pslot }));
                        vec_push(arena, &oout, ((LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = pv, .a = pa }));
                        for (uint32_t ii = 0; ii < obb->insts.len; ii++) {
                            LirInst in = obb->insts.items[ii];
                            if (in.op == LI_SLOT_ADDR && in.slot == ts && in.imm == 0) continue;
                            if (in.a && in.a <= nv && v_def_slot[in.a] == ts) in.a = pv;
                            if (in.b && in.b <= nv && v_def_slot[in.b] == ts) in.b = pv;
                            vec_push(arena, &oout, in);
                        }
                        obb->insts.items = oout.items;
                        obb->insts.len = oout.len;
                        obb->insts.cap = oout.cap;
                    }
                    ts_xblk_vreg[ts] = true;
                    break;
                }
            }
        }
        }

        if (any_2c_ever && lir_sroa(arena, f, first_temp_slot)) {
            nslots = f->slots.len;
            nv = f->nvregs;
            SlotAccessInfo access = lir_scan_slot_accesses(arena, f, false);
            slot_ok = access.eligible;
            slot_ty = access.type;
            v_def_slot = access.address;
            v_known_c = arena_alloc(arena, (nv + 1) * sizeof *v_known_c);
            v_known_v = arena_alloc(arena, (nv + 1) * sizeof *v_known_v);
            memset(v_known_c, 0, (nv + 1) * sizeof *v_known_c);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CONST && in->dst <= nv) {
                        v_known_c[in->dst] = true;
                        v_known_v[in->dst] = in->imm;
                    }
                }
            }
        }
    }

    *slot_ok_p = slot_ok;
    *slot_ty_p = slot_ty;
    *v_def_slot_p = v_def_slot;
    *v_known_c_p = v_known_c;
    *v_known_v_p = v_known_v;
}

void lir_opt_local_cse(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                       const bool *slot_ok, LirOptStats *stats)
{
    uint32_t nb = f->blocks.len;
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    (void)nb; (void)nslots; (void)nv; (void)slot_ok;
    /* Pass 5a: Constant pointer-offset reassociation:
     * Fold `LI_ADD(LI_ADD(base, c1), c2) -> LI_ADD(base, c1 + c2)` when `c1 + c2 <= 4095`.
     * Collapses chained struct-field GEPs (e.g. `self.frames.len = *(self + 0x58 + 8)`)
     * into a single ARM64 base+imm12 address so Pass 5 CSE and arm64_emit fold them directly. */
    {
        nv = f->nvregs;
        bool *is_c = arena_alloc(arena, (nv + 1) * sizeof *is_c);
        uint64_t *val_c = arena_alloc(arena, (nv + 1) * sizeof *val_c);
        LirVReg *add_base = arena_alloc(arena, (nv + 1) * sizeof *add_base);
        uint64_t *add_off = arena_alloc(arena, (nv + 1) * sizeof *add_off);
        memset(is_c, 0, (nv + 1) * sizeof *is_c);
        memset(add_base, 0, (nv + 1) * sizeof *add_base);

        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len == 0) continue;
            bool any_fold = false;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                    is_c[in->dst] = true;
                    val_c[in->dst] = in->imm;
                } else if (in->op == LI_ADD && in->ty == LT_PTR && in->dst && in->dst <= nv &&
                           in->a && in->a <= nv && in->b && in->b <= nv && is_c[in->b]) {
                    if (add_base[in->a] && add_off[in->a] + val_c[in->b] <= 4095u) {
                        add_base[in->dst] = add_base[in->a];
                        add_off[in->dst] = add_off[in->a] + val_c[in->b];
                        any_fold = true;
                    } else if (val_c[in->b] <= 4095u) {
                        add_base[in->dst] = in->a;
                        add_off[in->dst] = val_c[in->b];
                    }
                }
            }
            if (!any_fold) continue;
            Vec(LirInst) out = {0};
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.op == LI_ADD && in.ty == LT_PTR && in.dst && in.dst <= nv &&
                    in.a && in.a <= nv && in.b && in.b <= nv && is_c[in.b] &&
                    add_base[in.a] && add_off[in.a] + val_c[in.b] <= 4095u) {
                    LirVReg kc = ++f->nvregs;
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_CONST, .ty = LT_I64, .dst = kc,
                        .imm = add_off[in.a] + val_c[in.b],
                        .file_id = in.file_id, .line = in.line,
                    }));
                    in.a = add_base[in.a];
                    in.b = kc;
                }
                vec_push(arena, &out, in);
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
        }
        nv = f->nvregs;
    }

    /* Pass 5: In-block Local CSE (pure ALU/address ops, redundant LI_LOAD, duplicate LI_CHECK_BOUNDS).
     * Also preserves List header loads ([hdr + 8]) across stores to List heap buffers ([*hdr + idx*sz]),
     * and folds constant-condition LTERM_BR branches exposed by store-to-load forwarding. */
    {
        typedef struct CseEnt {
            uint8_t op, ty, src_ty, cond;
            LirVReg a, b, dst;
            LirSlotId slot;
            uint64_t imm;
        } CseEnt;
        CseEnt cse[128];
        typedef struct LoadEnt { uint8_t ty; LirVReg addr; LirVReg val; LirVReg hdr; } LoadEnt;
        LoadEnt loads[64];
        typedef struct BndEnt { LirVReg idx; LirVReg len; } BndEnt;
        BndEnt bnds[32];
        LirVReg *cremap = arena_alloc(arena, (nv + 1) * sizeof *cremap);
        LirVReg *v_ptr_hdr = arena_alloc(arena, (nv + 1) * sizeof *v_ptr_hdr);
        LirVReg *v_off_hdr = arena_alloc(arena, (nv + 1) * sizeof *v_off_hdr);
        bool *c_is5 = arena_alloc(arena, (nv + 1) * sizeof *c_is5);
        uint64_t *c_val5 = arena_alloc(arena, (nv + 1) * sizeof *c_val5);
        bool *v_scalar_slot5 = arena_alloc(arena, (nv + 1) * sizeof *v_scalar_slot5);
        uint32_t *v_slot5 = arena_alloc(arena, (nv + 1) * sizeof *v_slot5);
        uint32_t *v_off5 = arena_alloc(arena, (nv + 1) * sizeof *v_off5);
        LirVReg *v_base5 = arena_alloc(arena, (nv + 1) * sizeof *v_base5);
        uint32_t *v_boff5 = arena_alloc(arena, (nv + 1) * sizeof *v_boff5);
        for (uint32_t v = 0; v <= nv; v++) {
            cremap[v] = v; v_ptr_hdr[v] = 0; v_off_hdr[v] = 0; c_is5[v] = false; c_val5[v] = 0;
            v_scalar_slot5[v] = false;
            v_slot5[v] = UINT32_MAX;
            v_off5[v] = 0;
            v_base5[v] = 0;
            v_boff5[v] = 0;
        }
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= nv && in->slot < nslots) {
                    v_slot5[in->dst] = in->slot;
                    v_off5[in->dst] = (uint32_t)in->imm;
                    if (in->imm == 0 && slot_ok[in->slot])
                        v_scalar_slot5[in->dst] = true;
                }
            }
        }

        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len == 0) continue;
            uint32_t ncse = 0, nloads = 0, nbnds = 0, out_n = 0;
            LirVReg mz_addr = 0;
            uint64_t mz_sz = 0;
            uint32_t mz_slot = UINT32_MAX;
            uint64_t mz_off = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.a) in.a = cremap[in.a];
                if (in.b) in.b = cremap[in.b];
                if (lir_has_call_args(in.op)) {
                    for (uint32_t k = 0; k < in.nargs; k++) {
                        LirVReg av = f->call_args.items[in.first_arg + k];
                        if (av) f->call_args.items[in.first_arg + k] = cremap[av];
                    }
                }
                if (in.op == LI_CHECK_SOME && in.a && c_is5[in.a] && c_val5[in.a] != 0)
                    continue;
                if (in.op == LI_CHECK_BOUNDS) {
                    bool dup = false;
                    for (uint32_t k = 0; k < nbnds; k++) {
                        if (bnds[k].idx == in.a && bnds[k].len == in.b) { dup = true; break; }
                    }
                    if (dup) {
                        if (stats) stats->bounds_eliminated++;
                        continue;
                    }
                    if (nbnds < 32) bnds[nbnds++] = (BndEnt){ .idx = in.a, .len = in.b };
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (in.op == LI_LOAD) {
                    /* Forward LI_MEMZERO(addr, sz) -> LI_LOAD(addr or sub-range) as constant 0! */
                    bool is_mz_hit = false;
                    if (mz_addr && in.ty != LT_V128) {
                        uint64_t lsz = lir_type_size(in.ty);
                        if (in.a == mz_addr && lsz <= mz_sz) {
                            is_mz_hit = true;
                        } else if (mz_slot != UINT32_MAX && in.a && in.a <= nv &&
                                   v_slot5[in.a] == mz_slot && v_off5[in.a] >= mz_off &&
                                   (uint64_t)(v_off5[in.a] - mz_off) + lsz <= mz_sz) {
                            is_mz_hit = true;
                        }
                    }
                    if (is_mz_hit) {
                        in.op = LI_CONST;
                        in.a = 0;
                        in.b = 0;
                        in.imm = 0;
                        if (in.dst && in.dst <= nv) { c_is5[in.dst] = true; c_val5[in.dst] = 0; }
                        bb->insts.items[out_n++] = in;
                        continue;
                    }
                    LirVReg hit = 0;
                    uint32_t ld_s = (in.a && in.a <= nv) ? v_slot5[in.a] : UINT32_MAX;
                    uint32_t ld_o = (ld_s != UINT32_MAX) ? v_off5[in.a] : 0;
                    LirVReg ld_b = (in.a && in.a <= nv) ? (v_base5[in.a] ? v_base5[in.a] : in.a) : 0;
                    uint32_t ld_bo = (in.a && in.a <= nv && v_base5[in.a]) ? v_boff5[in.a] : 0;
                    for (uint32_t k = 0; k < nloads; k++) {
                        if (loads[k].ty != in.ty) continue;
                        if (loads[k].addr == in.a) { hit = loads[k].val; break; }
                        if (ld_s != UINT32_MAX && loads[k].addr <= nv &&
                            v_slot5[loads[k].addr] == ld_s && v_off5[loads[k].addr] == ld_o) {
                            hit = loads[k].val; break;
                        }
                        if (ld_b && loads[k].addr <= nv) {
                            LirVReg eb = v_base5[loads[k].addr] ? v_base5[loads[k].addr] : loads[k].addr;
                            uint32_t ebo = v_base5[loads[k].addr] ? v_boff5[loads[k].addr] : 0;
                            if (eb == ld_b && ebo == ld_bo) { hit = loads[k].val; break; }
                        }
                    }
                    if (hit) {
                        cremap[in.dst] = hit;
                        if (stats) stats->cse_loads_eliminated++;
                        continue;
                    }
                    if (in.ty == LT_PTR && in.a && v_off_hdr[in.a] == 0 && !v_scalar_slot5[in.a])
                        v_ptr_hdr[in.dst] = in.a; /* loaded heap buf ptr from [hdr + 0] (not a scalar ptr slot) */
                    if (nloads < 64) {
                        loads[nloads++] = (LoadEnt){
                            .ty = in.ty, .addr = in.a, .val = in.dst, .hdr = v_off_hdr[in.a],
                        };
                    }
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (in.op == LI_STORE) {
                    mz_addr = 0; mz_sz = 0; mz_slot = UINT32_MAX; mz_off = 0;
                    /* If storing into [(*hdr) + idx], keep cached loads of [hdr + non-zero off] (e.g. List.len). */
                    LirVReg buf_hdr = in.a ? v_ptr_hdr[in.a] : 0;
                    if (buf_hdr) {
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if ((loads[k].hdr == buf_hdr && loads[k].addr != in.a) ||
                                (loads[k].addr <= nv && v_scalar_slot5[loads[k].addr]))
                                loads[keep++] = loads[k];
                        }
                        nloads = keep;
                    } else if (in.a && in.a <= nv && v_scalar_slot5[in.a]) {
                        uint32_t ss = v_slot5[in.a];
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if (loads[k].addr != in.a &&
                                !(loads[k].addr <= nv && v_slot5[loads[k].addr] == ss))
                                loads[keep++] = loads[k];
                        }
                        nloads = keep;
                    } else {
                        uint32_t st_s = (in.a && in.a <= nv) ? v_slot5[in.a] : UINT32_MAX;
                        uint32_t st_o = (st_s != UINT32_MAX) ? v_off5[in.a] : 0;
                        LirVReg st_b = (in.a && in.a <= nv) ? (v_base5[in.a] ? v_base5[in.a] : in.a) : 0;
                        uint32_t st_bo = (in.a && in.a <= nv && v_base5[in.a]) ? v_boff5[in.a] : 0;
                        uint32_t st_sz = (uint32_t)lir_type_size(in.ty);
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if (loads[k].addr <= nv && v_scalar_slot5[loads[k].addr]) {
                                loads[keep++] = loads[k];
                                continue;
                            }
                            uint32_t e_sz = (uint32_t)lir_type_size(loads[k].ty);
                            if (st_s != UINT32_MAX && loads[k].addr <= nv && v_slot5[loads[k].addr] != UINT32_MAX) {
                                uint32_t es = v_slot5[loads[k].addr];
                                uint32_t eo = v_off5[loads[k].addr];
                                if (es != st_s || st_o + st_sz <= eo || eo + e_sz <= st_o)
                                    loads[keep++] = loads[k];
                                continue;
                            }
                            if (st_s == UINT32_MAX && st_b && loads[k].addr <= nv) {
                                LirVReg eb = v_base5[loads[k].addr] ? v_base5[loads[k].addr] : loads[k].addr;
                                uint32_t ebo = v_base5[loads[k].addr] ? v_boff5[loads[k].addr] : 0;
                                if (eb == st_b && (st_bo + st_sz <= ebo || ebo + e_sz <= st_bo))
                                    loads[keep++] = loads[k];
                            }
                        }
                        nloads = keep;
                    }
                    if (nloads < 64) {
                        loads[nloads++] = (LoadEnt){
                            .ty = in.ty, .addr = in.a, .val = in.b, .hdr = v_off_hdr[in.a],
                        };
                    }
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (in.op == LI_MEMCPY) {
                    bool src_is_zero = false;
                    if (mz_addr && in.imm > 0) {
                        if (in.b == mz_addr && in.imm <= mz_sz) {
                            src_is_zero = true;
                        } else if (mz_slot != UINT32_MAX && in.b && in.b <= nv &&
                                   v_slot5[in.b] == mz_slot && v_off5[in.b] >= mz_off &&
                                   (uint64_t)(v_off5[in.b] - mz_off) + in.imm <= mz_sz) {
                            src_is_zero = true;
                        }
                    }
                    if (src_is_zero && in.a) {
                        mz_addr = in.a;
                        mz_sz = in.imm;
                        mz_slot = (in.a <= nv) ? v_slot5[in.a] : UINT32_MAX;
                        mz_off = (mz_slot != UINT32_MAX) ? v_off5[in.a] : 0;
                    } else {
                        mz_addr = 0; mz_sz = 0; mz_slot = UINT32_MAX; mz_off = 0;
                    }
                    uint8_t copied_ty = 0;
                    LirVReg copied_val = 0;
                    uint32_t src_s = (in.b && in.b <= nv) ? v_slot5[in.b] : UINT32_MAX;
                    uint32_t src_o = (src_s != UINT32_MAX) ? v_off5[in.b] : 0;
                    for (uint32_t k = 0; k < nloads; k++) {
                        bool same_src = (loads[k].addr == in.b) ||
                            (src_s != UINT32_MAX && loads[k].addr <= nv &&
                             v_slot5[loads[k].addr] == src_s && v_off5[loads[k].addr] == src_o);
                        if (same_src && loads[k].ty != LT_V128 && lir_type_size(loads[k].ty) <= in.imm) {
                            copied_ty = loads[k].ty;
                            copied_val = loads[k].val;
                            break;
                        }
                    }
                    LirVReg buf_hdr = in.a ? v_ptr_hdr[in.a] : 0;
                    uint32_t dst_s = (in.a && in.a <= nv) ? v_slot5[in.a] : UINT32_MAX;
                    uint64_t dst_o = (dst_s != UINT32_MAX) ? v_off5[in.a] : 0;
                    if (buf_hdr) {
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if (loads[k].hdr == buf_hdr && loads[k].addr != in.a)
                                loads[keep++] = loads[k];
                        }
                        nloads = keep;
                    } else if (dst_s != UINT32_MAX && dst_s < nslots) {
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            uint32_t ls = (loads[k].addr <= nv) ? v_slot5[loads[k].addr] : UINT32_MAX;
                            if (ls == UINT32_MAX || ls >= nslots) continue;
                            if (ls != dst_s) {
                                loads[keep++] = loads[k];
                            } else {
                                uint64_t lo = v_off5[loads[k].addr];
                                uint64_t lsz = lir_type_size(loads[k].ty);
                                if (lo + lsz <= dst_o || dst_o + in.imm <= lo)
                                    loads[keep++] = loads[k];
                            }
                        }
                        nloads = keep;
                    } else {
                        nloads = 0;
                    }
                    if (copied_val && in.a && nloads < 64) {
                        loads[nloads++] = (LoadEnt){
                            .ty = copied_ty, .addr = in.a, .val = copied_val, .hdr = v_off_hdr[in.a],
                        };
                    }
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (lir_inst_may_write_unknown_mem(&in)) {
                    if (in.op == LI_CALL && (in.cond & LCF_RO_SRET)) {
                        /* Read-only sret call only writes its single sret slot; keep all other loads! */
                        uint32_t sret_s = lir_call_ro_sret_slot(f, &in, v_slot5, nv, nslots);
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if (v_scalar_slot5[loads[k].addr]) {
                                loads[keep++] = loads[k];
                            } else if (sret_s != UINT32_MAX) {
                                uint32_t ls = (loads[k].addr <= nv) ? v_slot5[loads[k].addr] : UINT32_MAX;
                                uint32_t lhs = (loads[k].hdr <= nv) ? v_slot5[loads[k].hdr] : UINT32_MAX;
                                if (ls != sret_s && lhs != sret_s)
                                    loads[keep++] = loads[k];
                            }
                        }
                        if (keep < nloads && stats) stats->cse_invalidated_call++;
                        nloads = keep;
                    } else if (in.op == LI_CALL && (in.cond & LCF_ARG_SHALLOW)) {
                        /* Shallow arg-only call: preserve non-escaping scalar slots and heap loads
                         * if every pointer arg is a local stack slot distinct from cached loads. */
                        uint32_t sh_s[8];
                        uint32_t n_sh = 0;
                        bool all_local = lir_call_shallow_local_slots(f, &in, v_slot5, nv, nslots,
                                                                      first_temp_slot, sh_s, &n_sh, 8);
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if (v_scalar_slot5[loads[k].addr]) {
                                loads[keep++] = loads[k];
                            } else if (all_local) {
                                uint32_t ls = (loads[k].addr <= nv) ? v_slot5[loads[k].addr] : UINT32_MAX;
                                uint32_t lhs = (loads[k].hdr <= nv) ? v_slot5[loads[k].hdr] : UINT32_MAX;
                                bool hit_arg = false;
                                for (uint32_t j = 0; j < n_sh; j++) {
                                    if (ls == sh_s[j] || lhs == sh_s[j]) { hit_arg = true; break; }
                                }
                                if (!hit_arg) loads[keep++] = loads[k];
                            }
                        }
                        if (keep < nloads && stats) stats->cse_invalidated_call++;
                        nloads = keep;
                    } else {
                        /* General call/memzero/SIMD: non-escaping scalar slots STILL cannot alias! */
                        uint32_t keep = 0;
                        for (uint32_t k = 0; k < nloads; k++) {
                            if (v_scalar_slot5[loads[k].addr])
                                loads[keep++] = loads[k];
                        }
                        if (keep < nloads && stats && (in.op == LI_CALL || in.op == LI_CALL_INDIRECT))
                            stats->cse_invalidated_call++;
                        nloads = keep;
                    }
                    if (in.op == LI_MEMZERO && in.a && in.imm > 0) {
                        mz_addr = in.a; mz_sz = in.imm;
                        mz_slot = (in.a <= nv) ? v_slot5[in.a] : UINT32_MAX;
                        mz_off = (mz_slot != UINT32_MAX) ? v_off5[in.a] : 0;
                    } else {
                        mz_addr = 0; mz_sz = 0; mz_slot = UINT32_MAX; mz_off = 0;
                    }
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                /* Algebraic & constant folding in Pass 5 CSE (including provably non-overflowing
                 * constant OVF ops exposed by Pass 5 store-to-load / memzero forwarding). */
                if (in.dst && in.dst <= nv && in.ty != LT_F32 && in.ty != LT_F64 && in.ty != LT_V128) {
                    bool ca = (in.a && in.a <= nv && c_is5[in.a]);
                    bool cb = (in.b && in.b <= nv && c_is5[in.b]);
                    if ((in.op == LI_ADD && cb && c_val5[in.b] == 0) ||
                        (in.op == LI_SUB && cb && c_val5[in.b] == 0) ||
                        (in.op == LI_MUL && cb && c_val5[in.b] == 1)) {
                        cremap[in.dst] = in.a;
                        if (ca) { c_is5[in.dst] = true; c_val5[in.dst] = c_val5[in.a]; }
                        if (stats) stats->cse_eliminated++;
                        continue;
                    }
                    if ((in.op == LI_ADD && ca && c_val5[in.a] == 0) ||
                        (in.op == LI_MUL && ca && c_val5[in.a] == 1)) {
                        cremap[in.dst] = in.b;
                        if (cb) { c_is5[in.dst] = true; c_val5[in.dst] = c_val5[in.b]; }
                        if (stats) stats->cse_eliminated++;
                        continue;
                    }
                    if (in.op == LI_MUL && ((ca && c_val5[in.a] == 0) || (cb && c_val5[in.b] == 0))) {
                        in.op = LI_CONST; in.a = 0; in.b = 0; in.imm = 0;
                        c_is5[in.dst] = true; c_val5[in.dst] = 0;
                    } else if ((ca && (!in.b || cb)) &&
                               (in.op == LI_ADD || in.op == LI_SUB || in.op == LI_MUL ||
                                in.op == LI_ADD_OVF || in.op == LI_SUB_OVF || in.op == LI_MUL_OVF ||
                                in.op == LI_AND || in.op == LI_OR || in.op == LI_XOR ||
                                in.op == LI_SHL || in.op == LI_LSHR || in.op == LI_ASHR ||
                                in.op == LI_ROL || in.op == LI_ROR ||
                                in.op == LI_SEXT || in.op == LI_ZEXT || in.op == LI_TRUNC ||
                                in.op == LI_ICMP)) {
                        uint64_t folded = 0;
                        if (ssa_eval_const_inst(&in, c_val5[in.a], in.b ? c_val5[in.b] : 0, 0, &folded)) {
                            if (in.op == LI_ADD_OVF || in.op == LI_SUB_OVF || in.op == LI_MUL_OVF)
                                if (stats) stats->ovf_eliminated++;
                            in.op = LI_CONST; in.a = 0; in.b = 0; in.cond = 0; in.imm = folded;
                            c_is5[in.dst] = true; c_val5[in.dst] = folded;
                        }
                    }
                }
                bool is_pure = (in.dst != 0) &&
                    (in.op == LI_CONST || in.op == LI_SLOT_ADDR || in.op == LI_ADD || in.op == LI_SUB ||
                     in.op == LI_MUL || in.op == LI_UMULH || in.op == LI_SMULH ||
                     in.op == LI_AND || in.op == LI_OR || in.op == LI_XOR ||
                     in.op == LI_SHL || in.op == LI_LSHR || in.op == LI_ASHR ||
                     in.op == LI_ROL || in.op == LI_ROR ||
                     in.op == LI_SEXT || in.op == LI_ZEXT || in.op == LI_TRUNC || in.op == LI_ICMP ||
                     in.op == LI_VDUP);
                if (is_pure) {
                    LirVReg hit = 0;
                    for (uint32_t k = 0; k < ncse; k++) {
                        if (cse[k].op == in.op && cse[k].ty == in.ty && cse[k].src_ty == in.src_ty &&
                            cse[k].cond == in.cond && cse[k].a == in.a && cse[k].b == in.b &&
                            cse[k].slot == in.slot && cse[k].imm == in.imm) {
                            hit = cse[k].dst;
                            break;
                        }
                    }
                    if (hit) {
                        cremap[in.dst] = hit;
                        if (stats) stats->cse_eliminated++;
                        continue;
                    }
                    if (in.op == LI_CONST) { c_is5[in.dst] = true; c_val5[in.dst] = in.imm; }
                    if (in.op == LI_ADD && in.a && in.b) {
                        if (v_ptr_hdr[in.a]) v_ptr_hdr[in.dst] = v_ptr_hdr[in.a];
                        else if (c_is5[in.b] && c_val5[in.b] > 0) v_off_hdr[in.dst] = in.a;
                        if (in.a <= nv && v_slot5[in.a] != UINT32_MAX &&
                            in.b <= nv && c_is5[in.b] && c_val5[in.b] <= 0x100000u &&
                            in.dst <= nv) {
                            v_slot5[in.dst] = v_slot5[in.a];
                            v_off5[in.dst] = v_off5[in.a] + (uint32_t)c_val5[in.b];
                        }
                        if (in.a <= nv && in.b <= nv && c_is5[in.b] && c_val5[in.b] <= 0x100000u &&
                            in.dst <= nv) {
                            v_base5[in.dst] = v_base5[in.a] ? v_base5[in.a] : in.a;
                            v_boff5[in.dst] = (v_base5[in.a] ? v_boff5[in.a] : 0) + (uint32_t)c_val5[in.b];
                        }
                    }
                    if (ncse < 128) {
                        cse[ncse++] = (CseEnt){
                            .op = in.op, .ty = in.ty, .src_ty = in.src_ty, .cond = in.cond,
                            .a = in.a, .b = in.b, .dst = in.dst, .slot = in.slot, .imm = in.imm,
                        };
                    }
                }
                bb->insts.items[out_n++] = in;
            }
            bb->insts.len = out_n;
            if (bb->term.val) bb->term.val = cremap[bb->term.val];
            if (bb->term.val2) bb->term.val2 = cremap[bb->term.val2];
            if (bb->term.kind == LTERM_BR && bb->term.val && c_is5[bb->term.val]) {
                bb->term.target = c_val5[bb->term.val] ? bb->term.target : bb->term.other;
                bb->term.other = 0;
                bb->term.val = 0;
                bb->term.kind = LTERM_JMP;
            }
        }
        lir_apply_vreg_remap(f, cremap, nv);

        /* Pass 5b: In-block Div/Rem Pairing.
         * When a block computes both `r = a % c` and `q = a / c` for the same non-trapping
         * constant divisor `c > 1` (e.g. `d = n % 10; n = n / 10;` in decimal formatting),
         * compute `q = a / c` once and derive `r = a - q * c`. */
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len < 2) continue;
            bool any_pair = false;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if ((in->op == LI_UREM || in->op == LI_SREM) &&
                    (in->ty == LT_I32 || in->ty == LT_I64) &&
                    in->b && in->b <= nv && c_is5[in->b] && c_val5[in->b] > 1 &&
                    !(in->op == LI_SREM && ((int64_t)c_val5[in->b] <= 1 ||
                                            (in->ty == LT_I32 && (int32_t)c_val5[in->b] <= 1)))) {
                    uint8_t div_op = (in->op == LI_UREM) ? LI_UDIV : LI_SDIV;
                    for (uint32_t jj = 0; jj < bb->insts.len; jj++) {
                        const LirInst *jn = &bb->insts.items[jj];
                        if (jn->op == div_op && jn->ty == in->ty && jn->a == in->a && jn->b == in->b) {
                            any_pair = true;
                            break;
                        }
                    }
                    if (any_pair) break;
                }
            }
            if (!any_pair) continue;

            uint32_t n = bb->insts.len;
            int32_t *pair_div = arena_alloc(arena, n * sizeof *pair_div);
            bool *del_div = arena_alloc(arena, n * sizeof *del_div);
            for (uint32_t i = 0; i < n; i++) { pair_div[i] = -1; del_div[i] = false; }
            for (uint32_t ii = 0; ii < n; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if ((in->op == LI_UREM || in->op == LI_SREM) &&
                    (in->ty == LT_I32 || in->ty == LT_I64) &&
                    in->b && in->b <= nv && c_is5[in->b] && c_val5[in->b] > 1 &&
                    !(in->op == LI_SREM && ((int64_t)c_val5[in->b] <= 1 ||
                                            (in->ty == LT_I32 && (int32_t)c_val5[in->b] <= 1)))) {
                    uint8_t div_op = (in->op == LI_UREM) ? LI_UDIV : LI_SDIV;
                    for (uint32_t jj = 0; jj < n; jj++) {
                        if (del_div[jj]) continue;
                        const LirInst *jn = &bb->insts.items[jj];
                        if (jn->op == div_op && jn->ty == in->ty && jn->a == in->a && jn->b == in->b) {
                            pair_div[ii] = (int32_t)jj;
                            if (jj > ii) del_div[jj] = true;
                            break;
                        }
                    }
                }
            }
            Vec(LirInst) out = {0};
            for (uint32_t ii = 0; ii < n; ii++) {
                if (del_div[ii]) continue;
                LirInst in = bb->insts.items[ii];
                if (pair_div[ii] >= 0) {
                    uint32_t jj = (uint32_t)pair_div[ii];
                    LirInst jn = bb->insts.items[jj];
                    if (jj > ii) vec_push(arena, &out, jn); /* hoist pure div before rem */
                    LirVReg prod = ++f->nvregs;
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_MUL, .ty = in.ty, .dst = prod, .a = jn.dst, .b = in.b,
                        .file_id = in.file_id, .line = in.line,
                    }));
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_SUB, .ty = in.ty, .dst = in.dst, .a = in.a, .b = prod,
                        .file_id = in.file_id, .line = in.line,
                    }));
                } else {
                    vec_push(arena, &out, in);
                }
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
        }
    }

}

void lir_opt_mem_post_cse_memcpy(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                                 LirOptStats *stats)
{
    (void)first_temp_slot; (void)stats;
    /* Pass 5d: Post-CSE Block Merge + Dead-Temp `LI_MEMCPY` Forwarding (intra-block & cross-block).
     * 1. Merge single-predecessor LTERM_JMP blocks newly exposed by Pass 5 constant-branch folding.
     * 2. Intra-block multi-pass sub-range forwarding: collapses chained `Option[T]` / struct copies
     *    (`arr[i] -> s111 -> s107+8 -> s24 -> s31 -> fields`) directly to the original source.
     * 3. Cross-block single-def dead-temp forwarding: eliminates intermediate unwrap copies
     *    (`memcpy(tmp, opt+8, N)` in B1 -> `memcpy(sret+off, tmp, N)` in dominated B2). */
    {
        uint32_t nb5d = f->blocks.len;
        bool *r5d = arena_alloc(arena, (nb5d + 1) * sizeof *r5d);
        memset(r5d, 0, (nb5d + 1) * sizeof *r5d);
        uint32_t *rq5d = arena_alloc(arena, (nb5d + 1) * sizeof *rq5d);
        uint32_t rh5 = 0, rt5 = 0;
        if (nb5d > 0) { r5d[0] = true; rq5d[rt5++] = 0; }
        while (rh5 < rt5) {
            const LirTerm *t = &f->blocks.items[rq5d[rh5++]].term;
            if (t->kind == LTERM_JMP && t->target < nb5d && !r5d[t->target]) {
                r5d[t->target] = true; rq5d[rt5++] = t->target;
            } else if (t->kind == LTERM_BR) {
                if (t->target < nb5d && !r5d[t->target]) { r5d[t->target] = true; rq5d[rt5++] = t->target; }
                if (t->other < nb5d && !r5d[t->other]) { r5d[t->other] = true; rq5d[rt5++] = t->other; }
            }
        }
        /* Step 1: Post-CSE single-predecessor JMP block merge over reachable blocks. */
        {
            uint32_t *p5d = arena_alloc(arena, (nb5d + 1) * sizeof *p5d);
            bool merged5d = true;
            for (int pass = 0; pass < 4 && merged5d; pass++) {
                merged5d = false;
                memset(p5d, 0, (nb5d + 1) * sizeof *p5d);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) p5d[t->target]++;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) p5d[t->target]++;
                        if (t->other < nb5d) p5d[t->other]++;
                    }
                }
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    LirBlock *a = &f->blocks.items[bi];
                    if (a->term.kind != LTERM_JMP || a->term.target >= nb5d) continue;
                    uint32_t tid = a->term.target;
                    if (tid == bi || tid == 0 || !r5d[tid] || p5d[tid] != 1) continue;
                    LirBlock *b = &f->blocks.items[tid];
                    for (uint32_t ii = 0; ii < b->insts.len; ii++)
                        vec_push(arena, &a->insts, b->insts.items[ii]);
                    a->term = b->term;
                    b->insts.len = 0;
                    b->term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                    r5d[tid] = false;
                    p5d[tid] = 0;
                    merged5d = true;
                }
            }
        }

        uint32_t nv5d = f->nvregs;
        uint32_t ns5d = f->slots.len;
        uint32_t *sb_bb = arena_alloc(arena, (ns5d + 1) * sizeof *sb_bb);
        bool *sb_bad = arena_alloc(arena, (ns5d + 1) * sizeof *sb_bad);
        bool *s_no_esc = arena_alloc(arena, (ns5d + 1) * sizeof *s_no_esc);
        bool *s_no_esc_nonexit = arena_alloc(arena, (ns5d + 1) * sizeof *s_no_esc_nonexit);
        bool *s_sret_only = arena_alloc(arena, (ns5d + 1) * sizeof *s_sret_only);
        for (uint32_t s = 0; s <= ns5d; s++) {
            sb_bb[s] = UINT32_MAX;
            sb_bad[s] = (s < first_temp_slot);
            s_no_esc[s] = (s >= first_temp_slot);
            s_no_esc_nonexit[s] = (s >= first_temp_slot);
            s_sret_only[s] = (s >= first_temp_slot);
        }
        uint32_t *va_s = arena_alloc(arena, (nv5d + 1) * sizeof *va_s);
        uint32_t *va_o = arena_alloc(arena, (nv5d + 1) * sizeof *va_o);
        bool *c5d_is = arena_alloc(arena, (nv5d + 1) * sizeof *c5d_is);
        uint64_t *c5d_v = arena_alloc(arena, (nv5d + 1) * sizeof *c5d_v);
        for (uint32_t v = 0; v <= nv5d; v++) { va_s[v] = UINT32_MAX; va_o[v] = 0; c5d_is[v] = false; }
        for (uint32_t bi = 0; bi < nb5d; bi++) {
            if (!r5d[bi]) continue;
            const LirBlock *bb = &f->blocks.items[bi];
            bool is_exit_blk = (bb->term.kind == LTERM_RET) ||
                (bb->term.kind == LTERM_JMP && bb->term.target < nb5d &&
                 f->blocks.items[bb->term.target].term.kind == LTERM_RET &&
                 f->blocks.items[bb->term.target].insts.len == 0);
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_CONST && in->dst && in->dst <= nv5d) {
                    c5d_is[in->dst] = true; c5d_v[in->dst] = in->imm;
                } else if (in->op == LI_SLOT_ADDR && in->slot < ns5d) {
                    if (in->dst && in->dst <= nv5d) { va_s[in->dst] = in->slot; va_o[in->dst] = (uint32_t)in->imm; }
                    if (sb_bb[in->slot] == UINT32_MAX) sb_bb[in->slot] = bi;
                    else if (sb_bb[in->slot] != bi) sb_bad[in->slot] = true;
                } else if (in->op == LI_ADD && in->dst && in->dst <= nv5d &&
                           in->a && in->a <= nv5d && va_s[in->a] != UINT32_MAX &&
                           in->b && in->b <= nv5d && c5d_is[in->b]) {
                    va_s[in->dst] = va_s[in->a];
                    va_o[in->dst] = va_o[in->a] + (uint32_t)c5d_v[in->b];
                } else if (in->op == LI_ADD && in->a && in->a <= nv5d && va_s[in->a] != UINT32_MAX) {
                    s_no_esc[va_s[in->a]] = false;
                    s_no_esc_nonexit[va_s[in->a]] = false;
                    s_sret_only[va_s[in->a]] = false;
                }
            }
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->b && in->b <= nv5d && va_s[in->b] != UINT32_MAX) {
                    s_no_esc[va_s[in->b]] = false;
                    s_no_esc_nonexit[va_s[in->b]] = false;
                    s_sret_only[va_s[in->b]] = false;
                }
                if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= nv5d && va_s[av] != UINT32_MAX) {
                            s_no_esc[va_s[av]] = false;
                            if (!is_exit_blk) s_no_esc_nonexit[va_s[av]] = false;
                            if (in->op != LI_CALL || k != 0 || va_o[av] != 0)
                                s_sret_only[va_s[av]] = false;
                        }
                    }
                }
            }
        }
        /* Step 2: Intra-block multi-pass sub-range & multi-read LI_MEMCPY forwarding. */
        for (uint32_t bi = 0; bi < nb5d; bi++) {
            if (!r5d[bi]) continue;
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len < 3) continue;
            for (int iter5d = 0; iter5d < 4; iter5d++) {
                uint32_t nmc = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++)
                    if (bb->insts.items[ii].op == LI_MEMCPY) nmc++;
                if (nmc < 2) break;
                if (f->nvregs > nv5d) {
                    uint32_t new_nv = f->nvregs;
                    uint32_t *n_vas = arena_alloc(arena, (new_nv + 1) * sizeof *n_vas);
                    uint32_t *n_vao = arena_alloc(arena, (new_nv + 1) * sizeof *n_vao);
                    bool *n_cis = arena_alloc(arena, (new_nv + 1) * sizeof *n_cis);
                    uint64_t *n_cv = arena_alloc(arena, (new_nv + 1) * sizeof *n_cv);
                    memcpy(n_vas, va_s, (nv5d + 1) * sizeof *va_s);
                    memcpy(n_vao, va_o, (nv5d + 1) * sizeof *va_o);
                    memcpy(n_cis, c5d_is, (nv5d + 1) * sizeof *c5d_is);
                    memcpy(n_cv, c5d_v, (nv5d + 1) * sizeof *c5d_v);
                    for (uint32_t v = nv5d + 1; v <= new_nv; v++) {
                        n_vas[v] = UINT32_MAX; n_vao[v] = 0; n_cis[v] = false; n_cv[v] = 0;
                    }
                    va_s = n_vas; va_o = n_vao; c5d_is = n_cis; c5d_v = n_cv;
                    nv5d = new_nv;
                }
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->dst && in->dst <= nv5d) {
                        va_s[in->dst] = UINT32_MAX; va_o[in->dst] = 0; c5d_is[in->dst] = false;
                    }
                    if (in->op == LI_CONST && in->dst <= nv5d) {
                        c5d_is[in->dst] = true; c5d_v[in->dst] = in->imm;
                    } else if (in->op == LI_SLOT_ADDR && in->dst <= nv5d && in->slot < ns5d) {
                        va_s[in->dst] = in->slot; va_o[in->dst] = (uint32_t)in->imm;
                    } else if (in->op == LI_ADD && in->dst <= nv5d && in->a && in->a <= nv5d &&
                               va_s[in->a] != UINT32_MAX && in->b && in->b <= nv5d && c5d_is[in->b]) {
                        va_s[in->dst] = va_s[in->a];
                        va_o[in->dst] = va_o[in->a] + (uint32_t)c5d_v[in->b];
                    }
                }
                bool changed5d = false;
                bool is_exit_bi = (bb->term.kind == LTERM_RET) ||
                    (bb->term.kind == LTERM_JMP && bb->term.target < nb5d &&
                     f->blocks.items[bb->term.target].term.kind == LTERM_RET &&
                     f->blocks.items[bb->term.target].insts.len == 0);
                for (uint32_t i1 = 0; i1 < bb->insts.len; i1++) {
                    const LirInst *mc1 = &bb->insts.items[i1];
                    if (mc1->op != LI_MEMCPY || !mc1->a || !mc1->b || mc1->a > nv5d || mc1->b > nv5d) continue;
                    uint32_t st = va_s[mc1->a];
                    uint32_t off = va_o[mc1->a];
                    uint64_t len = mc1->imm;
                    if (st == UINT32_MAX || sb_bad[st] || sb_bb[st] != bi || len == 0) continue;
                    uint32_t i2s[4];
                    uint32_t i2_deltas[4];
                    uint32_t ni2 = 0;
                    uint32_t last_i2 = 0;
                    uint32_t tag_st_idx = UINT32_MAX;
                    bool ok = true;
                    /* First pass: locate all reads/writes of `st` in `bb`. */
                    for (uint32_t ii = 0; ii < bb->insts.len && ok; ii++) {
                        if (ii == i1) continue;
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) {
                            for (uint32_t k = 0; k < in->nargs; k++) {
                                LirVReg av = f->call_args.items[in->first_arg + k];
                                if (av && av <= nv5d && va_s[av] == st) { ok = false; break; }
                            }
                            continue;
                        }
                        if (in->op == LI_STORE && in->b && in->b <= nv5d && va_s[in->b] == st) { ok = false; break; }
                        if (in->op == LI_STORE && in->a && in->a <= nv5d && va_s[in->a] == st) {
                            if (off >= 1 && in->ty == LT_I8 && va_o[in->a] == 0 && tag_st_idx == UINT32_MAX) {
                                tag_st_idx = ii;
                                continue;
                            }
                            ok = false; break;
                        }
                        if (in->op == LI_LOAD && in->a && in->a <= nv5d && va_s[in->a] == st) { ok = false; break; }
                        if (in->op == LI_MEMZERO && in->a && in->a <= nv5d && va_s[in->a] == st) { ok = false; break; }
                        if (in->op == LI_MEMCPY) {
                            bool reads_st = (in->b && in->b <= nv5d && va_s[in->b] == st);
                            bool writes_st = (in->a && in->a <= nv5d && va_s[in->a] == st);
                            if (writes_st) { ok = false; break; }
                            if (reads_st) {
                                if (ii > i1 && ni2 < 4 &&
                                    va_o[in->b] >= off &&
                                    (uint64_t)(va_o[in->b] - off) + in->imm <= len) {
                                    i2s[ni2] = ii;
                                    i2_deltas[ni2] = va_o[in->b] - off;
                                    ni2++;
                                    last_i2 = ii;
                                } else {
                                    ok = false; break;
                                }
                            }
                        }
                    }
                    if (!ok || ni2 == 0) continue;
                    /* Second pass: ensure `mc1->b` (and any `i2` dst) is not clobbered in `(i1, last_i2)`. */
                    uint32_t src_s = va_s[mc1->b];
                    for (uint32_t ii = i1 + 1; ii < last_i2 && ok; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) { ok = false; break; }
                        if (in->op == LI_MEMZERO) { ok = false; break; }
                        if (in->op == LI_STORE) {
                            uint32_t ds = (in->a && in->a <= nv5d) ? va_s[in->a] : UINT32_MAX;
                            if (ds == st) continue;
                            bool ds_safe = (ds != UINT32_MAX && ds < ns5d && src_s != ds &&
                                            (s_no_esc[ds] || (!is_exit_bi && s_no_esc_nonexit[ds])));
                            if (!ds_safe) { ok = false; break; }
                        } else if (in->op == LI_MEMCPY) {
                            bool is_one_of_i2 = false;
                            for (uint32_t k = 0; k < ni2; k++)
                                if (i2s[k] == ii) { is_one_of_i2 = true; break; }
                            if (is_one_of_i2) {
                                uint32_t ds = (in->a && in->a <= nv5d) ? va_s[in->a] : UINT32_MAX;
                                if (ds == UINT32_MAX || ds >= ns5d || !s_no_esc[ds] || src_s == ds) {
                                    ok = false; break;
                                }
                            } else {
                                ok = false; break;
                            }
                        }
                    }
                    if (!ok) continue;
                    /* Apply forwarding! If any i2 needs `delta > 0`, rebuild `bb->insts` with `const + add`. */
                    bool needs_insert = false;
                    for (uint32_t k = 0; k < ni2; k++)
                        if (i2_deltas[k] > 0) needs_insert = true;
                    LirVReg orig_b = mc1->b;
                    uint16_t fid1 = mc1->file_id;
                    uint32_t ln1 = mc1->line;
                    if (!needs_insert) {
                        for (uint32_t k = 0; k < ni2; k++)
                            bb->insts.items[i2s[k]].b = orig_b;
                        bb->insts.items[i1].op = 255;
                        if (tag_st_idx != UINT32_MAX) bb->insts.items[tag_st_idx].op = 255;
                        sb_bad[st] = true;
                        changed5d = true;
                    } else {
                        Vec(LirInst) out = { 0 };
                        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                            if (ii == i1 || ii == tag_st_idx || bb->insts.items[ii].op == 255) continue;
                            LirInst cur = bb->insts.items[ii];
                            for (uint32_t k = 0; k < ni2; k++) {
                                if (i2s[k] == ii) {
                                    if (i2_deltas[k] == 0) {
                                        cur.b = orig_b;
                                    } else {
                                        LirVReg vc = ++f->nvregs;
                                        LirVReg vp = ++f->nvregs;
                                        vec_push(arena, &out, ((LirInst){
                                            .op = LI_CONST, .ty = LT_I64, .dst = vc,
                                            .imm = i2_deltas[k], .file_id = fid1, .line = ln1,
                                        }));
                                        vec_push(arena, &out, ((LirInst){
                                            .op = LI_ADD, .ty = LT_PTR, .dst = vp,
                                            .a = orig_b, .b = vc, .file_id = fid1, .line = ln1,
                                        }));
                                        cur.b = vp;
                                    }
                                    break;
                                }
                            }
                            vec_push(arena, &out, cur);
                        }
                        bb->insts.items = out.items;
                        bb->insts.len = out.len;
                        bb->insts.cap = out.cap;
                        sb_bad[st] = true;
                        changed5d = true;
                        break; /* restart inner pass with rebuilt indices */
                    }
                }
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    if (bb->insts.items[ii].op != 255)
                        bb->insts.items[out_n++] = bb->insts.items[ii];
                }
                bb->insts.len = out_n;
                if (!changed5d) break;
            }
        }

        /* Step 3: Cross-block single-def dead-temp `LI_MEMCPY` forwarding.
         * If local non-escaping slot `st` is written ONCE by `mc1 = memcpy(st+0, orig+off, len)` in B1
         * (where `orig` is a local non-escaping slot) and read ONCE by `mc2 = memcpy(dst, st+0, len)`
         * in B2 (B1 != B2), B1 dominates B2, and `orig` is not written on any path from `mc1` to `mc2`,
         * forward `mc2` directly to `orig+off` and delete `mc1`. */
        {
            if (f->nvregs > nv5d) {
                uint32_t new_nv = f->nvregs;
                uint32_t *n_vas = arena_alloc(arena, (new_nv + 1) * sizeof *n_vas);
                uint32_t *n_vao = arena_alloc(arena, (new_nv + 1) * sizeof *n_vao);
                bool *n_cis = arena_alloc(arena, (new_nv + 1) * sizeof *n_cis);
                uint64_t *n_cv = arena_alloc(arena, (new_nv + 1) * sizeof *n_cv);
                for (uint32_t v = 0; v <= new_nv; v++) {
                    n_vas[v] = UINT32_MAX; n_vao[v] = 0; n_cis[v] = false; n_cv[v] = 0;
                }
                va_s = n_vas; va_o = n_vao; c5d_is = n_cis; c5d_v = n_cv;
                nv5d = new_nv;
            }
            for (uint32_t v = 0; v <= nv5d; v++) { va_s[v] = UINT32_MAX; va_o[v] = 0; c5d_is[v] = false; }
            uint32_t *xb_w_bb = arena_alloc(arena, (ns5d + 1) * sizeof *xb_w_bb);
            uint32_t *xb_w_ii = arena_alloc(arena, (ns5d + 1) * sizeof *xb_w_ii);
            uint32_t *xb_r_bb = arena_alloc(arena, (ns5d + 1) * sizeof *xb_r_bb);
            uint32_t *xb_r_ii = arena_alloc(arena, (ns5d + 1) * sizeof *xb_r_ii);
            uint32_t *xb_orig_s = arena_alloc(arena, (ns5d + 1) * sizeof *xb_orig_s);
            uint32_t *xb_orig_o = arena_alloc(arena, (ns5d + 1) * sizeof *xb_orig_o);
            uint64_t *xb_len = arena_alloc(arena, (ns5d + 1) * sizeof *xb_len);
            uint8_t *xb_w_cnt = arena_alloc(arena, (ns5d + 1) * sizeof *xb_w_cnt);
            uint8_t *xb_r_cnt = arena_alloc(arena, (ns5d + 1) * sizeof *xb_r_cnt);
            bool *xb_bad = arena_alloc(arena, (ns5d + 1) * sizeof *xb_bad);
            for (uint32_t s = 0; s <= ns5d; s++) {
                xb_w_bb[s] = UINT32_MAX; xb_r_bb[s] = UINT32_MAX;
                xb_w_cnt[s] = 0; xb_r_cnt[s] = 0;
                xb_bad[s] = (s < first_temp_slot || !s_no_esc[s]);
            }
            for (uint32_t bi = 0; bi < nb5d; bi++) {
                if (!r5d[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CONST && in->dst && in->dst <= nv5d) {
                        c5d_is[in->dst] = true; c5d_v[in->dst] = in->imm;
                    } else if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= nv5d && in->slot < ns5d) {
                        va_s[in->dst] = in->slot; va_o[in->dst] = (uint32_t)in->imm;
                    } else if (in->op == LI_ADD && in->dst && in->dst <= nv5d &&
                               in->a && in->a <= nv5d && va_s[in->a] != UINT32_MAX &&
                               in->b && in->b <= nv5d && c5d_is[in->b]) {
                        va_s[in->dst] = va_s[in->a];
                        va_o[in->dst] = va_o[in->a] + (uint32_t)c5d_v[in->b];
                    }
                }
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_MEMCPY) {
                        uint32_t ds = (in->a && in->a <= nv5d) ? va_s[in->a] : UINT32_MAX;
                        uint32_t ss = (in->b && in->b <= nv5d) ? va_s[in->b] : UINT32_MAX;
                        if (ds < ns5d) {
                            if (xb_w_cnt[ds] == 0 && va_o[in->a] == 0 && in->imm > 0 &&
                                ss < ns5d && ss != ds && (s_no_esc[ss] || s_sret_only[ss])) {
                                xb_w_bb[ds] = bi; xb_w_ii[ds] = ii;
                                xb_orig_s[ds] = ss; xb_orig_o[ds] = va_o[in->b];
                                xb_len[ds] = in->imm;
                                xb_w_cnt[ds] = 1;
                            } else {
                                xb_bad[ds] = true;
                            }
                        }
                        if (ss < ns5d) {
                            if (xb_r_cnt[ss] == 0 && va_o[in->b] == 0) {
                                xb_r_bb[ss] = bi; xb_r_ii[ss] = ii;
                                xb_r_cnt[ss] = 1;
                            } else {
                                xb_bad[ss] = true;
                            }
                        }
                    } else if (in->op == LI_LOAD || in->op == LI_STORE || in->op == LI_MEMZERO) {
                        if (in->a && in->a <= nv5d && va_s[in->a] < ns5d) xb_bad[va_s[in->a]] = true;
                        if (in->op == LI_STORE && in->b && in->b <= nv5d && va_s[in->b] < ns5d) xb_bad[va_s[in->b]] = true;
                    }
                }
            }
            /* Check if any candidates exist before building pred lists. */
            bool any_xb = false;
            for (uint32_t s = first_temp_slot; s < ns5d; s++) {
                if (!xb_bad[s] && xb_w_cnt[s] == 1 && xb_r_cnt[s] == 1 &&
                    xb_w_bb[s] != xb_r_bb[s] &&
                    f->blocks.items[xb_r_bb[s]].insts.items[xb_r_ii[s]].imm == xb_len[s]) {
                    any_xb = true;
                    break;
                }
            }
            if (any_xb) {
                uint32_t *pcnt = arena_alloc(arena, (nb5d + 1) * sizeof *pcnt);
                memset(pcnt, 0, (nb5d + 1) * sizeof *pcnt);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) pcnt[t->target]++;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) pcnt[t->target]++;
                        if (t->other < nb5d) pcnt[t->other]++;
                    }
                }
                uint32_t *poff = arena_alloc(arena, (nb5d + 2) * sizeof *poff);
                poff[0] = 0;
                for (uint32_t bi = 0; bi < nb5d; bi++) poff[bi + 1] = poff[bi] + pcnt[bi];
                uint32_t *plist = arena_alloc(arena, (poff[nb5d] + 1) * sizeof *plist);
                uint32_t *pcur = arena_alloc(arena, (nb5d + 1) * sizeof *pcur);
                memcpy(pcur, poff, (nb5d + 1) * sizeof *pcur);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) plist[pcur[t->target]++] = bi;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) plist[pcur[t->target]++] = bi;
                        if (t->other < nb5d) plist[pcur[t->other]++] = bi;
                    }
                }
                bool *vis = arena_alloc(arena, (nb5d + 1) * sizeof *vis);
                uint32_t *bq = arena_alloc(arena, (nb5d + 1) * sizeof *bq);
                bool *xb_fwd = arena_alloc(arena, (ns5d + 1) * sizeof *xb_fwd);
                memset(xb_fwd, 0, (ns5d + 1) * sizeof *xb_fwd);
                for (uint32_t s = first_temp_slot; s < ns5d; s++) {
                    if (xb_bad[s] || xb_w_cnt[s] != 1 || xb_r_cnt[s] != 1) continue;
                    uint32_t b1 = xb_w_bb[s], i1 = xb_w_ii[s];
                    uint32_t b2 = xb_r_bb[s], i2 = xb_r_ii[s];
                    if (b1 == b2) continue;
                    if (i1 >= f->blocks.items[b1].insts.len || i2 >= f->blocks.items[b2].insts.len) continue;
                    if (f->blocks.items[b1].insts.items[i1].op != LI_MEMCPY ||
                        f->blocks.items[b2].insts.items[i2].op != LI_MEMCPY ||
                        f->blocks.items[b2].insts.items[i2].imm != xb_len[s])
                        continue;
                    uint32_t orig_s = xb_orig_s[s];
                    if (xb_fwd[orig_s]) continue;
                    uint32_t orig_o = xb_orig_o[s];
                    /* Backward BFS from b2 stopping at b1: proves b1 dominates b2 AND finds all
                     * intermediate blocks on any path from b1 to b2! */
                    memset(vis, 0, (nb5d + 1) * sizeof *vis);
                    uint32_t bh = 0, bt = 0;
                    vis[b2] = true; bq[bt++] = b2;
                    bool dom_ok = true;
                    while (bh < bt && dom_ok) {
                        uint32_t cur_b = bq[bh++];
                        if (cur_b == 0 && b1 != 0) { dom_ok = false; break; }
                        for (uint32_t pi = poff[cur_b]; pi < poff[cur_b + 1]; pi++) {
                            uint32_t pb = plist[pi];
                            if (pb == b1) continue;
                            if (!vis[pb]) {
                                vis[pb] = true;
                                bq[bt++] = pb;
                            }
                        }
                    }
                    if (!dom_ok) continue;
                    /* Check `orig_s` is not written or passed to any call after i1 in b1, before i2 in b2, or in any vis[mb]. */
                    bool clobbered = false;
                    #define XB_CHECK_CLOBBER(INP) do { \
                        const LirInst *_in = (INP); \
                        if ((_in->op == LI_STORE || _in->op == LI_MEMCPY || _in->op == LI_MEMZERO) && \
                            _in->a && _in->a <= nv5d && va_s[_in->a] == orig_s) clobbered = true; \
                        else if (_in->op == LI_CALL || _in->op == LI_CALL_INDIRECT) { \
                            for (uint32_t _k = 0; _k < _in->nargs; _k++) { \
                                LirVReg _av = f->call_args.items[_in->first_arg + _k]; \
                                if (_av && _av <= nv5d && va_s[_av] == orig_s) { clobbered = true; break; } \
                            } \
                        } \
                    } while (0)
                    const LirBlock *bb1 = &f->blocks.items[b1];
                    for (uint32_t ii = i1 + 1; ii < bb1->insts.len && !clobbered; ii++)
                        XB_CHECK_CLOBBER(&bb1->insts.items[ii]);
                    const LirBlock *bb2 = &f->blocks.items[b2];
                    for (uint32_t ii = 0; ii < i2 && !clobbered; ii++)
                        XB_CHECK_CLOBBER(&bb2->insts.items[ii]);
                    for (uint32_t qi = 1; qi < bt && !clobbered; qi++) {
                        const LirBlock *mbb = &f->blocks.items[bq[qi]];
                        for (uint32_t ii = 0; ii < mbb->insts.len && !clobbered; ii++)
                            XB_CHECK_CLOBBER(&mbb->insts.items[ii]);
                    }
                    #undef XB_CHECK_CLOBBER
                    if (clobbered) continue;
                    /* Rewrite mc2 in b2 to read directly from `orig_s + orig_o`, tombstone mc1 in b1! */
                    LirBlock *dst_bb = &f->blocks.items[b2];
                    Vec(LirInst) out = { 0 };
                    for (uint32_t ii = 0; ii < dst_bb->insts.len; ii++) {
                        if (ii == i2) {
                            LirInst mc2 = dst_bb->insts.items[ii];
                            LirVReg vsa = ++f->nvregs;
                            vec_push(arena, &out, ((LirInst){
                                .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vsa,
                                .slot = orig_s, .imm = 0,
                                .file_id = mc2.file_id, .line = mc2.line,
                            }));
                            LirVReg vsrc = vsa;
                            if (orig_o > 0) {
                                LirVReg vc = ++f->nvregs;
                                LirVReg vp = ++f->nvregs;
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_CONST, .ty = LT_I64, .dst = vc,
                                    .imm = orig_o, .file_id = mc2.file_id, .line = mc2.line,
                                }));
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_ADD, .ty = LT_PTR, .dst = vp,
                                    .a = vsa, .b = vc, .file_id = mc2.file_id, .line = mc2.line,
                                }));
                                vsrc = vp;
                            }
                            mc2.b = vsrc;
                            vec_push(arena, &out, mc2);
                        } else {
                            vec_push(arena, &out, dst_bb->insts.items[ii]);
                        }
                    }
                    /* Update shifted `xb_r_ii` for any other candidate reading in `b2` after `i2`! */
                    uint32_t shift = (orig_o > 0) ? 3u : 1u;
                    for (uint32_t os = s + 1; os < ns5d; os++) {
                        if (!xb_bad[os] && xb_r_cnt[os] == 1 && xb_r_bb[os] == b2 && xb_r_ii[os] > i2)
                            xb_r_ii[os] += shift;
                        if (!xb_bad[os] && xb_w_cnt[os] == 1 && xb_w_bb[os] == b2 && xb_w_ii[os] > i2)
                            xb_w_ii[os] += shift;
                    }
                    dst_bb->insts.items = out.items;
                    dst_bb->insts.len = out.len;
                    dst_bb->insts.cap = out.cap;
                    f->blocks.items[b1].insts.items[i1].op = 255;
                    xb_fwd[s] = true;
                }
                /* Compact tombstoned `mc1` instructions. */
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    LirBlock *bb = &f->blocks.items[bi];
                    uint32_t out_n = 0;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        if (bb->insts.items[ii].op != 255)
                            bb->insts.items[out_n++] = bb->insts.items[ii];
                    }
                    bb->insts.len = out_n;
                }
            }
        }

        /* Step 4: Scalar-Constructed Dead-Temp `LI_MEMCPY` Store-Forwarding.
         * When a local non-escaping slot `st` is constructed solely by 1..6 scalar `LI_STORE`s in
         * block B1 and its ONLY read in the function is `memcpy(dst, st + 0, N)` in dominated
         * block B2 (e.g. `list.push(Value.Int(v))`), forward the scalar stores directly into `dst`
         * and eliminate the stack temp + overlapping-width NEON store-to-load forwarding stall! */
        {
            if (f->nvregs > nv5d) {
                uint32_t new_nv = f->nvregs;
                va_s = arena_alloc(arena, (new_nv + 1) * sizeof *va_s);
                va_o = arena_alloc(arena, (new_nv + 1) * sizeof *va_o);
                c5d_is = arena_alloc(arena, (new_nv + 1) * sizeof *c5d_is);
                c5d_v = arena_alloc(arena, (new_nv + 1) * sizeof *c5d_v);
                nv5d = new_nv;
            }
            uint8_t *v_dcnt = arena_alloc(arena, (nv5d + 1) * sizeof *v_dcnt);
            for (uint32_t v = 0; v <= nv5d; v++) {
                va_s[v] = UINT32_MAX; va_o[v] = 0; c5d_is[v] = false; c5d_v[v] = 0; v_dcnt[v] = 0;
            }
            uint32_t *sc_w_bb = arena_alloc(arena, (ns5d + 1) * sizeof *sc_w_bb);
            uint32_t *sc_r_bb = arena_alloc(arena, (ns5d + 1) * sizeof *sc_r_bb);
            uint32_t *sc_r_ii = arena_alloc(arena, (ns5d + 1) * sizeof *sc_r_ii);
            uint8_t *sc_nst = arena_alloc(arena, (ns5d + 1) * sizeof *sc_nst);
            uint8_t *sc_r_cnt = arena_alloc(arena, (ns5d + 1) * sizeof *sc_r_cnt);
            bool *sc_bad = arena_alloc(arena, (ns5d + 1) * sizeof *sc_bad);
            uint32_t *sc_st_ii = arena_alloc(arena, (size_t)(ns5d + 1) * 6u * sizeof *sc_st_ii);
            uint32_t *sc_st_off = arena_alloc(arena, (size_t)(ns5d + 1) * 6u * sizeof *sc_st_off);
            for (uint32_t s = 0; s <= ns5d; s++) {
                sc_w_bb[s] = UINT32_MAX; sc_r_bb[s] = UINT32_MAX; sc_r_ii[s] = 0;
                sc_nst[s] = 0; sc_r_cnt[s] = 0;
                sc_bad[s] = (s < first_temp_slot || !s_no_esc[s]);
            }
            for (uint32_t bi = 0; bi < nb5d; bi++) {
                if (!r5d[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->dst && in->dst <= nv5d && v_dcnt[in->dst] < 2) v_dcnt[in->dst]++;
                    if (in->op == LI_CONST && in->dst && in->dst <= nv5d) {
                        c5d_is[in->dst] = true; c5d_v[in->dst] = in->imm;
                    } else if (in->op == LI_SLOT_ADDR && in->dst && in->dst <= nv5d && in->slot < ns5d) {
                        va_s[in->dst] = in->slot; va_o[in->dst] = (uint32_t)in->imm;
                    } else if (in->op == LI_ADD && in->dst && in->dst <= nv5d &&
                               in->a && in->a <= nv5d && va_s[in->a] != UINT32_MAX &&
                               in->b && in->b <= nv5d && c5d_is[in->b]) {
                        va_s[in->dst] = va_s[in->a];
                        va_o[in->dst] = va_o[in->a] + (uint32_t)c5d_v[in->b];
                    }
                }
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE) {
                        uint32_t ds = (in->a && in->a <= nv5d) ? va_s[in->a] : UINT32_MAX;
                        if (ds < ns5d) {
                            if (in->ty != LT_V128 &&
                                (sc_w_bb[ds] == UINT32_MAX || sc_w_bb[ds] == bi) &&
                                sc_nst[ds] < 6) {
                                sc_w_bb[ds] = bi;
                                uint32_t k = sc_nst[ds]++;
                                sc_st_ii[(size_t)ds * 6u + k] = ii;
                                sc_st_off[(size_t)ds * 6u + k] = va_o[in->a];
                            } else {
                                sc_bad[ds] = true;
                            }
                        }
                        if (in->b && in->b <= nv5d && va_s[in->b] < ns5d) sc_bad[va_s[in->b]] = true;
                    } else if (in->op == LI_MEMCPY) {
                        uint32_t ds = (in->a && in->a <= nv5d) ? va_s[in->a] : UINT32_MAX;
                        uint32_t ss = (in->b && in->b <= nv5d) ? va_s[in->b] : UINT32_MAX;
                        if (ds < ns5d) sc_bad[ds] = true;
                        if (ss < ns5d) {
                            if (sc_r_cnt[ss] == 0 && va_o[in->b] == 0 && in->imm > 0) {
                                sc_r_bb[ss] = bi; sc_r_ii[ss] = ii; sc_r_cnt[ss] = 1;
                            } else {
                                sc_bad[ss] = true;
                            }
                        }
                    } else if (in->op == LI_LOAD || in->op == LI_MEMZERO) {
                        if (in->a && in->a <= nv5d && va_s[in->a] < ns5d) sc_bad[va_s[in->a]] = true;
                    }
                }
            }
            bool any_sc = false;
            for (uint32_t s = first_temp_slot; s < ns5d; s++) {
                if (!sc_bad[s] && sc_nst[s] >= 1 && sc_r_cnt[s] == 1) { any_sc = true; break; }
            }
            if (any_sc) {
                uint32_t *pcnt = arena_alloc(arena, (nb5d + 1) * sizeof *pcnt);
                memset(pcnt, 0, (nb5d + 1) * sizeof *pcnt);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) pcnt[t->target]++;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) pcnt[t->target]++;
                        if (t->other < nb5d) pcnt[t->other]++;
                    }
                }
                uint32_t *poff = arena_alloc(arena, (nb5d + 2) * sizeof *poff);
                poff[0] = 0;
                for (uint32_t bi = 0; bi < nb5d; bi++) poff[bi + 1] = poff[bi] + pcnt[bi];
                uint32_t *plist = arena_alloc(arena, (poff[nb5d] + 1) * sizeof *plist);
                uint32_t *pcur = arena_alloc(arena, (nb5d + 1) * sizeof *pcur);
                memcpy(pcur, poff, (nb5d + 1) * sizeof *pcur);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) plist[pcur[t->target]++] = bi;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) plist[pcur[t->target]++] = bi;
                        if (t->other < nb5d) plist[pcur[t->other]++] = bi;
                    }
                }
                bool *vis = arena_alloc(arena, (nb5d + 1) * sizeof *vis);
                uint32_t *bq = arena_alloc(arena, (nb5d + 1) * sizeof *bq);
                for (uint32_t s = first_temp_slot; s < ns5d; s++) {
                    if (sc_bad[s] || sc_nst[s] == 0 || sc_r_cnt[s] != 1) continue;
                    uint32_t b1 = sc_w_bb[s], b2 = sc_r_bb[s], i2 = sc_r_ii[s];
                    if (i2 >= f->blocks.items[b2].insts.len ||
                        f->blocks.items[b2].insts.items[i2].op != LI_MEMCPY)
                        continue;
                    uint64_t mc_len = f->blocks.items[b2].insts.items[i2].imm;
                    bool ok = true;
                    for (uint32_t k = 0; k < sc_nst[s]; k++) {
                        uint32_t si = sc_st_ii[(size_t)s * 6u + k];
                        uint32_t so = sc_st_off[(size_t)s * 6u + k];
                        if (si >= f->blocks.items[b1].insts.len ||
                            f->blocks.items[b1].insts.items[si].op != LI_STORE) { ok = false; break; }
                        if (b1 == b2 && si >= i2) { ok = false; break; }
                        const LirInst *stin = &f->blocks.items[b1].insts.items[si];
                        if ((uint64_t)so + lir_type_size(stin->ty) > mc_len) { ok = false; break; }
                        if (!stin->b || stin->b > nv5d) { ok = false; break; }
                        if (!c5d_is[stin->b] && v_dcnt[stin->b] != 1) { ok = false; break; }
                    }
                    if (!ok) continue;
                    if (b1 != b2) {
                        /* Prove b1 dominates b2 via backward BFS from b2 stopping at b1. */
                        memset(vis, 0, (nb5d + 1) * sizeof *vis);
                        uint32_t bh = 0, bt = 0;
                        vis[b2] = true; bq[bt++] = b2;
                        while (bh < bt && ok) {
                            uint32_t cur_b = bq[bh++];
                            if (cur_b == 0 && b1 != 0) { ok = false; break; }
                            for (uint32_t pi = poff[cur_b]; pi < poff[cur_b + 1]; pi++) {
                                uint32_t pb = plist[pi];
                                if (pb == b1) continue;
                                if (!vis[pb]) { vis[pb] = true; bq[bt++] = pb; }
                            }
                        }
                        if (!ok) continue;
                    }
                    /* Replace `memcpy(dst, s, len)` in b2 with scalar stores directly to `dst + off_k`! */
                    LirInst st_copy[6];
                    uint32_t st_offs[6];
                    uint32_t nst = sc_nst[s];
                    for (uint32_t k = 0; k < nst; k++) {
                        uint32_t si = sc_st_ii[(size_t)s * 6u + k];
                        st_copy[k] = f->blocks.items[b1].insts.items[si];
                        st_offs[k] = sc_st_off[(size_t)s * 6u + k];
                        f->blocks.items[b1].insts.items[si].op = 255;
                    }
                    LirBlock *dst_bb = &f->blocks.items[b2];
                    Vec(LirInst) out = { 0 };
                    uint32_t added = 0;
                    for (uint32_t ii = 0; ii < dst_bb->insts.len; ii++) {
                        if (ii == i2) {
                            LirInst mc = dst_bb->insts.items[ii];
                            uint32_t before = out.len;
                            for (uint32_t k = 0; k < nst; k++) {
                                LirVReg vval = st_copy[k].b;
                                if (c5d_is[vval]) {
                                    LirVReg nc = ++f->nvregs;
                                    vec_push(arena, &out, ((LirInst){
                                        .op = LI_CONST, .ty = st_copy[k].ty, .dst = nc,
                                        .imm = c5d_v[vval], .file_id = mc.file_id, .line = mc.line,
                                    }));
                                    vval = nc;
                                }
                                LirVReg vaddr = mc.a;
                                if (st_offs[k] > 0) {
                                    LirVReg vc = ++f->nvregs;
                                    LirVReg vp = ++f->nvregs;
                                    vec_push(arena, &out, ((LirInst){
                                        .op = LI_CONST, .ty = LT_I64, .dst = vc,
                                        .imm = st_offs[k], .file_id = mc.file_id, .line = mc.line,
                                    }));
                                    vec_push(arena, &out, ((LirInst){
                                        .op = LI_ADD, .ty = LT_PTR, .dst = vp,
                                        .a = mc.a, .b = vc, .file_id = mc.file_id, .line = mc.line,
                                    }));
                                    vaddr = vp;
                                }
                                vec_push(arena, &out, ((LirInst){
                                    .op = LI_STORE, .ty = st_copy[k].ty,
                                    .a = vaddr, .b = vval,
                                    .file_id = mc.file_id, .line = mc.line,
                                }));
                            }
                            added = out.len - before - 1u;
                        } else {
                            vec_push(arena, &out, dst_bb->insts.items[ii]);
                        }
                    }
                    if (added > 0) {
                        for (uint32_t os = s + 1; os < ns5d; os++) {
                            if (!sc_bad[os] && sc_r_cnt[os] == 1 && sc_r_bb[os] == b2 && sc_r_ii[os] > i2)
                                sc_r_ii[os] += added;
                            if (!sc_bad[os] && sc_w_bb[os] == b2) {
                                for (uint32_t k = 0; k < sc_nst[os]; k++) {
                                    if (sc_st_ii[(size_t)os * 6u + k] > i2)
                                        sc_st_ii[(size_t)os * 6u + k] += added;
                                }
                            }
                        }
                    }
                    dst_bb->insts.items = out.items;
                    dst_bb->insts.len = out.len;
                    dst_bb->insts.cap = out.cap;
                }
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    LirBlock *bb = &f->blocks.items[bi];
                    uint32_t out_n = 0;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        if (bb->insts.items[ii].op != 255)
                            bb->insts.items[out_n++] = bb->insts.items[ii];
                    }
                    bb->insts.len = out_n;
                }
            }
        }
        /* Step 5: Loop-Carried Adjacent-Index Store-to-Load Forwarding.
         * In a 1-block self-loop `B` with unique preheader `P` where induction slot `j` starts
         * at 0 in `P` and increments by 1 (`j1 = j + 1; j = j1`) in `B`, if a non-escaping local
         * stack array `S` has its ONLY store in `B` at `S[j + 1] = v_new` (and no calls/unknown
         * stores in `B`), forward `S[j]` across iterations via a scalar carry slot initialized to
         * `S[0]` in `P` and updated to `v_new` after `S[j + 1] = v_new`. Eliminates the 5-cycle
         * store-to-load forwarding critical path in 1D-row DP loops (levenshtein, smith-waterman). */
        {
            uint32_t nv5e = f->nvregs;
            uint32_t *pred_cnt = arena_alloc(arena, (nb5d + 1) * sizeof *pred_cnt);
            uint32_t *sole_pre = arena_alloc(arena, (nb5d + 1) * sizeof *sole_pre);
            memset(pred_cnt, 0, (nb5d + 1) * sizeof *pred_cnt);
            for (uint32_t bi = 0; bi < nb5d; bi++) sole_pre[bi] = UINT32_MAX;
            for (uint32_t bi = 0; bi < nb5d; bi++) {
                if (!r5d[bi]) continue;
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb5d) {
                    if (t->target != bi) { pred_cnt[t->target]++; sole_pre[t->target] = bi; }
                } else if (t->kind == LTERM_BR) {
                    if (t->target < nb5d && t->target != bi) { pred_cnt[t->target]++; sole_pre[t->target] = bi; }
                    if (t->other < nb5d && t->other != bi) { pred_cnt[t->other]++; sole_pre[t->other] = bi; }
                }
            }
            bool *c5e_is = arena_alloc(arena, (nv5e + 1) * sizeof *c5e_is);
            uint64_t *c5e_v = arena_alloc(arena, (nv5e + 1) * sizeof *c5e_v);
            uint32_t *v_sa = arena_alloc(arena, (nv5e + 1) * sizeof *v_sa);
            uint32_t *v_ld_s = arena_alloc(arena, (nv5e + 1) * sizeof *v_ld_s);
            uint32_t *v_inc_of = arena_alloc(arena, (nv5e + 1) * sizeof *v_inc_of);
            uint32_t *v_mul_base = arena_alloc(arena, (nv5e + 1) * sizeof *v_mul_base);
            uint64_t *v_mul_stride = arena_alloc(arena, (nv5e + 1) * sizeof *v_mul_stride);
            uint32_t *v_arr_s = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_s);
            uint32_t *v_arr_idx = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_idx);
            uint64_t *v_arr_stride = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_stride);

            for (uint32_t bi = 0; bi < nb5d; bi++) {
                if (!r5d[bi] || pred_cnt[bi] != 1 || sole_pre[bi] == UINT32_MAX) continue;
                LirBlock *bb = &f->blocks.items[bi];
                if (bb->term.kind != LTERM_BR || (bb->term.target != bi && bb->term.other != bi)) continue;
                uint32_t pre_bi = sole_pre[bi];
                if (pre_bi == bi || !r5d[pre_bi]) continue;

                /* Quick reject: no calls / memcpy / memzero in the self-loop. */
                bool has_bad = false;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    uint8_t op = bb->insts.items[ii].op;
                    if (op == LI_CALL || op == LI_CALL_INDIRECT || op == LI_MEMCPY || op == LI_MEMZERO) {
                        has_bad = true; break;
                    }
                }
                if (has_bad) continue;

                if (f->nvregs > nv5e) {
                    nv5e = f->nvregs;
                    c5e_is = arena_alloc(arena, (nv5e + 1) * sizeof *c5e_is);
                    c5e_v = arena_alloc(arena, (nv5e + 1) * sizeof *c5e_v);
                    v_sa = arena_alloc(arena, (nv5e + 1) * sizeof *v_sa);
                    v_ld_s = arena_alloc(arena, (nv5e + 1) * sizeof *v_ld_s);
                    v_inc_of = arena_alloc(arena, (nv5e + 1) * sizeof *v_inc_of);
                    v_mul_base = arena_alloc(arena, (nv5e + 1) * sizeof *v_mul_base);
                    v_mul_stride = arena_alloc(arena, (nv5e + 1) * sizeof *v_mul_stride);
                    v_arr_s = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_s);
                    v_arr_idx = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_idx);
                    v_arr_stride = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_stride);
                }
                for (uint32_t v = 0; v <= nv5e; v++) {
                    c5e_is[v] = false; c5e_v[v] = 0;
                    v_sa[v] = UINT32_MAX; v_ld_s[v] = UINT32_MAX;
                    v_inc_of[v] = 0; v_mul_base[v] = 0; v_mul_stride[v] = 0;
                    v_arr_s[v] = UINT32_MAX; v_arr_idx[v] = 0; v_arr_stride[v] = 0;
                }

                /* Track expressions inside `bb`. */
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (!in->dst || in->dst > nv5e) continue;
                    if (in->op == LI_CONST) {
                        c5e_is[in->dst] = true; c5e_v[in->dst] = in->imm;
                    } else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < ns5d) {
                        v_sa[in->dst] = in->slot;
                    } else if (in->op == LI_LOAD && in->ty == LT_I64 &&
                               in->a && in->a <= nv5e && v_sa[in->a] != UINT32_MAX) {
                        v_ld_s[in->dst] = v_sa[in->a];
                    } else if ((in->op == LI_ADD || in->op == LI_ADD_OVF) && in->ty == LT_I64) {
                        if (in->a && in->a <= nv5e && in->b && in->b <= nv5e) {
                            if (c5e_is[in->b] && c5e_v[in->b] == 1) v_inc_of[in->dst] = in->a;
                            else if (c5e_is[in->a] && c5e_v[in->a] == 1) v_inc_of[in->dst] = in->b;
                        }
                    } else if (in->op == LI_MUL && in->ty == LT_I64) {
                        if (in->a && in->a <= nv5e && in->b && in->b <= nv5e) {
                            if (c5e_is[in->b] && c5e_v[in->b] > 0) {
                                v_mul_base[in->dst] = in->a; v_mul_stride[in->dst] = c5e_v[in->b];
                            } else if (c5e_is[in->a] && c5e_v[in->a] > 0) {
                                v_mul_base[in->dst] = in->b; v_mul_stride[in->dst] = c5e_v[in->a];
                            }
                        }
                    } else if (in->op == LI_SHL && in->ty == LT_I64 &&
                               in->a && in->a <= nv5e && in->b && in->b <= nv5e &&
                               c5e_is[in->b] && c5e_v[in->b] <= 4) {
                        v_mul_base[in->dst] = in->a; v_mul_stride[in->dst] = 1ULL << c5e_v[in->b];
                    } else if (in->op == LI_ADD && in->ty == LT_PTR &&
                               in->a && in->a <= nv5e && in->b && in->b <= nv5e) {
                        if (v_sa[in->a] != UINT32_MAX && v_mul_base[in->b]) {
                            v_arr_s[in->dst] = v_sa[in->a];
                            v_arr_idx[in->dst] = v_mul_base[in->b];
                            v_arr_stride[in->dst] = v_mul_stride[in->b];
                        } else if (v_sa[in->b] != UINT32_MAX && v_mul_base[in->a]) {
                            v_arr_s[in->dst] = v_sa[in->b];
                            v_arr_idx[in->dst] = v_mul_base[in->a];
                            v_arr_stride[in->dst] = v_mul_stride[in->a];
                        } else if (v_sa[in->a] != UINT32_MAX) {
                            v_arr_s[in->dst] = v_sa[in->a];
                            v_arr_idx[in->dst] = in->b;
                            v_arr_stride[in->dst] = 1;
                        }
                    }
                }

                /* Find candidate array store `S[j + 1] = v_new` where `S` is a non-escaping
                 * local array and `j` is an induction slot incremented by 1 in `bb`. */
                uint32_t cand_st_ii = UINT32_MAX;
                uint32_t cand_arr_s = UINT32_MAX;
                uint32_t cand_j_slot = UINT32_MAX;
                LirVReg cand_vj = 0, cand_vj1 = 0;
                uint8_t cand_ty = 0;
                bool stores_clean = true;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op != LI_STORE) continue;
                    if (!in->a || in->a > nv5e) { stores_clean = false; break; }
                    if (v_sa[in->a] != UINT32_MAX) continue; /* scalar slot store */
                    if (v_arr_s[in->a] != UINT32_MAX && v_arr_s[in->a] >= first_temp_slot &&
                        v_arr_s[in->a] < ns5d && cand_st_ii == UINT32_MAX &&
                        in->ty != LT_V128 &&
                        v_arr_stride[in->a] == lir_type_size(in->ty) &&
                        f->slots.items[v_arr_s[in->a]].size >= lir_type_size(in->ty)) {
                        LirVReg idx_v = v_arr_idx[in->a];
                        if (idx_v && idx_v <= nv5e && v_inc_of[idx_v]) {
                            LirVReg base_j = v_inc_of[idx_v];
                            if (base_j && base_j <= nv5e && v_ld_s[base_j] != UINT32_MAX) {
                                cand_st_ii = ii;
                                cand_arr_s = v_arr_s[in->a];
                                cand_j_slot = v_ld_s[base_j];
                                cand_vj = base_j;
                                cand_vj1 = idx_v;
                                cand_ty = in->ty;
                                continue;
                            }
                        }
                    }
                    stores_clean = false;
                    break;
                }
                if (!stores_clean || cand_st_ii == UINT32_MAX) continue;
                /* Ensure no direct `slot_addr cand_arr_s` store also writes to `cand_arr_s` in `bb`. */
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE && in->a && in->a <= nv5e && v_sa[in->a] == cand_arr_s) {
                        stores_clean = false; break;
                    }
                }
                if (!stores_clean) continue;

                /* Verify `cand_j_slot` is stored ONLY once in `bb` with `cand_vj1` (after `cand_vj`). */
                uint32_t j_st_cnt = 0;
                bool j_ok = true;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE && in->a && in->a <= nv5e && v_sa[in->a] == cand_j_slot) {
                        if (in->b == cand_vj1 && ii > 0) j_st_cnt++;
                        else { j_ok = false; break; }
                    }
                }
                if (!j_ok || j_st_cnt != 1) continue;

                /* Verify `cand_j_slot` is initialized to constant 0 in `pre_bi` (or its sole
                 * predecessor when `pre_bi` is a LICM-split preheader that doesn't write `cand_j_slot`). */
                LirBlock *pre_bb = &f->blocks.items[pre_bi];
                bool j_init_zero = false;
                bool j_written_in_pre = false;
                for (uint32_t ii = 0; ii < pre_bb->insts.len; ii++) {
                    const LirInst *in = &pre_bb->insts.items[ii];
                    if (in->op == LI_STORE && in->a && in->a <= nv5e) {
                        bool is_j = false;
                        for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                            const LirInst *kn = &pre_bb->insts.items[k];
                            if (kn->dst == in->a) {
                                is_j = (kn->op == LI_SLOT_ADDR && kn->slot == cand_j_slot && kn->imm == 0);
                                break;
                            }
                        }
                        if (is_j) {
                            j_written_in_pre = true;
                            j_init_zero = false;
                            for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                const LirInst *kn = &pre_bb->insts.items[k];
                                if (kn->dst == in->b) {
                                    j_init_zero = (kn->op == LI_CONST && kn->imm == 0);
                                    break;
                                }
                            }
                        }
                    }
                }
                if (!j_init_zero && !j_written_in_pre && pre_bb->term.kind == LTERM_JMP) {
                    uint32_t pp_cnt = 0, pp_bi = UINT32_MAX;
                    for (uint32_t p2 = 0; p2 < nb5d; p2++) {
                        const LirTerm *t2 = &f->blocks.items[p2].term;
                        if ((t2->kind == LTERM_JMP && t2->target == pre_bi) ||
                            (t2->kind == LTERM_BR && (t2->target == pre_bi || t2->other == pre_bi))) {
                            pp_cnt++; pp_bi = p2;
                        }
                    }
                    if (pp_cnt == 1 && pp_bi != bi) {
                        const LirBlock *pp_bb = &f->blocks.items[pp_bi];
                        for (uint32_t ii = 0; ii < pp_bb->insts.len; ii++) {
                            const LirInst *in = &pp_bb->insts.items[ii];
                            if (in->op == LI_STORE && in->a && in->a <= nv5e) {
                                bool is_j = false;
                                for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                    const LirInst *kn = &pp_bb->insts.items[k];
                                    if (kn->dst == in->a) {
                                        is_j = (kn->op == LI_SLOT_ADDR && kn->slot == cand_j_slot && kn->imm == 0);
                                        break;
                                    }
                                }
                                if (is_j) {
                                    j_init_zero = false;
                                    for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                        const LirInst *kn = &pp_bb->insts.items[k];
                                        if (kn->dst == in->b) {
                                            j_init_zero = (kn->op == LI_CONST && kn->imm == 0);
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!j_init_zero) continue;

                /* Find at least one load `S[j]` before `cand_st_ii`. */
                bool has_prev_ld = false;
                for (uint32_t ii = 0; ii < cand_st_ii; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_LOAD && in->ty == cand_ty &&
                        in->a && in->a <= nv5e &&
                        v_arr_s[in->a] == cand_arr_s &&
                        v_arr_idx[in->a] == cand_vj &&
                        v_arr_stride[in->a] == lir_type_size(cand_ty)) {
                        has_prev_ld = true;
                        break;
                    }
                }
                if (!has_prev_ld) continue;

                /* Allocate scalar carry slot & initialize it to `S[0]` in `pre_bi`! */
                uint32_t esz = (uint32_t)lir_type_size(cand_ty);
                LirSlotId carry_slot = f->slots.len;
                vec_push(arena, &f->slots, ((LirSlot){ .size = esz, .align = esz }));

                /* Insert `carry_slot = S[0]` in `pre_bi` before any trailing fused LI_ICMP. */
                uint32_t ins_at = pre_bb->insts.len;
                if (ins_at > 0 && pre_bb->term.kind == LTERM_BR &&
                    pre_bb->insts.items[ins_at - 1].op == LI_ICMP &&
                    pre_bb->insts.items[ins_at - 1].dst == pre_bb->term.val) {
                    ins_at--;
                }
                Vec(LirInst) pout = { 0 };
                for (uint32_t ii = 0; ii < pre_bb->insts.len; ii++) {
                    if (ii == ins_at) {
                        LirVReg p0 = ++f->nvregs;
                        LirVReg v0 = ++f->nvregs;
                        LirVReg pc = ++f->nvregs;
                        vec_push(arena, &pout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p0, .slot = cand_arr_s, .imm = 0 }));
                        vec_push(arena, &pout, ((LirInst){ .op = LI_LOAD, .ty = cand_ty, .dst = v0, .a = p0 }));
                        vec_push(arena, &pout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                        vec_push(arena, &pout, ((LirInst){ .op = LI_STORE, .ty = cand_ty, .a = pc, .b = v0 }));
                    }
                    vec_push(arena, &pout, pre_bb->insts.items[ii]);
                }
                if (ins_at == pre_bb->insts.len) {
                    LirVReg p0 = ++f->nvregs;
                    LirVReg v0 = ++f->nvregs;
                    LirVReg pc = ++f->nvregs;
                    vec_push(arena, &pout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p0, .slot = cand_arr_s, .imm = 0 }));
                    vec_push(arena, &pout, ((LirInst){ .op = LI_LOAD, .ty = cand_ty, .dst = v0, .a = p0 }));
                    vec_push(arena, &pout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                    vec_push(arena, &pout, ((LirInst){ .op = LI_STORE, .ty = cand_ty, .a = pc, .b = v0 }));
                }
                pre_bb->insts.items = pout.items;
                pre_bb->insts.len = pout.len;
                pre_bb->insts.cap = pout.cap;

                /* Rewrite `S[j]` loads to `load carry_slot`, drop redundant `check_bounds(j, B)`
                 * when dominated by `check_bounds(j + 1, B)`, and update `carry_slot = v_new`
                 * right after `S[j + 1] = v_new`. */
                LirVReg j1_bnd = 0;
                Vec(LirInst) bout = { 0 };
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.op == LI_CHECK_BOUNDS && in.a == cand_vj1) {
                        j1_bnd = in.b;
                    } else if (in.op == LI_CHECK_BOUNDS && in.a == cand_vj && j1_bnd && in.b == j1_bnd) {
                        /* `j + 1 < B` already checked earlier in this block (and `j + 1` didn't wrap). */
                        continue;
                    }
                    if (ii < cand_st_ii && in.op == LI_LOAD && in.ty == cand_ty &&
                        in.a && in.a <= nv5e &&
                        v_arr_s[in.a] == cand_arr_s &&
                        v_arr_idx[in.a] == cand_vj &&
                        v_arr_stride[in.a] == lir_type_size(cand_ty)) {
                        LirVReg pc = ++f->nvregs;
                        vec_push(arena, &bout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                        in.a = pc;
                        vec_push(arena, &bout, in);
                        continue;
                    }
                    vec_push(arena, &bout, in);
                    if (ii == cand_st_ii) {
                        LirVReg pc = ++f->nvregs;
                        vec_push(arena, &bout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                        vec_push(arena, &bout, ((LirInst){ .op = LI_STORE, .ty = cand_ty, .a = pc, .b = in.b }));
                    }
                }
                bb->insts.items = bout.items;
                bb->insts.len = bout.len;
                bb->insts.cap = bout.cap;
            }

            /* Step 5b: Multi-block natural-loop variant of Loop-Carried Adjacent-Index
             * Store-to-Load Forwarding (e.g. `lcs` diamond loop `H -> {T, E} -> L -> H`
             * where unique latch `L` unconditionally stores `S[j + 1] = v_new` and `j = j + 1`,
             * and an arm `E` loads `S[j]`). */
            {
                uint32_t *all_pcnt = arena_alloc(arena, (nb5d + 1) * sizeof *all_pcnt);
                memset(all_pcnt, 0, (nb5d + 1) * sizeof *all_pcnt);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) all_pcnt[t->target]++;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) all_pcnt[t->target]++;
                        if (t->other < nb5d) all_pcnt[t->other]++;
                    }
                }
                uint32_t *poff5 = arena_alloc(arena, (nb5d + 2) * sizeof *poff5);
                poff5[0] = 0;
                for (uint32_t bi = 0; bi < nb5d; bi++) poff5[bi + 1] = poff5[bi] + all_pcnt[bi];
                uint32_t *plist5 = arena_alloc(arena, (poff5[nb5d] + 1) * sizeof *plist5);
                uint32_t *pcur5 = arena_alloc(arena, (nb5d + 1) * sizeof *pcur5);
                memcpy(pcur5, poff5, (nb5d + 1) * sizeof *pcur5);
                for (uint32_t bi = 0; bi < nb5d; bi++) {
                    if (!r5d[bi]) continue;
                    const LirTerm *t = &f->blocks.items[bi].term;
                    if (t->kind == LTERM_JMP && t->target < nb5d) plist5[pcur5[t->target]++] = bi;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb5d) plist5[pcur5[t->target]++] = bi;
                        if (t->other < nb5d) plist5[pcur5[t->other]++] = bi;
                    }
                }
                bool *in_lp = arena_alloc(arena, (nb5d + 1) * sizeof *in_lp);
                uint32_t *lq5 = arena_alloc(arena, (nb5d + 1) * sizeof *lq5);
                for (uint32_t h = 0; h < nb5d; h++) {
                    if (!r5d[h] || all_pcnt[h] != 2) continue;
                    uint32_t p0 = plist5[poff5[h]], p1 = plist5[poff5[h] + 1];
                    if (p0 == h || p1 == h || p0 == p1) continue;
                    /* Try both orderings of (pre_bi, latch_bi). */
                    for (int ord = 0; ord < 2; ord++) {
                        uint32_t pre_bi = (ord == 0) ? p0 : p1;
                        uint32_t latch_bi = (ord == 0) ? p1 : p0;
                        /* Collect natural loop body by backward BFS from latch_bi stopping at h. */
                        memset(in_lp, 0, (nb5d + 1) * sizeof *in_lp);
                        in_lp[h] = true;
                        uint32_t lh = 0, lt = 0, lp_cnt = 1;
                        in_lp[latch_bi] = true; lq5[lt++] = latch_bi; lp_cnt++;
                        bool lp_ok = true;
                        while (lh < lt && lp_ok) {
                            uint32_t cb = lq5[lh++];
                            if (cb == 0 && h != 0) { lp_ok = false; break; }
                            for (uint32_t pi = poff5[cb]; pi < poff5[cb + 1]; pi++) {
                                uint32_t pb = plist5[pi];
                                if (pb == h) continue;
                                if (pb == pre_bi) { lp_ok = false; break; }
                                if (!in_lp[pb]) {
                                    in_lp[pb] = true;
                                    if (++lp_cnt > 8) { lp_ok = false; break; }
                                    lq5[lt++] = pb;
                                }
                            }
                        }
                        if (!lp_ok || lp_cnt < 2 || in_lp[pre_bi]) continue;
                        /* Verify no calls/memcpy/memzero in loop. */
                        for (uint32_t bi = 0; bi < nb5d && lp_ok; bi++) {
                            if (!in_lp[bi]) continue;
                            const LirBlock *bb = &f->blocks.items[bi];
                            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                uint8_t op = bb->insts.items[ii].op;
                                if (op == LI_CALL || op == LI_CALL_INDIRECT || op == LI_MEMCPY || op == LI_MEMZERO) {
                                    lp_ok = false; break;
                                }
                            }
                        }
                        if (!lp_ok) continue;
                        if (f->nvregs > nv5e) {
                            nv5e = f->nvregs;
                            c5e_is = arena_alloc(arena, (nv5e + 1) * sizeof *c5e_is);
                            c5e_v = arena_alloc(arena, (nv5e + 1) * sizeof *c5e_v);
                            v_sa = arena_alloc(arena, (nv5e + 1) * sizeof *v_sa);
                            v_ld_s = arena_alloc(arena, (nv5e + 1) * sizeof *v_ld_s);
                            v_inc_of = arena_alloc(arena, (nv5e + 1) * sizeof *v_inc_of);
                            v_mul_base = arena_alloc(arena, (nv5e + 1) * sizeof *v_mul_base);
                            v_mul_stride = arena_alloc(arena, (nv5e + 1) * sizeof *v_mul_stride);
                            v_arr_s = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_s);
                            v_arr_idx = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_idx);
                            v_arr_stride = arena_alloc(arena, (nv5e + 1) * sizeof *v_arr_stride);
                        }
                        for (uint32_t v = 0; v <= nv5e; v++) {
                            c5e_is[v] = false; c5e_v[v] = 0;
                            v_sa[v] = UINT32_MAX; v_ld_s[v] = UINT32_MAX;
                            v_inc_of[v] = 0; v_mul_base[v] = 0; v_mul_stride[v] = 0;
                            v_arr_s[v] = UINT32_MAX; v_arr_idx[v] = 0; v_arr_stride[v] = 0;
                        }
                        /* Scan expressions in all loop blocks (header first, then others). */
                        for (uint32_t pass = 0; pass < 2; pass++) {
                            for (uint32_t bi = 0; bi < nb5d; bi++) {
                                if (!in_lp[bi]) continue;
                                if ((pass == 0) != (bi == h)) continue;
                                const LirBlock *bb = &f->blocks.items[bi];
                                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                    const LirInst *in = &bb->insts.items[ii];
                                    if (!in->dst || in->dst > nv5e) continue;
                                    if (in->op == LI_CONST) {
                                        c5e_is[in->dst] = true; c5e_v[in->dst] = in->imm;
                                    } else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < ns5d) {
                                        v_sa[in->dst] = in->slot;
                                    } else if (in->op == LI_LOAD && in->ty == LT_I64 &&
                                               in->a && in->a <= nv5e && v_sa[in->a] != UINT32_MAX) {
                                        v_ld_s[in->dst] = v_sa[in->a];
                                    } else if ((in->op == LI_ADD || in->op == LI_ADD_OVF) && in->ty == LT_I64) {
                                        if (in->a && in->a <= nv5e && in->b && in->b <= nv5e) {
                                            if (c5e_is[in->b] && c5e_v[in->b] == 1) v_inc_of[in->dst] = in->a;
                                            else if (c5e_is[in->a] && c5e_v[in->a] == 1) v_inc_of[in->dst] = in->b;
                                        }
                                    } else if (in->op == LI_MUL && in->ty == LT_I64) {
                                        if (in->a && in->a <= nv5e && in->b && in->b <= nv5e) {
                                            if (c5e_is[in->b] && c5e_v[in->b] > 0) {
                                                v_mul_base[in->dst] = in->a; v_mul_stride[in->dst] = c5e_v[in->b];
                                            } else if (c5e_is[in->a] && c5e_v[in->a] > 0) {
                                                v_mul_base[in->dst] = in->b; v_mul_stride[in->dst] = c5e_v[in->a];
                                            }
                                        }
                                    } else if (in->op == LI_SHL && in->ty == LT_I64 &&
                                               in->a && in->a <= nv5e && in->b && in->b <= nv5e &&
                                               c5e_is[in->b] && c5e_v[in->b] <= 4) {
                                        v_mul_base[in->dst] = in->a; v_mul_stride[in->dst] = 1ULL << c5e_v[in->b];
                                    } else if (in->op == LI_ADD && in->ty == LT_PTR &&
                                               in->a && in->a <= nv5e && in->b && in->b <= nv5e) {
                                        if (v_sa[in->a] != UINT32_MAX && v_mul_base[in->b]) {
                                            v_arr_s[in->dst] = v_sa[in->a];
                                            v_arr_idx[in->dst] = v_mul_base[in->b];
                                            v_arr_stride[in->dst] = v_mul_stride[in->b];
                                        } else if (v_sa[in->b] != UINT32_MAX && v_mul_base[in->a]) {
                                            v_arr_s[in->dst] = v_sa[in->b];
                                            v_arr_idx[in->dst] = v_mul_base[in->a];
                                            v_arr_stride[in->dst] = v_mul_stride[in->a];
                                        }
                                    }
                                }
                            }
                        }
                        /* Check all stores in loop: only scalar slot stores + ONE `S[j + 1]` store in latch_bi! */
                        uint32_t cand_st_ii = UINT32_MAX, cand_arr_s = UINT32_MAX, cand_j_slot = UINT32_MAX;
                        LirVReg cand_vj1 = 0;
                        uint8_t cand_ty = 0;
                        bool st_ok = true;
                        for (uint32_t bi = 0; bi < nb5d && st_ok; bi++) {
                            if (!in_lp[bi]) continue;
                            const LirBlock *bb = &f->blocks.items[bi];
                            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                const LirInst *in = &bb->insts.items[ii];
                                if (in->op != LI_STORE) continue;
                                if (!in->a || in->a > nv5e) { st_ok = false; break; }
                                if (v_sa[in->a] != UINT32_MAX) continue;
                                if (bi == latch_bi && cand_st_ii == UINT32_MAX &&
                                    v_arr_s[in->a] != UINT32_MAX && v_arr_s[in->a] >= first_temp_slot &&
                                    v_arr_s[in->a] < ns5d && in->ty != LT_V128 &&
                                    v_arr_stride[in->a] == lir_type_size(in->ty) &&
                                    f->slots.items[v_arr_s[in->a]].size >= lir_type_size(in->ty)) {
                                    LirVReg idx_v = v_arr_idx[in->a];
                                    if (idx_v && idx_v <= nv5e && v_inc_of[idx_v]) {
                                        LirVReg base_j = v_inc_of[idx_v];
                                        if (base_j && base_j <= nv5e && v_ld_s[base_j] != UINT32_MAX) {
                                            cand_st_ii = ii;
                                            cand_arr_s = v_arr_s[in->a];
                                            cand_j_slot = v_ld_s[base_j];
                                            cand_vj1 = idx_v;
                                            cand_ty = in->ty;
                                            continue;
                                        }
                                    }
                                }
                                st_ok = false; break;
                            }
                        }
                        if (!st_ok || cand_st_ii == UINT32_MAX) continue;
                        /* Verify no direct store to cand_arr_s, and cand_j_slot stored ONLY once (in latch_bi with j+1). */
                        uint32_t j_st_cnt = 0;
                        for (uint32_t bi = 0; bi < nb5d && st_ok; bi++) {
                            if (!in_lp[bi]) continue;
                            const LirBlock *bb = &f->blocks.items[bi];
                            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                const LirInst *in = &bb->insts.items[ii];
                                if (in->op != LI_STORE || !in->a || in->a > nv5e) continue;
                                if (v_sa[in->a] == cand_arr_s) { st_ok = false; break; }
                                if (v_sa[in->a] == cand_j_slot) {
                                    if (bi == latch_bi &&
                                        (in->b == cand_vj1 ||
                                         (in->b && in->b <= nv5e && v_inc_of[in->b] &&
                                          v_ld_s[v_inc_of[in->b]] == cand_j_slot)))
                                        j_st_cnt++;
                                    else { st_ok = false; break; }
                                }
                            }
                        }
                        if (!st_ok || j_st_cnt != 1) continue;
                        /* Verify cand_j_slot initialized to 0 in pre_bi (or its sole pred if split). */
                        LirBlock *pre_bb = &f->blocks.items[pre_bi];
                        bool j_init_zero = false;
                        bool j_wr_pre = false;
                        for (uint32_t ii = 0; ii < pre_bb->insts.len; ii++) {
                            const LirInst *in = &pre_bb->insts.items[ii];
                            if (in->op == LI_STORE && in->a) {
                                bool is_j = false;
                                for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                    const LirInst *kn = &pre_bb->insts.items[k];
                                    if (kn->dst == in->a) {
                                        is_j = (kn->op == LI_SLOT_ADDR && kn->slot == cand_j_slot && kn->imm == 0);
                                        break;
                                    }
                                }
                                if (is_j) {
                                    j_wr_pre = true;
                                    j_init_zero = false;
                                    for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                        const LirInst *kn = &pre_bb->insts.items[k];
                                        if (kn->dst == in->b) {
                                            j_init_zero = (kn->op == LI_CONST && kn->imm == 0);
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (!j_init_zero && !j_wr_pre && pre_bb->term.kind == LTERM_JMP && all_pcnt[pre_bi] == 1) {
                            uint32_t pp_bi = plist5[poff5[pre_bi]];
                            if (!in_lp[pp_bi]) {
                                const LirBlock *pp_bb = &f->blocks.items[pp_bi];
                                for (uint32_t ii = 0; ii < pp_bb->insts.len; ii++) {
                                    const LirInst *in = &pp_bb->insts.items[ii];
                                    if (in->op == LI_STORE && in->a) {
                                        bool is_j = false;
                                        for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                            const LirInst *kn = &pp_bb->insts.items[k];
                                            if (kn->dst == in->a) {
                                                is_j = (kn->op == LI_SLOT_ADDR && kn->slot == cand_j_slot && kn->imm == 0);
                                                break;
                                            }
                                        }
                                        if (is_j) {
                                            j_init_zero = false;
                                            for (int32_t k = (int32_t)ii - 1; k >= 0; k--) {
                                                const LirInst *kn = &pp_bb->insts.items[k];
                                                if (kn->dst == in->b) {
                                                    j_init_zero = (kn->op == LI_CONST && kn->imm == 0);
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (!j_init_zero) continue;
                        /* Find at least one `S[j]` load in `in_lp` (outside latch_bi after cand_st_ii). */
                        bool has_ld = false;
                        for (uint32_t bi = 0; bi < nb5d && !has_ld; bi++) {
                            if (!in_lp[bi]) continue;
                            const LirBlock *bb = &f->blocks.items[bi];
                            uint32_t lim_ii = (bi == latch_bi) ? cand_st_ii : bb->insts.len;
                            for (uint32_t ii = 0; ii < lim_ii; ii++) {
                                const LirInst *in = &bb->insts.items[ii];
                                if (in->op == LI_LOAD && in->ty == cand_ty &&
                                    in->a && in->a <= nv5e &&
                                    v_arr_s[in->a] == cand_arr_s &&
                                    v_arr_stride[in->a] == lir_type_size(cand_ty) &&
                                    v_arr_idx[in->a] && v_arr_idx[in->a] <= nv5e &&
                                    v_ld_s[v_arr_idx[in->a]] == cand_j_slot) {
                                    has_ld = true; break;
                                }
                            }
                        }
                        if (!has_ld) continue;
                        /* Allocate carry_slot, init to S[0] in pre_bi, rewrite S[j] loads, update in latch_bi! */
                        uint32_t esz = (uint32_t)lir_type_size(cand_ty);
                        LirSlotId carry_slot = f->slots.len;
                        vec_push(arena, &f->slots, ((LirSlot){ .size = esz, .align = esz }));
                        uint32_t ins_at = pre_bb->insts.len;
                        if (ins_at > 0 && pre_bb->term.kind == LTERM_BR &&
                            pre_bb->insts.items[ins_at - 1].op == LI_ICMP &&
                            pre_bb->insts.items[ins_at - 1].dst == pre_bb->term.val)
                            ins_at--;
                        Vec(LirInst) pout = { 0 };
                        for (uint32_t ii = 0; ii <= pre_bb->insts.len; ii++) {
                            if (ii == ins_at) {
                                LirVReg p0 = ++f->nvregs, v0 = ++f->nvregs, pc = ++f->nvregs;
                                vec_push(arena, &pout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = p0, .slot = cand_arr_s, .imm = 0 }));
                                vec_push(arena, &pout, ((LirInst){ .op = LI_LOAD, .ty = cand_ty, .dst = v0, .a = p0 }));
                                vec_push(arena, &pout, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                                vec_push(arena, &pout, ((LirInst){ .op = LI_STORE, .ty = cand_ty, .a = pc, .b = v0 }));
                            }
                            if (ii < pre_bb->insts.len) vec_push(arena, &pout, pre_bb->insts.items[ii]);
                        }
                        pre_bb->insts.items = pout.items; pre_bb->insts.len = pout.len; pre_bb->insts.cap = pout.cap;
                        for (uint32_t bi = 0; bi < nb5d; bi++) {
                            if (!in_lp[bi]) continue;
                            LirBlock *bb = &f->blocks.items[bi];
                            uint32_t lim_ii = (bi == latch_bi) ? cand_st_ii : bb->insts.len;
                            Vec(LirInst) bout2 = { 0 };
                            bool ch = false;
                            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                                LirInst in = bb->insts.items[ii];
                                if (ii < lim_ii && in.op == LI_LOAD && in.ty == cand_ty &&
                                    in.a && in.a <= nv5e &&
                                    v_arr_s[in.a] == cand_arr_s &&
                                    v_arr_stride[in.a] == lir_type_size(cand_ty) &&
                                    v_arr_idx[in.a] && v_arr_idx[in.a] <= nv5e &&
                                    v_ld_s[v_arr_idx[in.a]] == cand_j_slot) {
                                    LirVReg pc = ++f->nvregs;
                                    vec_push(arena, &bout2, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                                    in.a = pc;
                                    vec_push(arena, &bout2, in);
                                    ch = true;
                                    continue;
                                }
                                vec_push(arena, &bout2, in);
                                if (bi == latch_bi && ii == cand_st_ii) {
                                    LirVReg pc = ++f->nvregs;
                                    vec_push(arena, &bout2, ((LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pc, .slot = carry_slot, .imm = 0 }));
                                    vec_push(arena, &bout2, ((LirInst){ .op = LI_STORE, .ty = cand_ty, .a = pc, .b = in.b }));
                                    ch = true;
                                }
                            }
                            if (ch) { bb->insts.items = bout2.items; bb->insts.len = bout2.len; bb->insts.cap = bout2.cap; }
                        }
                        break;
                    }
                }
            }
        }
    }

}
