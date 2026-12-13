/* Target-independent LIR cold-block, loop-depth, and spill-cost analysis
 * shared by the ARM64 and x86-64 native register allocators. */
#include "lir.h"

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
