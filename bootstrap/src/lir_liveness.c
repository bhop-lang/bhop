/* Target-independent LIR cold-block, loop-depth, and spill-cost analysis
 * shared by the ARM64 and x86-64 native register allocators. */
#include "lir.h"

#include <limits.h>
#include <string.h>

LirLiveness lir_compute_liveness_weights(Arena *arena, const LirFunc *f)
{
    uint32_t nblks = f->blocks.len;
    uint32_t nv = f->nvregs;
    LirLiveness lv = { 0 };

    lv.loop_depth = lir_loop_depths(arena, f, NULL, &lv.loop_headers);
    lv.is_cold = arena_alloc(arena, (nblks + 1u) * sizeof *lv.is_cold);
    memset(lv.is_cold, 0, (nblks + 1u) * sizeof *lv.is_cold);

    for (uint32_t bi = 0; bi < nblks; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        if (bb->term.kind == LTERM_UNREACHABLE) {
            lv.is_cold[bi] = true;
            continue;
        }
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_TRAP || (in->op == LI_CALL && lir_is_cold_callee(in->callee))) {
                lv.is_cold[bi] = true;
                break;
            }
        }
    }
    for (int pass = 0; pass < 4; pass++) {
        bool ch = false;
        for (uint32_t bi = 0; bi < nblks; bi++) {
            if (lv.is_cold[bi]) continue;
            const LirTerm *t = &f->blocks.items[bi].term;
            if (t->kind == LTERM_JMP && t->target < nblks && lv.is_cold[t->target]) {
                lv.is_cold[bi] = true;
                ch = true;
            } else if (t->kind == LTERM_BR &&
                       t->target < nblks && lv.is_cold[t->target] &&
                       t->other < nblks && lv.is_cold[t->other]) {
                lv.is_cold[bi] = true;
                ch = true;
            }
        }
        if (!ch) break;
    }

    static const uint32_t depth_wt[4] = { 1u, 10u, 100u, 1000u };
    lv.v_max_depth = arena_alloc(arena, (nv + 1u) * sizeof *lv.v_max_depth);
    memset(lv.v_max_depth, 0, (nv + 1u) * sizeof *lv.v_max_depth);
    lv.v_spill_cost = arena_alloc(arena, (nv + 1u) * sizeof *lv.v_spill_cost);
    memset(lv.v_spill_cost, 0, (nv + 1u) * sizeof *lv.v_spill_cost);

    for (uint32_t bi = 0; bi < nblks; bi++) {
        if (lv.is_cold[bi]) continue;
        uint8_t bd = lv.loop_depth[bi];
        uint32_t bw = depth_wt[bd > 3u ? 3u : bd];
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->dst && in->dst <= nv) {
                if (bd > lv.v_max_depth[in->dst]) lv.v_max_depth[in->dst] = bd;
                if (lv.v_spill_cost[in->dst] < UINT32_MAX - bw) lv.v_spill_cost[in->dst] += bw;
            }
            if (in->a && in->a <= nv) {
                if (bd > lv.v_max_depth[in->a]) lv.v_max_depth[in->a] = bd;
                if (lv.v_spill_cost[in->a] < UINT32_MAX - bw) lv.v_spill_cost[in->a] += bw;
            }
            if (in->b && in->b <= nv) {
                if (bd > lv.v_max_depth[in->b]) lv.v_max_depth[in->b] = bd;
                if (lv.v_spill_cost[in->b] < UINT32_MAX - bw) lv.v_spill_cost[in->b] += bw;
            }
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && av <= nv) {
                        if (bd > lv.v_max_depth[av]) lv.v_max_depth[av] = bd;
                        if (lv.v_spill_cost[av] < UINT32_MAX - bw) lv.v_spill_cost[av] += bw;
                    }
                }
            }
        }
        if (bb->term.val && bb->term.val <= nv) {
            if (bd > lv.v_max_depth[bb->term.val]) lv.v_max_depth[bb->term.val] = bd;
            if (lv.v_spill_cost[bb->term.val] < UINT32_MAX - bw) lv.v_spill_cost[bb->term.val] += bw;
        }
        if (bb->term.val2 && bb->term.val2 <= nv) {
            if (bd > lv.v_max_depth[bb->term.val2]) lv.v_max_depth[bb->term.val2] = bd;
            if (lv.v_spill_cost[bb->term.val2] < UINT32_MAX - bw) lv.v_spill_cost[bb->term.val2] += bw;
        }
    }
    return lv;
}

bool lir_color_stack_slots(Arena *arena, LirFunc *f, uint32_t first_temp_slot,
                           const bool *slot_needs_frame, uint32_t max_color_align,
                           uint64_t *io_frame)
{
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    uint32_t nb = f->blocks.len;
    uint64_t frame = *io_frame;
    if (nslots == 0) return true;

    uint32_t *sb_blk = arena_alloc(arena, (nslots + 1u) * sizeof *sb_blk);
    uint32_t *sb_lo = arena_alloc(arena, (nslots + 1u) * sizeof *sb_lo);
    uint32_t *sb_hi = arena_alloc(arena, (nslots + 1u) * sizeof *sb_hi);
    bool *s_escaped = arena_alloc(arena, (nslots + 1u) * sizeof *s_escaped);
    uint32_t *v_own_slot = arena_alloc(arena, (nv + 1u) * sizeof *v_own_slot);
    for (uint32_t s = 0; s <= nslots; s++) {
        sb_blk[s] = UINT32_MAX;
        sb_lo[s] = UINT32_MAX;
        sb_hi[s] = 0;
        s_escaped[s] = false;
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
            } else if (in->op == LI_ADD && in->dst) {
                if (in->a && v_own_slot[in->a] != UINT32_MAX)
                    v_own_slot[in->dst] = v_own_slot[in->a];
                else if (in->b && v_own_slot[in->b] != UINT32_MAX)
                    v_own_slot[in->dst] = v_own_slot[in->b];
            } else if (in->op == LI_SELECT && in->dst) {
                if (in->a && v_own_slot[in->a] != UINT32_MAX) s_escaped[v_own_slot[in->a]] = true;
                if (in->b && v_own_slot[in->b] != UINT32_MAX) s_escaped[v_own_slot[in->b]] = true;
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

    uint32_t *c_list = arena_alloc(arena, (nslots + 1u) * sizeof *c_list);
    uint32_t nc = 0;
    bool do_mblk = (nb >= 2u && nb <= 512u);
    for (uint32_t i = 0; i < nslots; i++) {
        if (!slot_needs_frame[i]) {
            f->slots.items[i].offset = 0;
            continue;
        }
        LirSlot *s = &f->slots.items[i];
        uint32_t al = s->align;
        if (!al || (al & (al - 1u))) return false;
        if (i >= first_temp_slot && !s_escaped[i] && al <= max_color_align &&
            sb_blk[i] != UINT32_MAX && (sb_blk[i] < UINT32_MAX - 1u || do_mblk)) {
            c_list[nc++] = i;
            continue;
        }
        frame += s->size;
        if (al > 16u) frame += al - 1u;
        else frame = (frame + al - 1u) & -(uint64_t)al;
        if (frame > (uint64_t)INT32_MAX) return false;
        s->offset = -(int32_t)frame;
    }

    uint32_t nwords = (nb + 63u) / 64u;
    uint64_t *live_bits = NULL;
    int32_t *mb_idx = NULL;
    uint32_t nmb = 0;
    if (do_mblk) {
        mb_idx = arena_alloc(arena, (nslots + 1u) * sizeof *mb_idx);
        for (uint32_t s = 0; s <= nslots; s++) mb_idx[s] = -1;
        for (uint32_t ci = 0; ci < nc; ci++) {
            uint32_t s = c_list[ci];
            if (sb_blk[s] == UINT32_MAX - 1u) mb_idx[s] = (int32_t)(nmb++);
        }
        if (nmb > 0) {
            uint32_t *pcnt = arena_alloc(arena, (nb + 1u) * sizeof *pcnt);
            memset(pcnt, 0, (nb + 1u) * sizeof *pcnt);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb) pcnt[t->target]++;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) pcnt[t->target]++;
                    if (t->other < nb) pcnt[t->other]++;
                }
            }
            uint32_t *poff = arena_alloc(arena, (nb + 2u) * sizeof *poff);
            poff[0] = 0;
            for (uint32_t bi = 0; bi < nb; bi++) poff[bi + 1u] = poff[bi] + pcnt[bi];
            uint32_t *preds = arena_alloc(arena, (poff[nb] + 1u) * sizeof *preds);
            uint32_t *pcur = arena_alloc(arena, (nb + 1u) * sizeof *pcur);
            memcpy(pcur, poff, nb * sizeof *pcur);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirTerm *t = &f->blocks.items[bi].term;
                if (t->kind == LTERM_JMP && t->target < nb) preds[pcur[t->target]++] = bi;
                else if (t->kind == LTERM_BR) {
                    if (t->target < nb) preds[pcur[t->target]++] = bi;
                    if (t->other < nb) preds[pcur[t->other]++] = bi;
                }
            }
            uint64_t *used_bits = arena_alloc(arena, (size_t)nmb * nwords * sizeof *used_bits);
            memset(used_bits, 0, (size_t)nmb * nwords * sizeof *used_bits);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    uint32_t s = UINT32_MAX;
                    if (in->op == LI_SLOT_ADDR && in->slot < nslots) s = in->slot;
                    if (s != UINT32_MAX && mb_idx[s] >= 0)
                        used_bits[(size_t)mb_idx[s] * nwords + (bi >> 6)] |= (1ull << (bi & 63u));
                    if (in->a && v_own_slot[in->a] != UINT32_MAX && mb_idx[v_own_slot[in->a]] >= 0)
                        used_bits[(size_t)mb_idx[v_own_slot[in->a]] * nwords + (bi >> 6)] |= (1ull << (bi & 63u));
                    if (in->b && v_own_slot[in->b] != UINT32_MAX && mb_idx[v_own_slot[in->b]] >= 0)
                        used_bits[(size_t)mb_idx[v_own_slot[in->b]] * nwords + (bi >> 6)] |= (1ull << (bi & 63u));
                    if (lir_has_call_args(in->op)) {
                        for (uint32_t k = 0; k < in->nargs; k++) {
                            LirVReg av = f->call_args.items[in->first_arg + k];
                            if (av && v_own_slot[av] != UINT32_MAX && mb_idx[v_own_slot[av]] >= 0)
                                used_bits[(size_t)mb_idx[v_own_slot[av]] * nwords + (bi >> 6)] |= (1ull << (bi & 63u));
                        }
                    }
                }
            }
            live_bits = arena_alloc(arena, (size_t)nmb * nwords * sizeof *live_bits);
            uint32_t *bfs_q = arena_alloc(arena, (nb + 1u) * sizeof *bfs_q);
            uint64_t fwd[8], bwd[8];
            for (uint32_t mi = 0; mi < nmb; mi++) {
                const uint64_t *ub = used_bits + (size_t)mi * nwords;
                memset(fwd, 0, nwords * sizeof(uint64_t));
                uint32_t qh = 0, qt = 0;
                for (uint32_t bi = 0; bi < nb; bi++) {
                    if (ub[bi >> 6] & (1ull << (bi & 63u))) {
                        fwd[bi >> 6] |= (1ull << (bi & 63u));
                        bfs_q[qt++] = bi;
                    }
                }
                while (qh < qt) {
                    uint32_t cur = bfs_q[qh++];
                    const LirTerm *t = &f->blocks.items[cur].term;
                    uint32_t sc[2]; uint32_t ns = 0;
                    if (t->kind == LTERM_JMP && t->target < nb) sc[ns++] = t->target;
                    else if (t->kind == LTERM_BR) {
                        if (t->target < nb) sc[ns++] = t->target;
                        if (t->other < nb) sc[ns++] = t->other;
                    }
                    for (uint32_t k = 0; k < ns; k++) {
                        uint32_t nx = sc[k];
                        if (!(fwd[nx >> 6] & (1ull << (nx & 63u)))) {
                            fwd[nx >> 6] |= (1ull << (nx & 63u));
                            bfs_q[qt++] = nx;
                        }
                    }
                }
                memset(bwd, 0, nwords * sizeof(uint64_t));
                qh = 0; qt = 0;
                for (uint32_t bi = 0; bi < nb; bi++) {
                    if (ub[bi >> 6] & (1ull << (bi & 63u))) {
                        bwd[bi >> 6] |= (1ull << (bi & 63u));
                        bfs_q[qt++] = bi;
                    }
                }
                while (qh < qt) {
                    uint32_t cur = bfs_q[qh++];
                    for (uint32_t pi = poff[cur]; pi < poff[cur + 1u]; pi++) {
                        uint32_t pr = preds[pi];
                        if (!(bwd[pr >> 6] & (1ull << (pr & 63u)))) {
                            bwd[pr >> 6] |= (1ull << (pr & 63u));
                            bfs_q[qt++] = pr;
                        }
                    }
                }
                uint64_t *lb = live_bits + (size_t)mi * nwords;
                for (uint32_t w = 0; w < nwords; w++) lb[w] = fwd[w] & bwd[w];
            }
        }
    }

    for (uint32_t i = 1; i < nc; i++) {
        uint32_t key = c_list[i];
        uint32_t ksz = f->slots.items[key].size;
        uint32_t j = i;
        while (j > 0 && f->slots.items[c_list[j - 1u]].size < ksz) {
            c_list[j] = c_list[j - 1u];
            j--;
        }
        c_list[j] = key;
    }
    int32_t *s_bucket = arena_alloc(arena, (nslots + 1u) * sizeof *s_bucket);
    for (uint32_t s = 0; s <= nslots; s++) s_bucket[s] = -1;
    typedef struct StackBucket { int32_t off; uint32_t sz; uint32_t al; } StackBucket;
    StackBucket *buckets = arena_alloc(arena, (nc + 1u) * sizeof *buckets);
    uint32_t nbuckets = 0;
    for (uint32_t ci = 0; ci < nc; ci++) {
        uint32_t s = c_list[ci];
        uint32_t sz = f->slots.items[s].size;
        uint32_t al = f->slots.items[s].align;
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
            frame += sz;
            if (al > 16u) frame += al - 1u;
            else frame = (frame + al - 1u) & -(uint64_t)al;
            if (frame > (uint64_t)INT32_MAX) return false;
            int32_t off = -(int32_t)frame;
            s_bucket[s] = (int32_t)nbuckets;
            buckets[nbuckets++] = (StackBucket){ .off = off, .sz = sz, .al = al };
            f->slots.items[s].offset = off;
        }
    }
    *io_frame = frame;
    return true;
}
