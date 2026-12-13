/* Target-independent LIR middle-end optimizer.
 * Passes: SROA, scalar store-to-load forwarding, value numbering, aggregate copy forwarding,
 * NEON fusion, dead-temp-copy redirection, SimplifyCFG (const branch fold, jump threading,
 * DSE, block merging), Dominator-Tree LICM + Go-style prove, and local CSE. */
#include "lir_opt_internal.h"

/* Compute which vregs are used in any block other than their defining block.
 * Jump-threading passes must never bypass a block whose defined vregs escape. */
static bool *compute_escaped_vregs(Arena *arena, const LirFunc *f)
{
    uint32_t nb = f->blocks.len;
    uint32_t nv = f->nvregs;
    uint32_t *def_blk = arena_alloc(arena, (nv + 1) * sizeof *def_blk);
    bool *escaped = arena_alloc(arena, (nv + 1) * sizeof *escaped);
    for (uint32_t v = 0; v <= nv; v++) { def_blk[v] = UINT32_MAX; escaped[v] = false; }
    for (uint32_t bi = 0; bi < nb; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirVReg d = bb->insts.items[ii].dst;
            if (d && d <= nv) {
                if (def_blk[d] == UINT32_MAX) def_blk[d] = bi;
                else if (def_blk[d] != bi) escaped[d] = true;
            }
        }
    }
    for (uint32_t bi = 0; bi < nb; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->a && in->a <= nv && def_blk[in->a] != bi) escaped[in->a] = true;
            if (in->b && in->b <= nv && def_blk[in->b] != bi) escaped[in->b] = true;
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && av <= nv && def_blk[av] != bi) escaped[av] = true;
                }
            }
        }
        if (bb->term.val && bb->term.val <= nv && def_blk[bb->term.val] != bi)
            escaped[bb->term.val] = true;
        if (bb->term.val2 && bb->term.val2 <= nv && def_blk[bb->term.val2] != bi)
            escaped[bb->term.val2] = true;
    }
    return escaped;
}

static bool block_defs_escape(const LirBlock *bb, const bool *escaped, uint32_t nv)
{
    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
        LirVReg d = bb->insts.items[ii].dst;
        if (d && d <= nv && escaped[d]) return true;
    }
    return false;
}

bool lir_prop_slot_addr(Arena *arena, LirFunc *f, uint32_t first_temp_slot)
{
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    if (nslots == 0 || nv == 0) return false;

    bool any_ever = false;
    bool *ps_ok = arena_alloc(arena, (nslots + 1) * sizeof *ps_ok);
    uint32_t *ps_cnt = arena_alloc(arena, (nslots + 1) * sizeof *ps_cnt);
    uint32_t *ps_ts = arena_alloc(arena, (nslots + 1) * sizeof *ps_ts);
    uint32_t *ps_toff = arena_alloc(arena, (nslots + 1) * sizeof *ps_toff);
    uint32_t *v_sa_s = arena_alloc(arena, (nv + 1) * sizeof *v_sa_s);
    uint32_t *v_sa_o = arena_alloc(arena, (nv + 1) * sizeof *v_sa_o);
    bool *c_is = arena_alloc(arena, (nv + 1) * sizeof *c_is);
    uint64_t *c_val = arena_alloc(arena, (nv + 1) * sizeof *c_val);

    for (int iter = 0; iter < 4; iter++) {
        for (uint32_t s = 0; s < nslots; s++) {
            ps_ok[s] = (s >= first_temp_slot && f->slots.items[s].size == 8);
            ps_cnt[s] = 0;
            ps_ts[s] = UINT32_MAX;
            ps_toff[s] = 0;
        }
        memset(c_is, 0, (nv + 1) * sizeof *c_is);
        for (uint32_t v = 0; v <= nv; v++) { v_sa_s[v] = UINT32_MAX; v_sa_o[v] = 0; }

        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_CONST && in->dst <= nv && in->imm < 4096) {
                    c_is[in->dst] = true;
                    c_val[in->dst] = in->imm;
                } else if (in->op == LI_SLOT_ADDR && in->dst <= nv && in->slot < nslots) {
                    v_sa_s[in->dst] = in->slot;
                    v_sa_o[in->dst] = (uint32_t)in->imm;
                    if (in->imm != 0) ps_ok[in->slot] = false;
                } else if (in->op == LI_ADD && in->dst <= nv && in->a && in->a <= nv &&
                           v_sa_s[in->a] != UINT32_MAX && in->b && in->b <= nv && c_is[in->b]) {
                    v_sa_s[in->dst] = v_sa_s[in->a];
                    v_sa_o[in->dst] = v_sa_o[in->a] + (uint32_t)c_val[in->b];
                    ps_ok[v_sa_s[in->a]] = false;
                }
            }
        }

        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD && in->a && in->a <= nv && v_sa_s[in->a] != UINT32_MAX) {
                    uint32_t s = v_sa_s[in->a];
                    if (in->ty != LT_PTR || v_sa_o[in->a] != 0) ps_ok[s] = false;
                    continue;
                }
                if (in->op == LI_STORE && in->a && in->a <= nv && v_sa_s[in->a] != UINT32_MAX) {
                    uint32_t s = v_sa_s[in->a];
                    if (in->b && in->b <= nv && v_sa_s[in->b] != UINT32_MAX)
                        ps_ok[v_sa_s[in->b]] = false; /* address of `v_sa_s[in->b]` escapes */
                    if (in->ty != LT_PTR || v_sa_o[in->a] != 0) {
                        ps_ok[s] = false;
                    } else if (ps_ok[s]) {
                        if (in->b && in->b <= nv && v_sa_s[in->b] != UINT32_MAX &&
                            v_sa_s[in->b] != s && v_sa_o[in->b] < 4096) {
                            uint32_t ts = v_sa_s[in->b];
                            uint32_t to = v_sa_o[in->b];
                            if (ps_cnt[s] == 0) {
                                ps_ts[s] = ts;
                                ps_toff[s] = to;
                                ps_cnt[s] = 1;
                            } else if (ps_ts[s] == ts && ps_toff[s] == to) {
                                ps_cnt[s]++;
                            } else {
                                ps_ok[s] = false;
                            }
                        } else {
                            ps_ok[s] = false;
                        }
                    }
                    continue;
                }
                if (in->op == LI_ADD && in->a && in->a <= nv && v_sa_s[in->a] != UINT32_MAX &&
                    in->b && in->b <= nv && c_is[in->b]) {
                    continue;
                }
                if (in->a && in->a <= nv && v_sa_s[in->a] != UINT32_MAX) ps_ok[v_sa_s[in->a]] = false;
                if (in->b && in->b <= nv && v_sa_s[in->b] != UINT32_MAX) ps_ok[v_sa_s[in->b]] = false;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= nv && v_sa_s[av] != UINT32_MAX) ps_ok[v_sa_s[av]] = false;
                    }
                }
            }
            if (bb->term.val && bb->term.val <= nv && v_sa_s[bb->term.val] != UINT32_MAX)
                ps_ok[v_sa_s[bb->term.val]] = false;
            if (bb->term.val2 && bb->term.val2 <= nv && v_sa_s[bb->term.val2] != UINT32_MAX)
                ps_ok[v_sa_s[bb->term.val2]] = false;
        }

        bool any_cand = false;
        for (uint32_t s = 0; s < nslots; s++) {
            if (ps_ok[s] && ps_cnt[s] >= 1) { any_cand = true; break; }
        }
        if (!any_cand) break;

        bool changed = false;
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            uint32_t out_n = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.op == LI_STORE && in.a && in.a <= nv && v_sa_s[in.a] != UINT32_MAX) {
                    uint32_t s = v_sa_s[in.a];
                    if (ps_ok[s] && ps_cnt[s] >= 1) { changed = true; continue; }
                }
                if (in.op == LI_LOAD && in.a && in.a <= nv && v_sa_s[in.a] != UINT32_MAX) {
                    uint32_t s = v_sa_s[in.a];
                    if (ps_ok[s] && ps_cnt[s] >= 1) {
                        in.op = LI_SLOT_ADDR;
                        in.ty = LT_PTR;
                        in.slot = ps_ts[s];
                        in.imm = ps_toff[s];
                        in.a = 0;
                        in.b = 0;
                        changed = true;
                    }
                }
                if (in.op == LI_SLOT_ADDR && in.slot < nslots && ps_ok[in.slot] && ps_cnt[in.slot] >= 1) {
                    changed = true;
                    continue;
                }
                bb->insts.items[out_n++] = in;
            }
            bb->insts.len = out_n;
        }
        if (!changed) break;
        any_ever = true;
    }
    return any_ever;
}


static void reject_slot_address(bool *eligible, const LirInst *def)
{
    if (def && def->op == LI_SLOT_ADDR) eligible[def->slot] = false;
}

bool *lir_private_register_slots(Arena *arena, const LirFunc *f, const LirInst *const *defs, bool vector)
{
    bool *eligible = arena_alloc(arena, ((size_t)f->slots.len + 1) * sizeof *eligible);
    for (unsigned s = 0; s < f->slots.len; s++) eligible[s] = true;
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op == LI_SLOT_ADDR && (in->imm || defs[in->dst] != in))
                eligible[in->slot] = false;
            const LirInst *addr = defs[in->a];
            bool scalar_type = (in->ty >= LT_I8 && in->ty <= LT_I64) || in->ty == LT_PTR;
            bool register_type = vector ? in->ty == LT_V128 : scalar_type;
            if (addr && addr->op == LI_SLOT_ADDR &&
                ((in->op != LI_LOAD && in->op != LI_STORE) || !register_type ||
                 lir_type_size(in->ty) != f->slots.items[addr->slot].size))
                eligible[addr->slot] = false;
            reject_slot_address(eligible, defs[in->b]);
            if (in->op == LI_PHI) {
                for (unsigned k = 0; k < in->nargs; k++)
                    reject_slot_address(eligible, defs[f->phi_args.items[in->first_arg + k].val]);
            } else if (lir_has_call_args(in->op)) {
                for (unsigned k = 0; k < in->nargs; k++)
                    reject_slot_address(eligible, defs[f->call_args.items[in->first_arg + k]]);
            }
        }
        reject_slot_address(eligible, defs[bb->term.val]);
        reject_slot_address(eligible, defs[bb->term.val2]);
    }
    return eligible;
}

void lir_solve_slot_flow(const LirFunc *f, LirSlotFlow *flow)
{
    unsigned nb = f->blocks.len;
    bool changed;
    do {
        changed = false;
        for (unsigned end = nb; end > 0; end--) {
            unsigned b = end - 1;
            const LirTerm *t = &f->blocks.items[b].term;
            uint64_t out = 0;
            if (t->kind == LTERM_JMP || t->kind == LTERM_BR) out = flow[t->target].in;
            if (t->kind == LTERM_BR) out |= flow[t->other].in;
            uint64_t live = (out & ~flow[b].kill) | flow[b].gen;
            changed |= live != flow[b].in;
            flow[b].out = out;
            flow[b].in = live;
        }
    } while (changed);
}

typedef struct SlotCopy {
    LirInst *load, *store;
    unsigned src, dst;
} SlotCopy;

/* After aggregate splitting, field copies can form chains across CFG joins.
 * Two private slots can share a home when no store destroys a different
 * live value. At a direct copy the new destination equals the source, so
 * that store alone does not make the pair interfere. */
static void coalesce_slot_copies(Arena *arena, LirFunc *f, unsigned first_temp)
{
    /* Most functions have no such copies after SSA and DCE. */
    bool candidate = false;
    for (unsigned b = 0; b < f->blocks.len && !candidate; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        LirVReg last_load = 0;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->op == LI_SLOT_ADDR || in->op == LI_CONST) continue;
            if (in->op == LI_STORE && last_load && last_load == in->b) { candidate = true; break; }
            last_load = in->op == LI_LOAD ? in->dst : 0;
        }
    }
    if (!candidate) return;
    size_t n = (size_t)f->nvregs + 1;
    const LirInst **defs = arena_alloc(arena, n * sizeof *defs);
    uint32_t *uses = arena_alloc(arena, n * sizeof *uses);
    uint8_t *seen = arena_alloc(arena, n);
    memset(defs, 0, n * sizeof *defs);
    memset(uses, 0, n * sizeof *uses);
    memset(seen, 0, n);
    for (unsigned b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->dst) {
                defs[in->dst] = seen[in->dst] ? NULL : in;
                seen[in->dst] = 1;
            }
            uses[in->a]++; uses[in->b]++;
            if (in->op == LI_PHI) {
                for (unsigned k = 0; k < in->nargs; k++) uses[f->phi_args.items[in->first_arg + k].val]++;
            } else if (lir_has_call_args(in->op)) {
                for (unsigned k = 0; k < in->nargs; k++) uses[f->call_args.items[in->first_arg + k]]++;
            }
        }
        uses[bb->term.val]++; uses[bb->term.val2]++;
    }
    const bool *eligible = lir_private_scalar_slots(arena, f, defs);
    uint8_t *index = arena_alloc(arena, f->slots.len + 1);
    memset(index, 0, f->slots.len + 1);
    unsigned slots[65] = {0}, count = 0;
    Vec(SlotCopy) copies = {0};
    for (unsigned b = 0; b < f->blocks.len; b++) {
        LirBlock *bb = &f->blocks.items[b];
        LirInst *prev = NULL;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            LirInst *in = &bb->insts.items[i];
            if (in->op == LI_SLOT_ADDR || in->op == LI_CONST) continue;
            LirInst *load = prev;
            prev = in;
            if (in->op != LI_STORE || !load || load->op != LI_LOAD || load->ty != in->ty ||
                defs[in->b] != load || uses[in->b] != 1) continue;
            const LirInst *a = defs[load->a], *z = defs[in->a];
            if (!a || !z || a->op != LI_SLOT_ADDR || z->op != LI_SLOT_ADDR) continue;
            unsigned src = a->slot, dst = z->slot;
            if (src < first_temp || dst < first_temp || !eligible[src] || !eligible[dst] ||
                src == dst || count + !index[src] + !index[dst] > 64) continue;
            if (!index[src]) { slots[++count] = src; index[src] = count; }
            if (!index[dst]) { slots[++count] = dst; index[dst] = count; }
            vec_push(arena, &copies, ((SlotCopy){load, in, index[src], index[dst]}));
        }
    }
    if (!copies.len) return;
    unsigned nb = f->blocks.len;
    LirSlotFlow *flow = arena_alloc(arena, nb * sizeof *flow);
    memset(flow, 0, nb * sizeof *flow);
    uint8_t *copy_src = arena_alloc(arena, n);
    memset(copy_src, 0, n);
    for (unsigned i = 0; i < copies.len; i++)
        copy_src[copies.items[i].load->dst] = copies.items[i].src;
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i], *a = defs[in->a];
            if (!a || a->op != LI_SLOT_ADDR || !index[a->slot]) continue;
            uint64_t bit = UINT64_C(1) << (index[a->slot] - 1);
            if (in->op == LI_LOAD) flow[b].gen |= bit & ~flow[b].kill;
            if (in->op == LI_STORE) flow[b].kill |= bit;
        }
    }
    lir_solve_slot_flow(f, flow);
    uint64_t conflicts[65] = {0}, members[65] = {0};
    unsigned rep[65] = {0};
    for (unsigned k = 1; k <= count; k++) {
        rep[k] = k;
        members[k] = UINT64_C(1) << (k - 1);
    }
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        uint64_t live = flow[b].out;
        for (unsigned i = bb->insts.len; i > 0; i--) {
            const LirInst *in = &bb->insts.items[i - 1], *a = defs[in->a];
            if (!a || a->op != LI_SLOT_ADDR || !index[a->slot]) continue;
            unsigned k = index[a->slot];
            if (in->op == LI_LOAD) live |= members[k];
            if (in->op == LI_STORE) {
                live &= ~members[k];
                conflicts[k] |= live & ~members[copy_src[in->b]];
            }
        }
    }
    for (unsigned i = 0; i < copies.len; i++) {
        SlotCopy *copy = &copies.items[i];
        unsigned a = rep[copy->src], b = rep[copy->dst];
        if (a != b) {
            if ((flow[0].in & (members[a] | members[b])) ||
                (members[a] & conflicts[b]) || (members[b] & conflicts[a])) continue;
            members[a] |= members[b];
            conflicts[a] |= conflicts[b];
            for (unsigned j = 1; j <= count; j++) if (rep[j] == b) rep[j] = a;
        }
        uses[copy->load->a]--;
        uses[copy->store->a]--;
        copy->load->op = copy->store->op = 255;
    }
    for (unsigned b = 0; b < nb; b++) {
        LirBlock *bb = &f->blocks.items[b];
        unsigned out = 0;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            LirInst in = bb->insts.items[i];
            if (in.op == 255) continue;
            if (in.op == LI_SLOT_ADDR && index[in.slot]) {
                if (!uses[in.dst]) continue;
                in.slot = slots[rep[index[in.slot]]];
            }
            bb->insts.items[out++] = in;
        }
        bb->insts.len = out;
    }
}

/* A cheap diamond can execute both expressions before selecting their value.
 * Only direct in-bounds frame reads may be speculated. A checked operation,
 * call, indirect read or additional store keeps the original control flow. */
static bool select_arm(const LirFunc *f, const LirBlock *arm, const uint8_t *defs,
                       const bool *slot_ok, unsigned nslots, unsigned *cost, LirSlotId *slot)
{
    if (!arm->insts.len || arm->insts.len > 16) return false;
    for (unsigned i = 0; i < arm->insts.len; i++) {
        const LirInst *in = &arm->insts.items[i];
        if (in->dst && defs[in->dst] != 1) return false;
        if (in->op == LI_SLOT_ADDR || in->op == LI_CONST) continue;
        if (in->ty < LT_I8 || in->ty > LT_I64) return false;
        if (in->op == LI_LOAD || in->op == LI_STORE) {
            const LirInst *addr = NULL;
            for (unsigned j = 0; j < i; j++)
                if (arm->insts.items[j].dst == in->a) addr = &arm->insts.items[j];
            if (!addr || addr->op != LI_SLOT_ADDR || addr->imm ||
                addr->slot >= nslots || !slot_ok[addr->slot] ||
                f->slots.items[addr->slot].size != lir_type_size(in->ty)) return false;
            if (in->op == LI_STORE) {
                if (i + 1 != arm->insts.len) return false;
                *slot = addr->slot;
                return true;
            }
        } else {
            switch (in->op) {
            case LI_ADD: case LI_SUB: case LI_AND: case LI_OR: case LI_XOR:
            case LI_NOT: case LI_ICMP: case LI_SELECT: break;
            default: return false;
            }
        }
        if (++*cost > 6) return false;
    }
    return false;
}

static bool associative_int(const LirInst *in)
{
    if (in->ty < LT_I8 || in->ty > LT_I64) return false;
    return in->op == LI_MUL || in->op == LI_ADD || in->op == LI_AND ||
           in->op == LI_OR || in->op == LI_XOR;
}

typedef struct ValueOrigin {
    uint32_t block;
    LirVReg value;
} ValueOrigin;

/* Identify the total order and the extremum selected in that order. Equal
 * integer operands have the same representation whichever arm is selected. */
static int integer_extremum(const LirFunc *f, const LirInst **defs, const LirInst *sel)
{
    if (!sel || sel->op != LI_SELECT || sel->ty < LT_I8 || sel->ty > LT_I64) return -1;
    const LirInst *cmp = defs[f->call_args.items[sel->first_arg]];
    if (!cmp || cmp->op != LI_ICMP || cmp->src_ty != sel->ty || cmp->cond < LC_SLT ||
        cmp->cond > LC_UGE || cmp->a == cmp->b) return -1;
    bool reverse = sel->a == cmp->b && sel->b == cmp->a;
    if (!reverse && (sel->a != cmp->a || sel->b != cmp->b)) return -1;
    bool maximum = cmp->cond == LC_SGT || cmp->cond == LC_SGE ||
                   cmp->cond == LC_UGT || cmp->cond == LC_UGE;
    if (cmp->cond >= LC_ULT) return maximum != reverse ? LC_UGT : LC_ULT;
    return maximum != reverse ? LC_SGT : LC_SLT;
}

/* This bounded search is a scheduling heuristic. It follows local data
 * dependencies back to the slot that receives the result on the back edge. */
static bool reads_feedback(const LirFunc *f, const LirInst **defs, const uint32_t *owner,
                           uint32_t block, LirVReg v, LirSlotId slot, unsigned depth)
{
    const LirInst *in = defs[v];
    if (!depth || !in || owner[v] != block + 1) return false;
    if (in->op == LI_LOAD) {
        const LirInst *addr = defs[in->a];
        return addr && addr->op == LI_SLOT_ADDR && addr->slot == slot;
    }
    if (in->op == LI_SELECT && reads_feedback(f, defs, owner, block,
            f->call_args.items[in->first_arg], slot, depth - 1)) return true;
    return reads_feedback(f, defs, owner, block, in->a, slot, depth - 1) ||
           reads_feedback(f, defs, owner, block, in->b, slot, depth - 1);
}

static LirVReg append_extremum(Arena *arena, LirFunc *f, LirBlock *block,
                               LirInst cmp, LirInst sel, int order,
                               LirVReg lhs, LirVReg rhs, LirVReg dst)
{
    cmp.dst = ++f->nvregs;
    cmp.cond = (uint8_t)order;
    cmp.a = lhs;
    cmp.b = rhs;
    vec_push(arena, &block->insts, cmp);
    sel.dst = dst;
    sel.a = lhs;
    sel.b = rhs;
    sel.first_arg = f->call_args.len;
    vec_push(arena, &f->call_args, cmp.dst);
    vec_push(arena, &f->call_arg_tys, (uint8_t)LT_I8);
    vec_push(arena, &block->insts, sel);
    return dst;
}

/* Rotate min(min(carried, x), y) into min(carried, min(x, y)), and
 * likewise for max. Only existing SSA values move across the expression.
 * Their producers, including trapping arithmetic and loads, stay in place. */
static bool shorten_extrema_feedback(Arena *arena, LirFunc *f, uint32_t nv,
                                    const LirInst **defs, const uint32_t *owner,
                                    const uint32_t *uses)
{
    bool changed = false;
    LirSlotId *feedback = NULL;
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        LirBlock *bb = &f->blocks.items[b];
        if (bb->term.kind != LTERM_BR || (bb->term.target != b && bb->term.other != b)) continue;
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst *st = &bb->insts.items[i];
            if (st->op != LI_STORE || owner[st->b] != b + 1 ||
                integer_extremum(f, defs, defs[st->b]) < 0) continue;
            const LirInst *addr = defs[st->a];
            if (!addr || addr->op != LI_SLOT_ADDR) continue;
            if (!feedback) {
                feedback = arena_alloc(arena, ((size_t)nv + 1) * sizeof *feedback);
                memset(feedback, 0, ((size_t)nv + 1) * sizeof *feedback);
            }
            feedback[st->b] = addr->slot + 1;
        }
        if (!feedback) continue;
        LirBlock out = {0};
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst sel = bb->insts.items[i];
            bool replaced = false;
            if (feedback[sel.dst] && sel.op == LI_SELECT) {
                int order = integer_extremum(f, defs, &sel);
                for (unsigned side = 0; side < 2; side++) {
                    LirVReg nested = side ? sel.b : sel.a, other = side ? sel.a : sel.b;
                    const LirInst *inner = defs[nested];
                    if (order < 0 || !defs[other] || integer_extremum(f, defs, inner) != order ||
                        owner[nested] != b + 1 || uses[nested] != 2 ||
                        !defs[inner->a] || !defs[inner->b]) continue;
                    LirSlotId slot = feedback[sel.dst] - 1;
                    bool carries_a = reads_feedback(f, defs, owner, b, inner->a, slot, 6);
                    bool carries_b = reads_feedback(f, defs, owner, b, inner->b, slot, 6);
                    if (carries_a == carries_b || reads_feedback(f, defs, owner, b, other, slot, 6)) continue;
                    if (!out.insts.items) {
                        vec_reserve(arena, &out.insts, bb->insts.len + 3);
                        for (uint32_t k = 0; k < i; k++) vec_push(arena, &out.insts, bb->insts.items[k]);
                    }
                    LirVReg independent = carries_a ? inner->b : inner->a;
                    LirVReg carried = carries_a ? inner->a : inner->b;
                    LirInst cmp = *defs[f->call_args.items[sel.first_arg]];
                    LirVReg pair = append_extremum(arena, f, &out, cmp, sel, order,
                                                   independent, other, ++f->nvregs);
                    append_extremum(arena, f, &out, cmp, sel, order, carried, pair, sel.dst);
                    replaced = true;
                    break;
                }
            }
            if (out.insts.items && !replaced) vec_push(arena, &out.insts, sel);
        }
        if (out.insts.items) {
            changed = true;
            bb->insts.items = out.insts.items;
            bb->insts.len = out.insts.len;
            bb->insts.cap = out.insts.cap;
        }
    }
    return changed;
}

/* A value used in several blocks needs a merge when its definition is
 * cloned onto a new predecessor. Zero denotes an unused value. */
typedef struct ReassociationInfo {
    const LirInst **defs;
    uint32_t *owner;
    uint32_t *position;
    uint32_t *uses;
} ReassociationInfo;

static ReassociationInfo reassociation_info(Arena *arena, const LirFunc *f)
{
    size_t n = (size_t)f->nvregs + 1;
    const LirInst **defs = arena_alloc(arena, n * sizeof *defs);
    uint32_t *owner = arena_alloc(arena, n * sizeof *owner);
    uint32_t *position = arena_alloc(arena, n * sizeof *position);
    uint32_t *uses = arena_alloc(arena, n * sizeof *uses);
    memset(defs, 0, n * sizeof *defs);
    memset(owner, 0, n * sizeof *owner);
    memset(uses, 0, n * sizeof *uses);
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->dst) {
                defs[in->dst] = owner[in->dst] ? NULL : in;
                owner[in->dst] = b + 1;
                position[in->dst] = i;
            }
            uses[in->a]++; uses[in->b]++;
            if (in->op == LI_PHI) {
                for (uint32_t k = 0; k < in->nargs; k++) uses[f->phi_args.items[in->first_arg + k].val]++;
            } else if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) uses[f->call_args.items[in->first_arg + k]]++;
            }
        }
        uses[bb->term.val]++; uses[bb->term.val2]++;
    }
    return (ReassociationInfo){defs, owner, position, uses};
}

/* A nonzero remainder has the dividend's sign. Either sign adjustment
 * maps zero to zero, but the mask and XOR intermediate can differ there.
 * Change the mask only when the magnitude consumes both intermediates
 * exclusively, after range propagation has finished using their facts. */
void lir_use_dividend_signs(Arena *arena, LirFunc *f, MagnitudeMask *masks, unsigned count)
{
    ReassociationInfo info = reassociation_info(arena, f);
    for (unsigned i = 0; i < count; i++) {
        MagnitudeMask m = masks[i];
        LirVReg dividend = m.rem->a, rem = m.rem->dst, mask = m.shift->dst, flip = m.flip->dst;
        unsigned b = info.owner[rem];
        if (!info.defs[dividend] || info.owner[mask] != b || info.owner[flip] != b ||
            info.owner[m.magnitude->dst] != b || info.position[rem] >= info.position[mask] ||
            (info.owner[dividend] == b && info.position[dividend] >= info.position[rem]) ||
            info.position[mask] >= info.position[flip] || info.position[flip] >= info.position[m.magnitude->dst])
            continue;
        if (m.magnitude->a == flip && m.magnitude->b == mask &&
            (m.flip->a == mask || m.flip->b == mask) && info.uses[flip] == 1 && info.uses[mask] == 2)
            m.shift->a = dividend;
    }
}

typedef struct ByteSets {
    LirProgram *program;
    Vec(uint32_t) offsets;
} ByteSets;

typedef struct ValueGuard {
    LirVReg value, literal;
    uint32_t hit, miss;
} ValueGuard;

static bool byte_guard(const LirBlock *bb, const ReassociationInfo *info,
                       uint32_t nv, ValueGuard *guard)
{
    if (bb->term.kind != LTERM_BR || bb->term.val > nv) return false;
    const LirInst *cmp = info->defs[bb->term.val];
    if (!cmp || cmp->op != LI_ICMP || cmp->src_ty != LT_I8 ||
        (cmp->cond != LC_EQ && cmp->cond != LC_NE)) return false;
    LirVReg value = cmp->a, literal = cmp->b;
    if (info->defs[value] && info->defs[value]->op == LI_CONST) {
        value = cmp->b;
        literal = cmp->a;
    }
    if (!info->defs[value] || !info->defs[literal] || info->defs[literal]->op != LI_CONST)
        return false;
    guard->value = value;
    guard->literal = literal;
    guard->hit = cmp->cond == LC_EQ ? bb->term.target : bb->term.other;
    guard->miss = cmp->cond == LC_EQ ? bb->term.other : bb->term.target;
    return guard->hit != guard->miss;
}

/* A later guard can reload the first value from a private scalar slot.
 * Look back to the last definition of that slot on the entering edge. */
static bool same_guard_value(const LirBlock *head, const ReassociationInfo *info,
                             const bool *private, LirVReg first, LirVReg next)
{
    if (first == next) return true;
    const LirInst *load = info->defs[next];
    if (!load || load->op != LI_LOAD) return false;
    const LirInst *addr = info->defs[load->a];
    if (!addr || addr->op != LI_SLOT_ADDR || !private[addr->slot]) return false;
    for (uint32_t end = head->insts.len; end; end--) {
        const LirInst *in = &head->insts.items[end - 1];
        const LirInst *at = info->defs[in->a];
        if (!at || at->op != LI_SLOT_ADDR || at->slot != addr->slot) continue;
        if (in->op == LI_STORE) return in->b == first;
        if (in->op == LI_LOAD && in->dst == first) return true;
    }
    return false;
}

/* Bypassing a comparison must leave every live definition and side effect
 * intact. Its block may only compute this particular predicate. */
static bool disposable_guard(const LirBlock *bb, const ValueGuard *g,
                             const ReassociationInfo *info, LirVReg first)
{
    LirVReg addr = g->value != first ? info->defs[g->value]->a : 0;
    for (uint32_t i = 0; i < bb->insts.len; i++) {
        const LirInst *in = &bb->insts.items[i];
        if (!in->dst || info->defs[in->dst] != in || info->uses[in->dst] != 1) return false;
        if ((in->op == LI_SLOT_ADDR && in->dst == addr) ||
            (in->op == LI_LOAD && in->dst == g->value && in->a == addr) ||
            (in->op == LI_CONST && in->dst == g->literal) ||
            (in->op == LI_ICMP && in->dst == bb->term.val)) continue;
        return false;
    }
    return true;
}

static void discard_branch_compare(LirBlock *head, const ReassociationInfo *info)
{
    if (head->insts.len && info->uses[head->term.val] == 1 &&
        info->defs[head->term.val] == &head->insts.items[head->insts.len - 1])
        head->insts.len--;
}

typedef struct RangeBound {
    ValueGuard guard;
    uint64_t endpoint, sign;
    uint8_t ty;
    bool lower;
} RangeBound;

/* Express the selected edge as x >= lo or x <= hi. Bias signed values
 * into unsigned order while computing the inclusive endpoints. */
static bool range_bound(const LirBlock *bb, const ReassociationInfo *info,
                        uint32_t nv, bool taken, RangeBound *bound)
{
    if (bb->term.kind != LTERM_BR || bb->term.val > nv) return false;
    const LirInst *cmp = info->defs[bb->term.val];
    if (!cmp || cmp->op != LI_ICMP || cmp->cond < LC_SLT || cmp->cond > LC_UGE ||
        cmp->src_ty < LT_I8 || cmp->src_ty > LT_I64) return false;
    bool swapped = info->defs[cmp->a] && info->defs[cmp->a]->op == LI_CONST;
    LirVReg value = swapped ? cmp->b : cmp->a, literal = swapped ? cmp->a : cmp->b;
    const LirInst *c = info->defs[literal], *def = info->defs[value];
    if (!c || c->op != LI_CONST || !def || def->ty != cmp->src_ty) return false;
    bool lower = cmp->cond == LC_SGT || cmp->cond == LC_SGE ||
                 cmp->cond == LC_UGT || cmp->cond == LC_UGE;
    bool inclusive = cmp->cond == LC_SLE || cmp->cond == LC_SGE ||
                     cmp->cond == LC_ULE || cmp->cond == LC_UGE;
    if (swapped) lower = !lower;
    if (!taken) { lower = !lower; inclusive = !inclusive; }
    uint64_t mask = ssa_mask_ty(UINT64_MAX, cmp->src_ty);
    uint64_t sign = cmp->cond < LC_ULT ? mask ^ (mask >> 1) : 0;
    uint64_t endpoint = (c->imm & mask) ^ sign;
    if (!inclusive) {
        if (lower ? endpoint == mask : !endpoint) return false;
        endpoint = lower ? endpoint + 1 : endpoint - 1;
    }
    *bound = (RangeBound){{value, literal, taken ? bb->term.target : bb->term.other,
                           taken ? bb->term.other : bb->term.target},
                          endpoint, sign, cmp->src_ty, lower};
    return true;
}

/* Intersect opposite bounds with a shared failure edge. A wrapping
 * subtraction and unsigned comparison cover intervals crossing signed zero. */
static bool fold_range_guard(Arena *arena, LirFunc *f, const ReassociationInfo *info,
                             const bool *private, uint32_t nv, uint32_t b)
{
    LirBlock *head = &f->blocks.items[b];
    for (unsigned edge = 0; edge < 2; edge++) {
        RangeBound first, next;
        if (!range_bound(head, info, nv, edge != 0, &first)) continue;
        uint32_t middle = first.guard.hit, miss = first.guard.miss;
        if (middle == b || middle == miss) continue;
        const LirBlock *tail = &f->blocks.items[middle];
        if (!range_bound(tail, info, nv, tail->term.other == miss, &next) ||
            info->owner[tail->term.val] != middle + 1 || next.guard.miss != miss ||
            next.guard.hit == miss || first.lower == next.lower ||
            first.sign != next.sign || first.ty != next.ty) continue;
        LirVReg x = first.guard.value, y = next.guard.value;
        if (x != y) {
            if (info->owner[y] != middle + 1) continue;
            if (!same_guard_value(head, info, private, x, y)) continue;
        }
        if (!disposable_guard(tail, &next.guard, info, x)) continue;
        uint64_t lo = first.lower ? first.endpoint : next.endpoint;
        uint64_t hi = first.lower ? next.endpoint : first.endpoint;
        discard_branch_compare(head, info);
        if (lo > hi) {
            head->term = (LirTerm){.kind = LTERM_JMP, .target = miss};
            return true;
        }
        LirVReg span = ++f->nvregs, test = ++f->nvregs;
        uint64_t start = lo ^ first.sign;
        if (start) {
            LirVReg base = ++f->nvregs, offset = ++f->nvregs;
            vec_push(arena, &head->insts, ((LirInst){.op = LI_CONST, .ty = first.ty,
                                                    .dst = base, .imm = start}));
            vec_push(arena, &head->insts, ((LirInst){.op = LI_SUB, .ty = first.ty,
                                                    .dst = offset, .a = x, .b = base}));
            x = offset;
        }
        vec_push(arena, &head->insts, ((LirInst){.op = LI_CONST, .ty = first.ty,
                                                .dst = span, .imm = hi - lo}));
        vec_push(arena, &head->insts, ((LirInst){.op = LI_ICMP, .ty = LT_I8, .src_ty = first.ty,
                                                .cond = LC_ULE, .dst = test, .a = x, .b = span}));
        head->term = (LirTerm){.kind = LTERM_BR, .val = test, .target = next.guard.hit, .other = miss};
        return true;
    }
    return false;
}

static uint32_t byte_set_offset(Arena *arena, ByteSets *sets, const uint8_t members[256])
{
    LirProgram *p = sets->program;
    for (uint32_t i = 0; i < sets->offsets.len; i++) {
        uint32_t off = sets->offsets.items[i];
        if (!memcmp(p->rodata.items + off, members, 256)) return off;
    }
    uint32_t off = p->rodata.len;
    for (unsigned i = 0; i < 256; i++) vec_push(arena, &p->rodata, members[i]);
    vec_push(arena, &sets->offsets, off);
    return off;
}

static bool fold_byte_guard(Arena *arena, LirFunc *f, ByteSets *sets,
                            const ReassociationInfo *info, const bool *private,
                            uint32_t nv, uint32_t b)
{
    LirBlock *head = &f->blocks.items[b];
    ValueGuard first;
    if (!byte_guard(head, info, nv, &first)) return false;
    uint8_t members[256] = {0};
    members[(uint8_t)info->defs[first.literal]->imm] = 1;
    unsigned count = 1;
    uint32_t miss = first.miss;
    while (miss != b) {
        const LirBlock *tail = &f->blocks.items[miss];
        ValueGuard next;
        if (!byte_guard(tail, info, nv, &next) || info->owner[tail->term.val] != miss + 1 ||
            next.hit != first.hit) break;
        uint8_t c = info->defs[next.literal]->imm;
        if (members[c] || (next.value != first.value && info->owner[next.value] != miss + 1)) break;
        if (!same_guard_value(head, info, private, first.value, next.value) ||
            !disposable_guard(tail, &next, info, first.value)) break;
        members[c] = 1;
        count++;
        miss = next.miss;
    }
    if (count < 3) return false;
    discard_branch_compare(head, info);
    LirVReg base = ++f->nvregs, index = ++f->nvregs, addr = ++f->nvregs, test = ++f->nvregs;
    uint32_t offset = byte_set_offset(arena, sets, members);
    vec_push(arena, &head->insts, ((LirInst){.op = LI_RODATA_ADDR, .ty = LT_PTR, .dst = base, .imm = offset}));
    vec_push(arena, &head->insts, ((LirInst){.op = LI_ZEXT, .src_ty = LT_I8, .ty = LT_I64, .a = first.value, .dst = index}));
    vec_push(arena, &head->insts, ((LirInst){.op = LI_ADD, .ty = LT_PTR, .dst = addr, .a = base, .b = index}));
    vec_push(arena, &head->insts, ((LirInst){.op = LI_LOAD, .ty = LT_I8, .dst = test, .a = addr}));
    head->term = (LirTerm){.kind = LTERM_BR, .val = test, .target = first.hit, .other = miss};
    return true;
}

/* Follow the rewritten edges so bypassed suffixes do not create unused tables. */
static void fold_guard_chains(Arena *arena, LirFunc *f, ByteSets *sets)
{
    if (f->blocks.len < 3) return;
    ReassociationInfo info = reassociation_info(arena, f);
    uint32_t nv = f->nvregs;
    uint32_t *work = arena_alloc(arena, f->blocks.len * sizeof *work);
    bool *seen = arena_alloc(arena, f->blocks.len * sizeof *seen);
    memset(seen, 0, f->blocks.len * sizeof *seen);
    const bool *private = lir_private_scalar_slots(arena, f, info.defs);
    unsigned pending = 1;
    work[0] = 0;
    seen[0] = true;
    while (pending) {
        uint32_t b = work[--pending];
        if (!fold_range_guard(arena, f, &info, private, nv, b) && sets)
            fold_byte_guard(arena, f, sets, &info, private, nv, b);
        const LirTerm *t = &f->blocks.items[b].term;
        if ((t->kind == LTERM_JMP || t->kind == LTERM_BR) && !seen[t->target]) {
            seen[t->target] = true;
            work[pending++] = t->target;
        }
        if (t->kind == LTERM_BR && !seen[t->other]) {
            seen[t->other] = true;
            work[pending++] = t->other;
        }
    }
}

/* Give both emitters an explicit rotate before DCE and allocation.
 * Other consumers keep either shift live through ordinary use edges. */
static void fuse_constant_rotates(LirFunc *f, ReassociationInfo info)
{
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        LirBlock *bb = &f->blocks.items[b];
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst *in = &bb->insts.items[i];
            if (in->op != LI_OR || (in->ty != LT_I32 && in->ty != LT_I64)) continue;
            const LirInst *left = info.defs[in->a], *right = info.defs[in->b];
            if (info.owner[in->a] != b + 1 || info.owner[in->b] != b + 1 ||
                info.position[in->a] >= i || info.position[in->b] >= i || !left || !right) continue;
            if (left->op == LI_LSHR) { left = right; right = info.defs[in->a]; }
            if (left->op != LI_SHL || right->op != LI_LSHR || left->ty != in->ty ||
                right->ty != in->ty || left->a != right->a || !info.defs[left->a]) continue;
            if (info.owner[left->a] == b + 1 &&
                (info.position[left->a] >= info.position[left->dst] ||
                 info.position[left->a] >= info.position[right->dst])) continue;
            const LirInst *l = info.defs[left->b], *r = info.defs[right->b];
            unsigned width = ssa_bits_ty(in->ty);
            if (!l || !r || l->op != LI_CONST || r->op != LI_CONST ||
                !l->imm || l->imm >= width || r->imm != width - l->imm) continue;
            if (info.uses[in->a] > 1 && info.uses[in->b] > 1) continue;
            info.uses[in->a]--;
            info.uses[in->b]--;
            info.uses[left->a]++;
            in->op = LI_ROR_IMM;
            in->a = left->a;
            in->b = 0;
            in->imm = r->imm;
        }
    }
}

typedef struct ByteLeaf {
    LirVReg addr;
    LirVReg load_v;
    bool load_excl;
    uint32_t load_rank;
    LirVReg ptr_base;
    LirVReg idx_v;
    int64_t off;
} ByteLeaf;

typedef struct ByteChain {
    uint32_t blks[16];     /* blks[0] = target block, blks[k] = k-th single predecessor */
    uint32_t nblks;
    uint32_t limit0;       /* instruction index of root LI_OR in blks[0] */
} ByteChain;

static bool byte_op_writes_mem(uint8_t op)
{
    return op == LI_STORE || op == LI_CALL || op == LI_CALL_INDIRECT ||
           op == LI_MEMCPY || op == LI_MEMZERO || op == LI_V16_BINOP || op == LI_VF_BINOP;
}

static bool byte_chain_pos(const ByteChain *ch, uint32_t owner_blk, uint32_t pos, uint32_t *out_rank)
{
    for (uint32_t k = 0; k < ch->nblks; k++) {
        if (ch->blks[k] == owner_blk) {
            if (k == 0 && pos >= ch->limit0) return false;
            /* Higher rank = later in execution order. */
            *out_rank = ((ch->nblks - 1u - k) << 16) | (pos & 0xFFFFu);
            return true;
        }
    }
    return false;
}

/* Decompose an address vreg into (ptr_base, idx_v, const_off) so contiguous
 * byte accesses like &b[at], &b[at+1], &b[at+2], &b[at+3] share (ptr_base, idx_v). */
static void peel_const_offset(ReassociationInfo info, LirVReg *v, int64_t *off)
{
    for (int depth = 0; depth < 8 && *v; depth++) {
        const LirInst *d = info.defs[*v];
        if (!d) break;
        if (d->op == LI_ADD || (d->op == LI_ADD_OVF && !d->cond)) {
            const LirInst *ca = d->a ? info.defs[d->a] : NULL;
            const LirInst *cb = d->b ? info.defs[d->b] : NULL;
            if (cb && cb->op == LI_CONST) { *off += (int64_t)cb->imm; *v = d->a; continue; }
            if (ca && ca->op == LI_CONST) { *off += (int64_t)ca->imm; *v = d->b; continue; }
        }
        break;
    }
}

static LirVReg canonicalize_slot_load(ReassociationInfo info, LirVReg v)
{
    const LirInst *d = v ? info.defs[v] : NULL;
    if (d && d->op == LI_LOAD && (d->ty == LT_PTR || d->ty == LT_I64) && d->a) {
        const LirInst *sa = info.defs[d->a];
        if (sa && sa->op == LI_SLOT_ADDR && sa->imm == 0)
            return (LirVReg)(0x40000000u | sa->slot);
    }
    return v;
}

static void decompose_byte_addr(ReassociationInfo info, LirVReg v,
                                LirVReg *out_base, LirVReg *out_idx, int64_t *out_off)
{
    LirVReg base = v, idx = 0;
    int64_t off = 0;
    peel_const_offset(info, &base, &off);
    const LirInst *d = base ? info.defs[base] : NULL;
    if (d && d->op == LI_ADD && d->ty == LT_PTR && d->a && d->b) {
        LirVReg a = d->a, b = d->b;
        peel_const_offset(info, &a, &off);
        peel_const_offset(info, &b, &off);
        base = a;
        idx = canonicalize_slot_load(info, b);
        d = base ? info.defs[base] : NULL;
    }
    if (d && d->op == LI_SLOT_ADDR) {
        off += (int64_t)d->imm;
        base = (LirVReg)(0x80000000u | d->slot);
    } else {
        base = canonicalize_slot_load(info, base);
    }
    *out_base = base;
    *out_idx = idx;
    *out_off = off;
}

static bool collect_byte_leaves(const LirFunc *f, ReassociationInfo info,
                                const bool *private_slots, const ByteChain *ch,
                                LirVReg v, uint32_t shift, uint32_t nbytes,
                                ByteLeaf leaves[8], uint8_t *seen_mask,
                                bool exclusive, int depth)
{
    uint32_t rank = 0;
    if (depth > 20 || !v || !info.owner[v] ||
        !byte_chain_pos(ch, info.owner[v] - 1u, info.position[v], &rank))
        return false;
    bool excl = exclusive && (info.uses[v] == 1);
    const LirInst *d = info.defs[v];
    if (!d) return false;
    if (d->op == LI_OR) {
        return collect_byte_leaves(f, info, private_slots, ch, d->a, shift, nbytes, leaves, seen_mask, excl, depth + 1) &&
               collect_byte_leaves(f, info, private_slots, ch, d->b, shift, nbytes, leaves, seen_mask, excl, depth + 1);
    }
    if (d->op == LI_SHL) {
        const LirInst *c = d->b ? info.defs[d->b] : NULL;
        if (!c || c->op != LI_CONST || (c->imm & 7u) != 0 || shift + c->imm >= nbytes * 8u)
            return false;
        return collect_byte_leaves(f, info, private_slots, ch, d->a, shift + (uint32_t)c->imm, nbytes, leaves, seen_mask, excl, depth + 1);
    }
    if (d->op == LI_ZEXT) {
        return collect_byte_leaves(f, info, private_slots, ch, d->a, shift, nbytes, leaves, seen_mask, excl, depth + 1);
    }
    /* Follow loads of private scalar temp slots back to their preceding store in the same block. */
    if (d->op == LI_LOAD && (d->ty == LT_I32 || d->ty == LT_I64) && d->a) {
        const LirInst *sa = info.defs[d->a];
        if (sa && sa->op == LI_SLOT_ADDR && sa->imm == 0 &&
            sa->slot < f->slots.len && private_slots[sa->slot]) {
            uint32_t ob = info.owner[v] - 1u;
            const LirBlock *obb = &f->blocks.items[ob];
            for (uint32_t j = info.position[v]; j-- > 0;) {
                const LirInst *st = &obb->insts.items[j];
                if (st->op == LI_STORE && st->a && info.defs[st->a] &&
                    info.defs[st->a]->op == LI_SLOT_ADDR &&
                    info.defs[st->a]->slot == sa->slot && info.defs[st->a]->imm == 0) {
                    if (st->ty == d->ty)
                        return collect_byte_leaves(f, info, private_slots, ch, st->b, shift, nbytes, leaves, seen_mask, false, depth + 1);
                    break;
                }
            }
        }
    }
    if (d->op == LI_LOAD && d->ty == LT_I8) {
        uint32_t pos = shift / 8u;
        if (pos >= nbytes || (*seen_mask & (1u << pos))) return false;
        *seen_mask |= (uint8_t)(1u << pos);
        leaves[pos].addr = d->a;
        leaves[pos].load_v = v;
        leaves[pos].load_excl = excl;
        leaves[pos].load_rank = rank;
        decompose_byte_addr(info, d->a, &leaves[pos].ptr_base, &leaves[pos].idx_v, &leaves[pos].off);
        return true;
    }
    if (d->op == LI_LOAD && d->ty == LT_I32 && nbytes == 8u && (shift == 0 || shift == 32u)) {
        LirVReg pb, iv;
        int64_t off;
        decompose_byte_addr(info, d->a, &pb, &iv, &off);
        for (uint32_t k = 0; k < 4u; k++) {
            uint32_t pos = shift / 8u + k;
            if (*seen_mask & (1u << pos)) return false;
            *seen_mask |= (uint8_t)(1u << pos);
            leaves[pos] = (ByteLeaf){ .addr = (k == 0 ? d->a : 0),
                                      .load_v = (k == 0 ? v : 0), .load_excl = (k == 0 ? excl : false),
                                      .load_rank = rank, .ptr_base = pb, .idx_v = iv, .off = off + (int64_t)k };
        }
        return true;
    }
    if (d->op == LI_BSWAP && d->ty == LT_I32 && nbytes == 8u && (shift == 0 || shift == 32u)) {
        uint32_t lrank = 0;
        if (!d->a || !info.owner[d->a] ||
            !byte_chain_pos(ch, info.owner[d->a] - 1u, info.position[d->a], &lrank))
            return false;
        const LirInst *ld = info.defs[d->a];
        if (!ld || ld->op != LI_LOAD || ld->ty != LT_I32) return false;
        bool lexcl = excl && (info.uses[d->a] == 1);
        LirVReg pb, iv;
        int64_t off;
        decompose_byte_addr(info, ld->a, &pb, &iv, &off);
        for (uint32_t k = 0; k < 4u; k++) {
            uint32_t pos = shift / 8u + (3u - k);
            if (*seen_mask & (1u << pos)) return false;
            *seen_mask |= (uint8_t)(1u << pos);
            leaves[pos] = (ByteLeaf){ .addr = (k == 0 ? ld->a : 0),
                                      .load_v = (k == 0 ? d->a : 0), .load_excl = (k == 0 ? lexcl : false),
                                      .load_rank = lrank, .ptr_base = pb, .idx_v = iv, .off = off + (int64_t)k };
        }
        return true;
    }
    return false;
}

static bool byte_chain_intervening_write(const LirFunc *f, ReassociationInfo info,
                                         const bool *private_slots, const ByteChain *ch,
                                         uint32_t min_rank, LirVReg pb, LirVReg iv)
{
    uint32_t end_rank = ((ch->nblks - 1u) << 16) | (ch->limit0 & 0xFFFFu);
    for (uint32_t k = 0; k < ch->nblks; k++) {
        const LirBlock *bb = &f->blocks.items[ch->blks[k]];
        uint32_t base_rank = (ch->nblks - 1u - k) << 16;
        uint32_t hi = (k == 0) ? ch->limit0 : bb->insts.len;
        for (uint32_t j = 0; j < hi; j++) {
            uint32_t r = base_rank | (j & 0xFFFFu);
            if (r > min_rank && r < end_rank && byte_op_writes_mem(bb->insts.items[j].op)) {
                const LirInst *wi = &bb->insts.items[j];
                if (wi->op == LI_STORE && wi->a && info.defs[wi->a] &&
                    info.defs[wi->a]->op == LI_SLOT_ADDR &&
                    info.defs[wi->a]->slot < f->slots.len &&
                    private_slots[info.defs[wi->a]->slot]) {
                    uint32_t ws = info.defs[wi->a]->slot;
                    if (pb != (LirVReg)(0x80000000u | ws) &&
                        pb != (LirVReg)(0x40000000u | ws) &&
                        iv != (LirVReg)(0x40000000u | ws))
                        continue;
                }
                return true;
            }
        }
    }
    return false;
}

/* Combine contiguous 4-byte / 8-byte little-endian or big-endian byte loads
 * (e.g. `b[i] | (b[i+1]<<8) | ...`) into a single 32-bit/64-bit LI_LOAD
 * (+ LI_BSWAP for big-endian). Walks single-predecessor block chains so
 * bounds-check splits between consecutive byte accesses still combine safely. */
static bool combine_byte_loads_width(Arena *arena, LirFunc *f, ReassociationInfo info,
                                     const bool *private_slots, const uint32_t *single_pred,
                                     uint8_t target_ty)
{
    uint32_t nv_orig = f->nvregs;
    uint32_t nbytes = (target_ty == LT_I32) ? 4u : 8u;
    uint8_t full_mask = (uint8_t)((1u << nbytes) - 1u);
    bool rebuilt_any = false;
    typedef struct BeRewrite { uint32_t idx; LirVReg addr; } BeRewrite;
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        LirBlock *bb = &f->blocks.items[b];
        ByteChain ch = { 0 };
        uint32_t cur = b;
        while (ch.nblks < 16 && cur != UINT32_MAX) {
            ch.blks[ch.nblks++] = cur;
            cur = single_pred[cur];
        }
        Vec(BeRewrite) be_list = { 0 };
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst *in = &bb->insts.items[i];
            if (in->op != LI_OR || in->ty != target_ty) continue;
            ch.limit0 = i;
            ByteLeaf leaves[8];
            uint8_t seen = 0;
            if (!collect_byte_leaves(f, info, private_slots, &ch, in->a, 0, nbytes, leaves, &seen, true, 0) ||
                !collect_byte_leaves(f, info, private_slots, &ch, in->b, 0, nbytes, leaves, &seen, true, 0))
                continue;
            if (seen != full_mask) continue;
            LirVReg pb = leaves[0].ptr_base, iv = leaves[0].idx_v;
            bool same_base = true;
            for (uint32_t k = 1; k < nbytes; k++) {
                if (leaves[k].ptr_base != pb || leaves[k].idx_v != iv) { same_base = false; break; }
            }
            if (!same_base) continue;
            bool is_le = (leaves[0].addr != 0);
            for (uint32_t k = 1; k < nbytes && is_le; k++) {
                if (leaves[k].off != leaves[0].off + (int64_t)k) is_le = false;
            }
            bool is_be = (!is_le && leaves[nbytes - 1].addr != 0);
            for (uint32_t k = 0; k < nbytes && is_be; k++) {
                if (leaves[k].off != leaves[nbytes - 1].off + (int64_t)(nbytes - 1 - k)) is_be = false;
            }
            if (!is_le && !is_be) continue;
            uint32_t min_rank = leaves[0].load_rank;
            for (uint32_t k = 1; k < nbytes; k++) {
                if (leaves[k].load_rank < min_rank) min_rank = leaves[k].load_rank;
            }
            if (byte_chain_intervening_write(f, info, private_slots, &ch, min_rank, pb, iv)) continue;
            for (uint32_t k = 0; k < nbytes; k++) {
                LirVReg lv = leaves[k].load_v;
                if (leaves[k].load_excl && lv && info.owner[lv]) {
                    LirBlock *lb = &f->blocks.items[info.owner[lv] - 1u];
                    uint32_t pos = info.position[lv];
                    if (pos < lb->insts.len && lb->insts.items[pos].dst == lv &&
                        lb->insts.items[pos].op == LI_LOAD) {
                        LirInst *ld = &lb->insts.items[pos];
                        ld->op = LI_CONST;
                        ld->a = 0;
                        ld->b = 0;
                        ld->imm = 0;
                    }
                }
            }
            if (is_le) {
                in->op = LI_LOAD;
                in->a = leaves[0].addr;
                in->b = 0;
                in->imm = 0;
            } else {
                vec_push(arena, &be_list, ((BeRewrite){ .idx = i, .addr = leaves[nbytes - 1].addr }));
            }
        }
        if (be_list.len > 0) {
            rebuilt_any = true;
            Vec(LirInst) out = { 0 };
            uint32_t bi_idx = 0;
            for (uint32_t i = 0; i < bb->insts.len; i++) {
                LirInst in = bb->insts.items[i];
                if (bi_idx < be_list.len && be_list.items[bi_idx].idx == i) {
                    LirVReg tmp = ++f->nvregs;
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_LOAD, .ty = target_ty, .dst = tmp,
                        .a = be_list.items[bi_idx].addr,
                        .file_id = in.file_id, .line = in.line,
                    }));
                    vec_push(arena, &out, ((LirInst){
                        .op = LI_BSWAP, .ty = target_ty, .dst = in.dst,
                        .a = tmp, .file_id = in.file_id, .line = in.line,
                    }));
                    bi_idx++;
                } else {
                    vec_push(arena, &out, in);
                }
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
            for (uint32_t k = 0; k < bb->insts.len; k++) {
                LirVReg d = bb->insts.items[k].dst;
                if (d && d <= nv_orig)
                    info.position[d] = k;
            }
        }
    }
    return rebuilt_any;
}

static void combine_byte_loads(Arena *arena, LirFunc *f, ReassociationInfo info)
{
    const bool *private_slots = lir_private_scalar_slots(arena, f, info.defs);
    uint32_t nb = f->blocks.len;
    uint32_t *single_pred = arena_alloc(arena, (nb + 1) * sizeof *single_pred);
    uint8_t *pred_cnt = arena_alloc(arena, (nb + 1) * sizeof *pred_cnt);
    for (uint32_t b = 0; b < nb; b++) { single_pred[b] = UINT32_MAX; pred_cnt[b] = 0; }
    for (uint32_t b = 0; b < nb; b++) {
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_JMP && t->target < nb) {
            if (++pred_cnt[t->target] == 1) single_pred[t->target] = b;
            else single_pred[t->target] = UINT32_MAX;
        } else if (t->kind == LTERM_BR) {
            if (t->target < nb) {
                if (++pred_cnt[t->target] == 1) single_pred[t->target] = b;
                else single_pred[t->target] = UINT32_MAX;
            }
            if (t->other < nb && t->other != t->target) {
                if (++pred_cnt[t->other] == 1) single_pred[t->other] = b;
                else single_pred[t->other] = UINT32_MAX;
            }
        }
    }
    if (combine_byte_loads_width(arena, f, info, private_slots, single_pred, LT_I32)) {
        info = reassociation_info(arena, f);
        private_slots = lir_private_scalar_slots(arena, f, info.defs);
    }
    combine_byte_loads_width(arena, f, info, private_slots, single_pred, LT_I64);
}

/* These expressions can be reevaluated across a branch when memory has
 * not changed. No computation is moved across the edge. */
static bool guard_expression(uint8_t op)
{
    switch (op) {
    case LI_CONST: case LI_SLOT_ADDR: case LI_LOAD:
    case LI_ADD: case LI_SUB: case LI_MUL: case LI_ZEXT: case LI_SEXT:
    case LI_TRUNC: case LI_ICMP: case LI_AND: case LI_OR: case LI_XOR:
        return true;
    default:
        return false;
    }
}

typedef struct GuardPair { LirVReg before, after; } GuardPair;

static bool same_guard(ReassociationInfo info, LirBlockId from, uint32_t start,
                       LirBlockId to, uint32_t end, GuardPair root)
{
    Arena scratch = { 0 };
    Vec(GuardPair) pending = { 0 };
    U32Map seen = { 0 };
    vec_push(&scratch, &pending, root);
    bool same = true;
    while (pending.len && same) {
        GuardPair pair = pending.items[--pending.len];
        if (pair.before == pair.after) continue;
        uint32_t previous;
        if (u32map_get(&seen, pair.after, &previous)) {
            same = previous == pair.before;
            continue;
        }
        u32map_put(&scratch, &seen, pair.after, pair.before);
        const LirInst *a = info.defs[pair.before], *b = info.defs[pair.after];
        if (!a || !b || info.owner[pair.before] != from + 1 ||
            info.position[pair.before] < start || info.owner[pair.after] != to + 1 ||
            info.position[pair.after] >= end || !guard_expression(a->op) ||
            a->op != b->op || a->ty != b->ty || a->src_ty != b->src_ty ||
            a->cond != b->cond || a->slot != b->slot || a->imm != b->imm ||
            !!a->a != !!b->a || !!a->b != !!b->b) {
            same = false;
            break;
        }
        if (a->a) vec_push(&scratch, &pending, ((GuardPair){a->a, b->a}));
        if (a->b) vec_push(&scratch, &pending, ((GuardPair){a->b, b->b}));
    }
    arena_release(&scratch);
    return same;
}

/* A true edge proves its predicate nonzero. Recognize a reloaded tag
 * through its address expression, stopping at any intervening effect. */
static void remove_guarded_unwraps(Arena *arena, LirFunc *f)
{
    bool candidate = false;
    for (uint32_t b = 0; b < f->blocks.len && !candidate; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (uint32_t i = 0; i < bb->insts.len; i++)
            if (bb->insts.items[i].op == LI_CHECK_SOME) { candidate = true; break; }
    }
    if (!candidate) return;
    uint32_t *preds = arena_alloc(arena, f->blocks.len * sizeof *preds);
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        const LirTerm *t = &f->blocks.items[b].term;
        if (t->kind == LTERM_JMP || t->kind == LTERM_BR) preds[t->target]++;
        if (t->kind == LTERM_BR) preds[t->other]++;
    }
    ReassociationInfo info = reassociation_info(arena, f);
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        const LirTerm *t = &bb->term;
        if (t->kind != LTERM_BR || !t->target || preds[t->target] != 1) continue;
        LirBlock *child = &f->blocks.items[t->target];
        uint32_t i = 0;
        while (i < child->insts.len && guard_expression(child->insts.items[i].op)) i++;
        if (i == child->insts.len || child->insts.items[i].op != LI_CHECK_SOME) continue;
        uint32_t start = bb->insts.len;
        while (start && guard_expression(bb->insts.items[start - 1].op)) start--;
        if (same_guard(info, b, start, t->target, i, (GuardPair){t->val, child->insts.items[i].a})) {
            /* Keep instruction addresses stable while consulting info.defs. */
            child->insts.items[i].a = 0;
        }
    }
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        LirBlock *bb = &f->blocks.items[b];
        uint32_t n = 0;
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst in = bb->insts.items[i];
            if (in.op != LI_CHECK_SOME || in.a) bb->insts.items[n++] = in;
        }
        bb->insts.len = n;
    }
}

/* Group two invariant operands of an associative integer expression in
 * their defining block. Include loads of private temporaries initialized
 * there, which LICM uses to carry invariant values into a loop. */
static void simplify_integer_expressions(Arena *arena, LirFunc *f, uint32_t first_temp)
{
    ReassociationInfo info = reassociation_info(arena, f);
    fuse_constant_rotates(f, info);
    combine_byte_loads(arena, f, info);
    info = reassociation_info(arena, f);
    if (f->blocks.len < 2) return;
    if (shorten_extrema_feedback(arena, f, f->nvregs, info.defs, info.owner, info.uses))
        info = reassociation_info(arena, f);
    uint32_t nv = f->nvregs;
    size_t n = (size_t)nv + 1;
    const LirInst **defs = info.defs;
    uint32_t *owner = info.owner, *position = info.position, *uses = info.uses;
    bool candidate = false;
    for (uint32_t v = 1; v <= nv && !candidate; v++) {
        const LirInst *out = defs[v];
        if (!out || !associative_int(out)) continue;
        const LirInst *a = defs[out->a], *b = defs[out->b];
        candidate = (a && a->op == out->op && uses[out->a] == 1) ||
                    (b && b->op == out->op && uses[out->b] == 1);
    }
    if (!candidate) return;
    const bool *private = lir_private_scalar_slots(arena, f, defs);
    uint32_t *stores = arena_alloc(arena, (f->slots.len + 1) * sizeof *stores);
    memset(stores, 0, (f->slots.len + 1) * sizeof *stores);
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            const LirInst *addr = defs[in->a];
            if (in->op != LI_STORE || !addr || addr->op != LI_SLOT_ADDR ||
                addr->slot < first_temp || !private[addr->slot]) continue;
            uint32_t *value = &stores[addr->slot];
            *value = !*value && defs[in->b] && owner[in->b] == b + 1 && position[in->b] < i &&
                     defs[in->b]->ty == in->ty ? in->b : UINT32_MAX;
        }
    }
    ValueOrigin *origin = arena_alloc(arena, n * sizeof *origin);
    for (uint32_t v = 0; v <= nv; v++) {
        uint32_t src = v;
        if (defs[v] && defs[v]->op == LI_LOAD) {
            const LirInst *addr = defs[defs[v]->a];
            if (addr && addr->op == LI_SLOT_ADDR && stores[addr->slot] &&
                stores[addr->slot] != UINT32_MAX && defs[stores[addr->slot]]->ty == defs[v]->ty)
                src = stores[addr->slot];
        }
        origin[v] = (ValueOrigin){owner[src], src};
    }
    int32_t *dom = NULL;
    uint8_t *depth = NULL;
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        LirBlock *bb = &f->blocks.items[b];
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst *out = &bb->insts.items[i];
            if (!associative_int(out) || out->dst > nv || out->a > nv || out->b > nv) continue;
            LirVReg arms[] = {out->a, out->b};
            for (unsigned side = 0; side < 2; side++) {
                LirVReg v = arms[side], other = arms[1-side];
                const LirInst *inner = defs[v];
                if (!inner || uses[v] != 1 || owner[v] != b + 1 || position[v] >= i ||
                    inner->op != out->op ||
                    inner->ty != out->ty || !defs[other] || inner->a > nv || inner->b > nv) continue;
                ValueOrigin right = origin[other];
                if (right.block == b + 1 || (right.value != other &&
                    (owner[other] != b + 1 || position[other] >= i))) continue;
                LirVReg terms[] = {inner->a, inner->b};
                unsigned k = origin[terms[0]].block == right.block ? 0 : 1;
                LirVReg left = terms[k], varying = terms[1-k];
                if (!defs[left] || !defs[varying] || origin[left].block != right.block ||
                    (owner[varying] == b + 1 && position[varying] >= position[v]) ||
                    (origin[left].value != left &&
                     (owner[left] != b + 1 || position[left] >= position[v]))) continue;
                uint32_t pre = right.block - 1;
                if (!depth) depth = lir_loop_depths(arena, f, &dom, NULL);
                if (depth[pre] >= depth[b]) continue;
                int32_t d = b;
                while (d > 0 && (uint32_t)d != pre) d = dom[d];
                if (d < 0 || (uint32_t)d != pre) continue;
                LirInst combined = *out;
                combined.dst = ++f->nvregs;
                combined.a = origin[left].value;
                combined.b = right.value;
                vec_push(arena, &f->blocks.items[pre].insts, combined);
                out->a = varying;
                out->b = combined.dst;
                defs[out->dst] = NULL; /* The original expression has changed. */
                break;
            }
        }
    }
}

/* Match a single store of x or -x, allowing only direct reads from a
 * private frame slot. Both arms will execute, so all their vreg definitions
 * must be unique and all but the selected store must be side-effect free. */
typedef struct SignArm {
    LirSlotId source, dest;
    const LirInst *neg;
} SignArm;

static bool sign_arm(const LirFunc *f, const LirBlock *arm, const uint8_t *count,
                     const LirInst *const *defs, const bool *private, unsigned slots,
                     uint8_t ty, SignArm *match)
{
    if (!arm->insts.len || arm->term.kind != LTERM_JMP) return false;
    const LirInst *store = &arm->insts.items[arm->insts.len - 1];
    if (store->op != LI_STORE || store->ty != ty) return false;
    const LirInst *dest = defs[store->a];
    if (!dest || dest->op != LI_SLOT_ADDR || dest->imm || dest->slot >= slots ||
        !private[dest->slot] || f->slots.items[dest->slot].size != lir_type_size(ty)) return false;
    const LirInst *result = defs[store->b];
    if (!result) return false;
    const LirInst *neg = NULL, *load = result;
    if (result->op == LI_NEG) {
        neg = result;
        load = defs[result->a];
    } else if (result->op == LI_SUB || (result->op == LI_SUB_OVF && result->cond)) {
        const LirInst *zero = defs[result->a];
        if (!zero || zero->op != LI_CONST || zero->imm) return false;
        neg = result;
        load = defs[result->b];
    }
    if (!load || load->op != LI_LOAD || load->ty != ty || result->ty != ty) return false;
    const LirInst *src = defs[load->a];
    if (!src || src->op != LI_SLOT_ADDR || src->imm || src->slot >= slots ||
        !private[src->slot] || f->slots.items[src->slot].size != lir_type_size(ty)) return false;
    bool saw_load = false, saw_neg = false;
    for (unsigned i = 0; i + 1 < arm->insts.len; i++) {
        const LirInst *in = &arm->insts.items[i];
        if (!in->dst || count[in->dst] != 1) return false;
        if (in == load) saw_load = true;
        else if (in == neg) saw_neg = true;
        else if (in->op != LI_CONST && in->op != LI_SLOT_ADDR) return false;
    }
    *match = (SignArm){src->slot, dest->slot, neg};
    return saw_load && (!neg || saw_neg);
}

typedef struct DiamondInputs {
    const LirInst **unique;
    uint8_t *count;
    unsigned *preds;
} DiamondInputs;

static DiamondInputs diamond_inputs(Arena *arena, const LirFunc *f, unsigned extra_defs)
{
    unsigned nv = f->nvregs, nb = f->blocks.len;
    const LirInst **defs = arena_alloc(arena, ((size_t)nv + 1) * sizeof *defs);
    uint8_t *count = arena_alloc(arena, (size_t)nv + extra_defs + 1);
    unsigned *preds = arena_alloc(arena, nb * sizeof *preds);
    memset(defs, 0, ((size_t)nv + 1) * sizeof *defs);
    memset(count, 0, (size_t)nv + extra_defs + 1);
    memset(preds, 0, nb * sizeof *preds);
    for (unsigned b = 0; b < nb; b++) {
        const LirBlock *bb = &f->blocks.items[b];
        if (bb->term.kind == LTERM_JMP || bb->term.kind == LTERM_BR) preds[bb->term.target]++;
        if (bb->term.kind == LTERM_BR) preds[bb->term.other]++;
        for (unsigned i = 0; i < bb->insts.len; i++) {
            const LirInst *in = &bb->insts.items[i];
            if (in->dst && count[in->dst] < 2)
                defs[in->dst] = ++count[in->dst] == 1 ? in : NULL;
        }
    }
    return (DiamondInputs){defs, count, preds};
}

static void select_signed_negations(Arena *arena, LirFunc *f, const bool *private, unsigned slots)
{
    unsigned nb = f->blocks.len;
    DiamondInputs inputs = diamond_inputs(arena, f, 0);
    for (unsigned b = 0; b < nb; b++) {
        LirBlock *bb = &f->blocks.items[b];
        if (!bb->insts.len || bb->term.kind != LTERM_BR) continue;
        const LirInst *cmp = &bb->insts.items[bb->insts.len - 1];
        if (cmp->op != LI_ICMP || cmp->dst != bb->term.val ||
            cmp->src_ty < LT_I8 || cmp->src_ty > LT_I64) continue;
        bool swapped = cmp->cond == LC_SGT || cmp->cond == LC_SLE;
        if (!swapped && cmp->cond != LC_SLT && cmp->cond != LC_SGE) continue;
        const LirInst *zero = inputs.unique[swapped ? cmp->a : cmp->b];
        if (!zero || zero->op != LI_CONST || zero->imm) continue;
        LirVReg sign = swapped ? cmp->b : cmp->a;
        if (sign == cmp->dst || inputs.count[sign] != 1) continue;
        bool neg_true = cmp->cond == LC_SLT || cmp->cond == LC_SGT;
        unsigned n = neg_true ? bb->term.target : bb->term.other;
        unsigned p = neg_true ? bb->term.other : bb->term.target;
        if (!n || !p || p == n || p == b || n == b || inputs.preds[p] != 1 || inputs.preds[n] != 1) continue;
        LirBlock *neg = &f->blocks.items[n], *pos = &f->blocks.items[p];
        SignArm na, pa;
        uint8_t ty = cmp->src_ty;
        if (!sign_arm(f, neg, inputs.count, inputs.unique, private, slots, ty, &na) || !na.neg ||
            !sign_arm(f, pos, inputs.count, inputs.unique, private, slots, ty, &pa) || pa.neg ||
            na.source != pa.source || na.dest != pa.dest || neg->term.target != pos->term.target)
            continue;
        /* mask is zero or all ones. (x ^ mask) - mask returns x or -x.
         * Signed subtraction overflows exactly on the checked -MIN path. */
        LirVReg shift = ++f->nvregs, mask = ++f->nvregs;
        vec_push(arena, &bb->insts, ((LirInst){.op = LI_CONST, .ty = ty, .dst = shift,
            .imm = lir_type_size(ty) * 8 - 1}));
        vec_push(arena, &bb->insts, ((LirInst){.op = LI_ASHR, .ty = ty, .dst = mask,
            .a = sign, .b = shift}));
        for (unsigned i = 0; i + 1 < pos->insts.len; i++)
            vec_push(arena, &bb->insts, pos->insts.items[i]);
        for (unsigned i = 0; i < neg->insts.len; i++) {
            LirInst in = neg->insts.items[i];
            if (&neg->insts.items[i] == na.neg) {
                LirVReg value = in.op == LI_NEG ? in.a : in.b;
                LirVReg flip = ++f->nvregs;
                vec_push(arena, &bb->insts, ((LirInst){.op = LI_XOR, .ty = ty, .dst = flip,
                    .a = value, .b = mask}));
                bool checked = in.op == LI_SUB_OVF || (in.op == LI_NEG && in.cond);
                in.op = checked ? LI_SUB_OVF : LI_SUB;
                in.cond = checked;
                in.a = flip; in.b = mask;
            }
            vec_push(arena, &bb->insts, in);
        }
        /* The merged block now contains definitions beyond the snapshot. */
        inputs.preds[b] = UINT32_MAX;
        bb->term = neg->term;
        neg->term = pos->term = (LirTerm){.kind = LTERM_UNREACHABLE};
        neg->insts.len = pos->insts.len = 0;
    }
}

static bool select_pure_diamonds(Arena *arena, LirFunc *f)
{
    bool changed = false;
    unsigned n = f->blocks.len;
    /* Allow one fresh select per converted branch. */
    DiamondInputs inputs = diamond_inputs(arena, f, n);
    uint8_t *defs = inputs.count;
    unsigned *preds = inputs.preds;
    const bool *slot_ok = lir_private_scalar_slots(arena, f, inputs.unique);
    for (unsigned b = 0; b < n; b++) {
        LirBlock *bb = &f->blocks.items[b];
        if (bb->term.kind != LTERM_BR) continue;
        unsigned t = bb->term.target, e = bb->term.other;
        if (!t || !e || t == b || e == b || preds[t] != 1 || preds[e] != 1) continue;
        LirBlock *arms[] = {&f->blocks.items[t], &f->blocks.items[e]};
        LirTerm join = arms[0]->term;
        if (join.kind != LTERM_JMP || arms[1]->term.kind != LTERM_JMP ||
            join.target != arms[1]->term.target) continue;
        LirSlotId ts, es;
        unsigned cost = 0;
        if (!select_arm(f, arms[0], defs, slot_ok, f->slots.len, &cost, &ts) ||
            !select_arm(f, arms[1], defs, slot_ok, f->slots.len, &cost, &es) || ts != es) continue;
        LirInst stores[2];
        for (unsigned k = 0; k < 2; k++) stores[k] = arms[k]->insts.items[arms[k]->insts.len - 1];
        if (stores[0].ty != stores[1].ty) continue;
        for (unsigned k = 0; k < 2; k++) {
            for (unsigned i = 0; i + 1 < arms[k]->insts.len; i++)
                vec_push(arena, &bb->insts, arms[k]->insts.items[i]);
            arms[k]->insts.len = 0;
            arms[k]->term = (LirTerm){.kind = LTERM_UNREACHABLE};
        }
        unsigned arg = f->call_args.len;
        vec_push(arena, &f->call_args, bb->term.val);
        vec_push(arena, &f->call_arg_tys, (uint8_t)LT_I8);
        LirVReg value = ++f->nvregs;
        defs[value] = 1;
        vec_push(arena, &bb->insts, ((LirInst){.op = LI_SELECT, .ty = stores[0].ty,
            .dst = value, .a = stores[0].b, .b = stores[1].b, .first_arg = arg, .nargs = 1}));
        stores[0].b = value;
        vec_push(arena, &bb->insts, stores[0]);
        bb->term = join;
        /* Merging the exclusive continuation also exposes the selected value
         * to block-local register allocation and removes a redundant jump. */
        if (--preds[join.target] == 1 && join.target != b && join.target != 0) {
            LirBlock *tail = &f->blocks.items[join.target];
            for (unsigned i = 0; i < tail->insts.len; i++)
                vec_push(arena, &bb->insts, tail->insts.items[i]);
            bb->term = tail->term;
            tail->insts.len = 0;
            tail->term = (LirTerm){.kind = LTERM_UNREACHABLE};
            preds[join.target] = 0;
        }
        changed = true;
    }
    return changed;
}

/* SROA changes both the slot and virtual-register domains. Allocate and
 * rebuild all three maps from the same version of the function. */
SlotAccessInfo lir_scan_slot_accesses(Arena *arena, const LirFunc *f, bool vector_slots)
{
    uint32_t nslots = f->slots.len, nv = f->nvregs;
    bool *slot_ok = arena_alloc(arena, (nslots + 1) * sizeof *slot_ok);
    uint8_t *slot_ty = arena_alloc(arena, (nslots + 1) * sizeof *slot_ty);
    uint32_t *v_def_slot = arena_alloc(arena, (nv + 1) * sizeof *v_def_slot);
    for (uint32_t s = 0; s < nslots; s++) {
        uint32_t sz = f->slots.items[s].size;
        slot_ok[s] = (sz == 1 || sz == 2 || sz == 4 || sz == 8 || (vector_slots && sz == 16));
        slot_ty[s] = 0;
    }
    for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;

    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_SLOT_ADDR) {
                if (in->imm == 0 && in->slot < nslots) v_def_slot[in->dst] = in->slot;
                else if (in->slot < nslots) slot_ok[in->slot] = false;
            }
        }
    }
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if ((in->op == LI_LOAD || in->op == LI_STORE) && in->a && v_def_slot[in->a] != UINT32_MAX) {
                uint32_t s = v_def_slot[in->a];
                if (lir_type_size(in->ty) != f->slots.items[s].size ||
                    (slot_ty[s] && slot_ty[s] != in->ty)) slot_ok[s] = false;
                else slot_ty[s] = in->ty;
                if (in->op == LI_STORE && in->b && v_def_slot[in->b] != UINT32_MAX)
                    slot_ok[v_def_slot[in->b]] = false;
                continue;
            }
            if (in->a && v_def_slot[in->a] != UINT32_MAX) slot_ok[v_def_slot[in->a]] = false;
            if (in->b && v_def_slot[in->b] != UINT32_MAX) slot_ok[v_def_slot[in->b]] = false;
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && v_def_slot[av] != UINT32_MAX) slot_ok[v_def_slot[av]] = false;
                }
            }
        }
        if (bb->term.val && v_def_slot[bb->term.val] != UINT32_MAX)
            slot_ok[v_def_slot[bb->term.val]] = false;
    }
    return (SlotAccessInfo){slot_ok, slot_ty, v_def_slot};
}

/* A native function runs in one task, including across suspension. Reuse
 * its block pointer only where a prior lookup has already initialized it. */
static void reuse_task_local_bases(Arena *arena, LirFunc *f, const LirVReg *first, LirVReg *remap)
{
    int32_t *dom = NULL;
    if (f->blocks.len > 1) lir_loop_depths(arena, f, &dom, NULL);
    for (uint32_t b = 0; b < f->blocks.len; b++) {
        if (!first[b]) continue;
        LirVReg base = first[b];
        for (int32_t d = (int32_t)b; d > 0 && dom[d] >= 0; ) {
            d = dom[d];
            if (first[d]) base = first[d];
        }
        LirBlock *bb = &f->blocks.items[b];
        uint32_t kept = 0;
        for (uint32_t i = 0; i < bb->insts.len; i++) {
            LirInst in = bb->insts.items[i];
            if (in.op == LI_CALL && (in.cond & LCF_TASK_LOCAL_BASE) && in.dst != base)
                remap[in.dst] = base;
            else bb->insts.items[kept++] = in;
        }
        bb->insts.len = kept;
    }
}

void lir_apply_vreg_remap(LirFunc *f, LirVReg *remap, uint32_t nv)
{
    bool any = false;
    for (uint32_t v = 1; v <= nv; v++) {
        LirVReg r = remap[v];
        while (r && r <= nv && remap[r] != r) r = remap[r];
        if (r != v) {
            remap[v] = r;
            any = true;
        }
    }
    if (!any) return;
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirInst *in = &bb->insts.items[ii];
            if (in->a && in->a <= nv) in->a = remap[in->a];
            if (in->b && in->b <= nv) in->b = remap[in->b];
            if (lir_has_call_args(in->op)) {
                for (uint32_t k = 0; k < in->nargs; k++) {
                    LirVReg av = f->call_args.items[in->first_arg + k];
                    if (av && av <= nv) f->call_args.items[in->first_arg + k] = remap[av];
                }
            }
        }
        if (bb->term.val && bb->term.val <= nv) bb->term.val = remap[bb->term.val];
        if (bb->term.val2 && bb->term.val2 <= nv) bb->term.val2 = remap[bb->term.val2];
    }
}

static void opt_func(Arena *arena, LirFunc *f, LirOptStats *stats, ByteSets *sets)
{
    if (stats) stats->funcs_total++;
    uint32_t nslots = f->slots.len;
    uint32_t nv = f->nvregs;
    if (nslots == 0 || nv == 0) {
        if (stats) stats->funcs_empty_skipped++;
        return;
    }

    uint32_t first_temp_slot = (f->ret_ty != LT_VOID ? 1u : 0u);
    for (uint32_t pi = 0; pi < f->param_tys.len; pi++) {
        if (f->param_tys.items[pi] != LT_VOID) first_temp_slot++;
    }

    /* Pass 0: replace fields of non-escaping aggregate slots with scalar slots. */
    if (lir_sroa(arena, f, first_temp_slot)) {
        nslots = f->slots.len;
        nv = f->nvregs;
    }

    SlotAccessInfo access = lir_scan_slot_accesses(arena, f, true);
    bool *slot_ok = access.eligible;
    uint32_t *v_def_slot = access.address;

    /* Pass 0b: In-block dead scalar-slot store elimination (e.g. drop-flag `f = 0; f = 1; ...; f = 0`
     * with no intervening read). Runs before Pass 1b constant propagation so dead `f = 1` writes
     * don't prevent proving drop flags are always 0 and eliminating dead _kdrop_* cleanup paths! */
    {
        bool *wr_after = arena_alloc(arena, (nslots + 1) * sizeof *wr_after);
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len < 2) continue;
            memset(wr_after, 0, (nslots + 1) * sizeof *wr_after);
            bool any_del = false;
            for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD && in->a && in->a <= nv) {
                    uint32_t s = v_def_slot[in->a];
                    if (s != UINT32_MAX && slot_ok[s]) wr_after[s] = false;
                } else if (in->op == LI_STORE && in->a && in->a <= nv) {
                    uint32_t s = v_def_slot[in->a];
                    if (s != UINT32_MAX && slot_ok[s]) {
                        if (wr_after[s]) {
                            in->op = 255;
                            any_del = true;
                        } else {
                            wr_after[s] = true;
                        }
                    }
                }
            }
            if (any_del) {
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    if (bb->insts.items[ii].op != 255)
                        bb->insts.items[out_n++] = bb->insts.items[ii];
                }
                bb->insts.len = out_n;
            }
        }
    }

    /* Pass 0c: Whole-function constant scalar-slot folding + unreachable block pruning.
     * If every reachable LI_STORE to a non-param scalar slot_ok[s] writes the exact same
     * LI_CONST value K (e.g. drop flags after Pass 0b deletes overwritten `f = 1` writes),
     * fold every LI_LOAD(s) to LI_CONST(K), delete all stores to s, fold constant LTERM_BR,
     * and clear unreachable blocks so Pass 2 sees un-escaped temp aggregates! */
    {
        bool *c0_is = arena_alloc(arena, (nv + 1) * sizeof *c0_is);
        uint64_t *c0_val = arena_alloc(arena, (nv + 1) * sizeof *c0_val);
        uint8_t *sc_st = arena_alloc(arena, (nslots + 1) * sizeof *sc_st);
        uint64_t *sc_val = arena_alloc(arena, (nslots + 1) * sizeof *sc_val);
        bool *reach0 = arena_alloc(arena, (f->blocks.len + 1) * sizeof *reach0);
        uint32_t *q0 = arena_alloc(arena, (f->blocks.len + 1) * sizeof *q0);
        for (int c0_iter = 0; c0_iter < 3; c0_iter++) {
            memset(c0_is, 0, (nv + 1) * sizeof *c0_is);
            memset(sc_st, 0, (nslots + 1) * sizeof *sc_st);
            for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                        c0_is[in->dst] = true; c0_val[in->dst] = in->imm;
                    }
                }
            }
            for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE && in->a && in->a <= nv) {
                        uint32_t s = v_def_slot[in->a];
                        if (s == UINT32_MAX || s < first_temp_slot || !slot_ok[s]) continue;
                        if (in->b && in->b <= nv && c0_is[in->b]) {
                            uint64_t v = c0_val[in->b];
                            if (in->ty == LT_I8) v &= 0xFFu;
                            else if (in->ty == LT_I16) v &= 0xFFFFu;
                            else if (in->ty == LT_I32) v &= 0xFFFFFFFFu;
                            if (sc_st[s] == 0) { sc_st[s] = 1; sc_val[s] = v; }
                            else if (sc_st[s] == 1 && sc_val[s] != v) sc_st[s] = 2;
                        } else {
                            sc_st[s] = 2;
                        }
                    }
                }
            }
            bool any_c0 = false;
            for (uint32_t s = first_temp_slot; s < nslots; s++) {
                if (sc_st[s] == 1) { any_c0 = true; break; }
            }
            if (!any_c0) break;
            bool any_br0 = false;
            for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.op == LI_LOAD && in.a && in.a <= nv) {
                        uint32_t s = v_def_slot[in.a];
                        if (s != UINT32_MAX && s >= first_temp_slot && sc_st[s] == 1) {
                            in.op = LI_CONST; in.a = 0; in.b = 0; in.imm = sc_val[s];
                            if (in.dst && in.dst <= nv) { c0_is[in.dst] = true; c0_val[in.dst] = sc_val[s]; }
                        }
                    } else if (in.op == LI_STORE && in.a && in.a <= nv) {
                        uint32_t s = v_def_slot[in.a];
                        if (s != UINT32_MAX && s >= first_temp_slot && sc_st[s] == 1) continue;
                    } else if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot >= first_temp_slot &&
                               in.slot < nslots && sc_st[in.slot] == 1) {
                        continue;
                    }
                    bb->insts.items[out_n++] = in;
                }
                bb->insts.len = out_n;
                if (bb->term.kind == LTERM_BR && bb->term.val && bb->term.val <= nv && c0_is[bb->term.val]) {
                    bb->term.target = c0_val[bb->term.val] ? bb->term.target : bb->term.other;
                    bb->term.other = 0; bb->term.val = 0; bb->term.kind = LTERM_JMP;
                    any_br0 = true;
                }
            }
            if (!any_br0) break;
            /* Clear unreachable blocks so dead _kdrop_* cleanup paths don't block Pass 2. */
            memset(reach0, 0, f->blocks.len * sizeof *reach0);
            uint32_t qh = 0, qt = 0;
            reach0[0] = true; q0[qt++] = 0;
            while (qh < qt) {
                const LirTerm *t = &f->blocks.items[q0[qh++]].term;
                if ((t->kind == LTERM_JMP || t->kind == LTERM_BR) && t->target < f->blocks.len && !reach0[t->target]) {
                    reach0[t->target] = true; q0[qt++] = t->target;
                }
                if (t->kind == LTERM_BR && t->other < f->blocks.len && !reach0[t->other]) {
                    reach0[t->other] = true; q0[qt++] = t->other;
                }
            }
            for (uint32_t bi = 1; bi < f->blocks.len; bi++) {
                if (!reach0[bi]) {
                    f->blocks.items[bi].insts.len = 0;
                    f->blocks.items[bi].term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                }
            }
        }
    }

    /* Compute predecessor counts / sole predecessors (used by Pass 1c and Pass 4b). */
    uint32_t nb = f->blocks.len;
    uint32_t *pred_cnt = arena_alloc(arena, (nb + 1) * sizeof *pred_cnt);
    uint32_t *sole_pred = arena_alloc(arena, (nb + 1) * sizeof *sole_pred);
    memset(pred_cnt, 0, (nb + 1) * sizeof *pred_cnt);
    for (uint32_t bi = 0; bi < nb; bi++) sole_pred[bi] = UINT32_MAX;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const LirTerm *t = &f->blocks.items[bi].term;
        if (t->kind == LTERM_JMP && t->target < nb) {
            pred_cnt[t->target]++; sole_pred[t->target] = bi;
        } else if (t->kind == LTERM_BR) {
            if (t->target < nb) { pred_cnt[t->target]++; sole_pred[t->target] = bi; }
            if (t->other < nb) { pred_cnt[t->other]++; sole_pred[t->other] = bi; }
        }
    }

    /* Check which non-param slots are never loaded before being stored within a block
     * (cross-block scalar propagation is handled by `lir_scalar_ssa_opt`). */
    bool *live_across = arena_alloc(arena, (nslots + 1) * sizeof *live_across);
    memset(live_across, 0, (nslots + 1) * sizeof *live_across);
    for (uint32_t s = 0; s < first_temp_slot && s < nslots; s++) live_across[s] = true;
    LirVReg *first_task_local = NULL;
    unsigned task_local_calls = 0;
    bool *written_in_bb = arena_alloc(arena, (nslots + 1) * sizeof *written_in_bb);
    for (uint32_t bi = 0; bi < nb; bi++) {
        memset(written_in_bb, 0, (nslots + 1) * sizeof *written_in_bb);
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_CALL && (in->cond & LCF_TASK_LOCAL_BASE)) {
                if (!first_task_local) {
                    first_task_local = arena_alloc(arena, nb * sizeof *first_task_local);
                    memset(first_task_local, 0, nb * sizeof *first_task_local);
                }
                if (!first_task_local[bi]) first_task_local[bi] = in->dst;
                task_local_calls++;
            }
            if (in->op == LI_LOAD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                uint32_t s = v_def_slot[in->a];
                if (!written_in_bb[s]) live_across[s] = true;
            } else if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX) {
                written_in_bb[v_def_slot[in->a]] = true;
            }
        }
    }

    /* Forward loads from known stores (within blocks) and fold constant arithmetic. */
    bool *c_is2 = arena_alloc(arena, (nv + 1) * sizeof *c_is2);
    uint64_t *c_val2 = arena_alloc(arena, (nv + 1) * sizeof *c_val2);
    memset(c_is2, 0, (nv + 1) * sizeof *c_is2);
    LirVReg *v_add_l2 = arena_alloc(arena, (nv + 1) * sizeof *v_add_l2);
    LirVReg *v_add_r2 = arena_alloc(arena, (nv + 1) * sizeof *v_add_r2);
    memset(v_add_l2, 0, (nv + 1) * sizeof *v_add_l2);
    memset(v_add_r2, 0, (nv + 1) * sizeof *v_add_r2);
    LirVReg *v_remap = arena_alloc(arena, (nv + 1) * sizeof *v_remap);
    for (uint32_t v = 0; v <= nv; v++) v_remap[v] = v;
    if (task_local_calls > 1)
        reuse_task_local_bases(arena, f, first_task_local, v_remap);
    LirVReg *cur_val = arena_alloc(arena, (nslots + 1) * sizeof *cur_val);

    for (uint32_t bi = 0; bi < nb; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        memset(cur_val, 0, (nslots + 1) * sizeof *cur_val);
        uint32_t out_n = 0;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            LirInst in = bb->insts.items[ii];
            if (in.a) in.a = v_remap[in.a];
            if (in.b) in.b = v_remap[in.b];
            if (lir_has_call_args(in.op)) {
                for (uint32_t k = 0; k < in.nargs; k++) {
                    LirVReg av = f->call_args.items[in.first_arg + k];
                    if (av) f->call_args.items[in.first_arg + k] = v_remap[av];
                }
            }
            /* Fold constant arithmetic (e.g. `for (_ in 0..256)` computes `256 - 1` -> `255`)
             * and identity arithmetic (`x * 1 -> x`, `x + 0 -> x`, `x - 0 -> x`, `x << 0 -> x`). */
            if (in.dst && in.a && in.b && (in.ty == LT_I64 || in.ty == LT_I32 || in.ty == LT_PTR)) {
                if (in.op == LI_MUL && (in.ty == LT_I64 || in.ty == LT_I32)) {
                    if (c_is2[in.b] && c_val2[in.b] == 1) { v_remap[in.dst] = in.a; continue; }
                    if (c_is2[in.a] && c_val2[in.a] == 1) { v_remap[in.dst] = in.b; continue; }
                } else if (in.op == LI_ADD) {
                    if (c_is2[in.b] && c_val2[in.b] == 0) { v_remap[in.dst] = in.a; continue; }
                    if (in.ty != LT_PTR && c_is2[in.a] && c_val2[in.a] == 0) { v_remap[in.dst] = in.b; continue; }
                } else if (in.op == LI_ADD_OVF && (in.ty == LT_I64 || in.ty == LT_I32)) {
                    if (c_is2[in.b] && c_val2[in.b] == 0) { v_remap[in.dst] = in.a; continue; }
                    if (c_is2[in.a] && c_val2[in.a] == 0) { v_remap[in.dst] = in.b; continue; }
                } else if ((in.op == LI_SUB || in.op == LI_SUB_OVF) && (in.ty == LT_I64 || in.ty == LT_I32)) {
                    if (c_is2[in.b] && c_val2[in.b] == 0) { v_remap[in.dst] = in.a; continue; }
                    if (in.op == LI_SUB && in.ty == LT_I64) {
                        if (v_add_l2[in.a] && v_add_l2[in.a] == in.b) { v_remap[in.dst] = v_add_r2[in.a]; continue; }
                        if (v_add_r2[in.a] && v_add_r2[in.a] == in.b) { v_remap[in.dst] = v_add_l2[in.a]; continue; }
                    }
                } else if ((in.op == LI_SHL || in.op == LI_LSHR || in.op == LI_ASHR) &&
                           (in.ty == LT_I64 || in.ty == LT_I32)) {
                    if (c_is2[in.b] && c_val2[in.b] == 0) { v_remap[in.dst] = in.a; continue; }
                }
            }
            if (in.dst && in.a && in.b && c_is2[in.a] && c_is2[in.b] &&
                (in.ty == LT_I64 || in.ty == LT_I32)) {
                uint64_t va = c_val2[in.a], vb = c_val2[in.b], vr = 0;
                bool folded = false;
                if (in.op == LI_ADD || (in.op == LI_ADD_OVF && !in.cond && in.ty == LT_I64 && va <= UINT64_MAX - vb)) {
                    vr = va + vb; folded = true;
                } else if (in.op == LI_SUB || (in.op == LI_SUB_OVF && !in.cond && in.ty == LT_I64 && va >= vb)) {
                    vr = va - vb; folded = true;
                } else if (in.op == LI_SUB_OVF && in.cond && in.ty == LT_I64 &&
                           (int64_t)va >= 0 && (int64_t)vb >= 0 && va >= vb) {
                    vr = va - vb; folded = true;
                }
                if (folded) {
                    if (in.ty == LT_I32) vr &= 0xFFFFFFFFu;
                    in.op = LI_CONST; in.a = 0; in.b = 0; in.imm = vr;
                }
            }
            if (in.op == LI_CONST && in.dst) {
                c_is2[in.dst] = true;
                c_val2[in.dst] = in.imm;
            }
            if ((in.op == LI_ADD || in.op == LI_ADD_OVF) && in.dst && in.ty == LT_I64) {
                v_add_l2[in.dst] = in.a;
                v_add_r2[in.dst] = in.b;
            }
            if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot < nslots && slot_ok[in.slot] && !live_across[in.slot]) {
                continue; /* dead temp slot addr */
            }
            if (in.op == LI_STORE && in.a && v_def_slot[in.a] != UINT32_MAX && slot_ok[v_def_slot[in.a]]) {
                uint32_t s = v_def_slot[in.a];
                cur_val[s] = in.b;
                if (!live_across[s])
                    continue; /* dead temp store! */
                bb->insts.items[out_n++] = in;
                continue;
            }
            if (in.op == LI_LOAD && in.a && v_def_slot[in.a] != UINT32_MAX && slot_ok[v_def_slot[in.a]]) {
                uint32_t s = v_def_slot[in.a];
                if (cur_val[s]) {
                    v_remap[in.dst] = cur_val[s];
                    continue; /* forwarded load! */
                }
                cur_val[s] = in.dst;
            }
            bb->insts.items[out_n++] = in;
        }
        bb->insts.len = out_n;
        if (bb->term.val) bb->term.val = v_remap[bb->term.val];
        if (bb->term.val2) bb->term.val2 = v_remap[bb->term.val2];
    }
    lir_apply_vreg_remap(f, v_remap, nv);

    /* Pass 1e: In-block Value Numbering / Redundant Load Elimination & Store-to-Load Forwarding
     * for heap/struct field accesses (`[base + off]`) and field address CSE (`base + const_off`). */
    {
        typedef struct MemEnt { LirVReg base; uint64_t off; uint8_t ty; LirVReg val; } MemEnt;
        typedef struct AddEnt { LirVReg base; uint64_t off; LirVReg dst; } AddEnt;
        LirVReg *v_abase = arena_alloc(arena, (nv + 1) * sizeof *v_abase);
        uint64_t *v_aoff = arena_alloc(arena, (nv + 1) * sizeof *v_aoff);
        LirVReg *v_cse = arena_alloc(arena, (nv + 1) * sizeof *v_cse);
        for (uint32_t v = 0; v <= nv; v++) { v_abase[v] = 0; v_aoff[v] = 0; v_cse[v] = v; }

        for (uint32_t bi = 0; bi < nb; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len == 0) continue;
            MemEnt mcache[16];
            uint32_t nm = 0;
            AddEnt acache[16];
            uint32_t na = 0;
            uint32_t out_n = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.a) in.a = v_cse[in.a];
                if (in.b) in.b = v_cse[in.b];
                if (lir_has_call_args(in.op)) {
                    for (uint32_t k = 0; k < in.nargs; k++) {
                        LirVReg av = f->call_args.items[in.first_arg + k];
                        if (av) f->call_args.items[in.first_arg + k] = v_cse[av];
                    }
                }
                if (in.op == LI_ADD && in.dst && in.a && in.b && c_is2[in.b] &&
                    (in.ty == LT_PTR || in.ty == LT_I64)) {
                    LirVReg base = v_abase[in.a] ? v_abase[in.a] : in.a;
                    uint64_t off = (v_abase[in.a] ? v_aoff[in.a] : 0) + c_val2[in.b];
                    bool hit = false;
                    for (uint32_t k = 0; k < na; k++) {
                        if (acache[k].base == base && acache[k].off == off) {
                            v_cse[in.dst] = acache[k].dst;
                            hit = true;
                            break;
                        }
                    }
                    if (hit) continue;
                    v_abase[in.dst] = base;
                    v_aoff[in.dst] = off;
                    if (na < 16) acache[na++] = (AddEnt){ .base = base, .off = off, .dst = in.dst };
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (in.op == LI_LOAD && in.dst && in.a &&
                    (v_def_slot[in.a] == UINT32_MAX || !slot_ok[v_def_slot[in.a]])) {
                    LirVReg base = v_abase[in.a] ? v_abase[in.a] : in.a;
                    uint64_t off = v_abase[in.a] ? v_aoff[in.a] : 0;
                    bool hit = false;
                    for (uint32_t k = 0; k < nm; k++) {
                        if (mcache[k].base == base && mcache[k].off == off && mcache[k].ty == in.ty) {
                            v_cse[in.dst] = mcache[k].val;
                            hit = true;
                            break;
                        }
                    }
                    if (hit) continue;
                    if (nm < 16) mcache[nm++] = (MemEnt){ .base = base, .off = off, .ty = in.ty, .val = in.dst };
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (in.op == LI_STORE && in.a) {
                    if (v_def_slot[in.a] == UINT32_MAX || !slot_ok[v_def_slot[in.a]]) {
                        nm = 0; /* pointer store may alias heap/struct loads */
                        if (in.b && (in.ty == LT_I64 || in.ty == LT_PTR)) {
                            LirVReg base = v_abase[in.a] ? v_abase[in.a] : in.a;
                            uint64_t off = v_abase[in.a] ? v_aoff[in.a] : 0;
                            mcache[nm++] = (MemEnt){ .base = base, .off = off, .ty = in.ty, .val = in.b };
                        }
                    }
                    bb->insts.items[out_n++] = in;
                    continue;
                }
                if (in.op == LI_CALL || in.op == LI_CALL_INDIRECT ||
                    in.op == LI_MEMCPY || in.op == LI_MEMZERO || in.op == LI_V16_BINOP) {
                    nm = 0;
                }
                bb->insts.items[out_n++] = in;
            }
            bb->insts.len = out_n;
            if (bb->term.val) bb->term.val = v_cse[bb->term.val];
            if (bb->term.val2) bb->term.val2 = v_cse[bb->term.val2];
        }
        lir_apply_vreg_remap(f, v_cse, nv);
    }

    /* Pass 1b: Single-write constant slot propagation (eliminates loop-invariant stack loads
     * of `for (0..256)` bound `255`, step `1`, and inlined constant args like `DFA_UNKNOWN = 0`!). */
    {
        uint32_t *st_cnt = arena_alloc(arena, (nslots + 1) * sizeof *st_cnt);
        uint64_t *st_val = arena_alloc(arena, (nslots + 1) * sizeof *st_val);
        bool *st_is_c = arena_alloc(arena, (nslots + 1) * sizeof *st_is_c);
        memset(st_cnt, 0, (nslots + 1) * sizeof *st_cnt);
        memset(st_is_c, 0, (nslots + 1) * sizeof *st_is_c);
        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    uint32_t s = v_def_slot[in->a];
                    if (s >= first_temp_slot && slot_ok[s]) {
                        st_cnt[s]++;
                        if (st_cnt[s] == 1 && in->b && c_is2[in->b]) {
                            uint64_t v = c_val2[in->b];
                            if (in->ty == LT_I8) v &= 0xFFu;
                            else if (in->ty == LT_I16) v &= 0xFFFFu;
                            else if (in->ty == LT_I32) v &= 0xFFFFFFFFu;
                            st_val[s] = v;
                            st_is_c[s] = true;
                        } else {
                            st_is_c[s] = false;
                        }
                    }
                }
            }
        }
        bool any_cs = false;
        for (uint32_t s = first_temp_slot; s < nslots; s++) {
            if (slot_ok[s] && st_cnt[s] == 1 && st_is_c[s]) { any_cs = true; break; }
        }
        if (any_cs) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot >= first_temp_slot &&
                        in.slot < nslots && slot_ok[in.slot] && st_cnt[in.slot] == 1 && st_is_c[in.slot])
                        continue;
                    if (in.op == LI_STORE && in.a && v_def_slot[in.a] != UINT32_MAX) {
                        uint32_t s = v_def_slot[in.a];
                        if (s >= first_temp_slot && slot_ok[s] && st_cnt[s] == 1 && st_is_c[s])
                            continue;
                    }
                    if (in.op == LI_LOAD && in.a && v_def_slot[in.a] != UINT32_MAX) {
                        uint32_t s = v_def_slot[in.a];
                        if (s >= first_temp_slot && slot_ok[s] && st_cnt[s] == 1 && st_is_c[s]) {
                            in.op = LI_CONST; in.a = 0; in.b = 0; in.imm = st_val[s];
                            c_is2[in.dst] = true; c_val2[in.dst] = st_val[s];
                        }
                    }
                    bb->insts.items[out_n++] = in;
                }
                bb->insts.len = out_n;
            }
        }
    }

    /* Pass 1c: Bounded loop counter overflow elimination (`while (i < n) { i += 1; }`).
     * If a loop header checks `i < limit` (signed or unsigned) and branches to a single-pred
     * body block, `i + 1` in the body cannot overflow -> rewrite LI_ADD_OVF to LI_ADD! */
    for (uint32_t bi = 0; bi < nb; bi++) {
        const LirBlock *hb = &f->blocks.items[bi];
        if (hb->term.kind != LTERM_BR || hb->insts.len == 0) continue;
        const LirInst *cmp = &hb->insts.items[hb->insts.len - 1];
        if (cmp->op != LI_ICMP || cmp->dst != hb->term.val) continue;
        LirBlockId body_id = UINT32_MAX;
        uint8_t sgn_cond = 2;
        if (cmp->cond == LC_SLT || cmp->cond == LC_ULT) {
            body_id = hb->term.target;
            sgn_cond = (cmp->cond == LC_SLT) ? 1 : 0;
        } else if (cmp->cond == LC_SGE || cmp->cond == LC_UGE) {
            body_id = hb->term.other;
            sgn_cond = (cmp->cond == LC_SGE) ? 1 : 0;
        }
        if (body_id >= nb || pred_cnt[body_id] != 1) continue;
        bool is_ult_bound = ((cmp->cond == LC_ULT || cmp->cond == LC_UGE) && cmp->src_ty == LT_I64);
        /* Find which slot `cmp->a` (and optionally `cmp->b`) was loaded from in `hb`. */
        uint32_t idx_slot = UINT32_MAX, lim_slot = UINT32_MAX;
        bool lim_is_c = (is_ult_bound && cmp->b && c_is2[cmp->b]);
        uint64_t lim_val = lim_is_c ? c_val2[cmp->b] : 0;
        for (uint32_t ii = 0; ii < hb->insts.len; ii++) {
            const LirInst *in = &hb->insts.items[ii];
            if (in->op == LI_LOAD && in->a && v_def_slot[in->a] != UINT32_MAX &&
                slot_ok[v_def_slot[in->a]]) {
                if (in->dst == cmp->a) idx_slot = v_def_slot[in->a];
                if (is_ult_bound && in->dst == cmp->b) lim_slot = v_def_slot[in->a];
            }
        }
        if (idx_slot == UINT32_MAX) continue;
        /* Walk single-predecessor blocks dominated by body_id (e.g. after `if (d > 9) break`)
         * while idx_slot is unmodified: `idx + 1` cannot overflow, and any LI_CHECK_BOUNDS(idx, lim)
         * matching the header's `idx < lim` check is guaranteed in-bounds -> delete it! */
        LirBlockId q_blk[8];
        uint32_t q_head = 0, q_tail = 0;
        q_blk[q_tail++] = body_id;
        while (q_head < q_tail) {
            LirBlockId cur_id = q_blk[q_head++];
            LirBlock *body = &f->blocks.items[cur_id];
            LirVReg body_i = 0, body_lim = 0;
            bool modified = false, lim_mod = false, any_del = false;
            for (uint32_t ii = 0; ii < body->insts.len; ii++) {
                LirInst *in = &body->insts.items[ii];
                if (in->op == LI_LOAD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    if (v_def_slot[in->a] == idx_slot) body_i = in->dst;
                    else if (lim_slot != UINT32_MAX && v_def_slot[in->a] == lim_slot) body_lim = in->dst;
                } else if (in->op == LI_STORE && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    if (v_def_slot[in->a] == idx_slot) { modified = true; break; }
                    if (lim_slot != UINT32_MAX && v_def_slot[in->a] == lim_slot) lim_mod = true;
                } else if (in->op == LI_ADD_OVF && in->cond == sgn_cond && in->ty == cmp->src_ty &&
                           in->a == body_i && body_i != 0 && in->b && c_is2[in->b] && c_val2[in->b] == 1) {
                    in->op = LI_ADD;
                    in->cond = 0;
                } else if (in->op == LI_CHECK_BOUNDS && is_ult_bound && !lim_mod &&
                           in->a == body_i && body_i != 0 &&
                           ((lim_slot != UINT32_MAX && in->b == body_lim && body_lim != 0) ||
                            (lim_is_c && in->b && c_is2[in->b] && c_val2[in->b] >= lim_val))) {
                    in->op = 255;
                    any_del = true;
                }
            }
            if (any_del) {
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < body->insts.len; ii++) {
                    if (body->insts.items[ii].op != 255)
                        body->insts.items[out_n++] = body->insts.items[ii];
                }
                body->insts.len = out_n;
            }
            if (!modified && !lim_mod) {
                const LirTerm *bt = &body->term;
                if (bt->kind == LTERM_JMP && bt->target < nb &&
                    pred_cnt[bt->target] == 1 && sole_pred[bt->target] == cur_id && q_tail < 8) {
                    q_blk[q_tail++] = bt->target;
                } else if (bt->kind == LTERM_BR) {
                    if (bt->target < nb && pred_cnt[bt->target] == 1 && sole_pred[bt->target] == cur_id && q_tail < 8)
                        q_blk[q_tail++] = bt->target;
                    if (bt->other < nb && bt->other != bt->target &&
                        pred_cnt[bt->other] == 1 && sole_pred[bt->other] == cur_id && q_tail < 8)
                        q_blk[q_tail++] = bt->other;
                }
            }
        }
    }

    /* Pass 2: Read-only aggregate copy forwarding & dead temp-copy elimination.
     * Eliminates KIR's `_tmp = copy x; ...read _tmp... / kf_foo(move _tmp)` 208B/48B/24B memcpys,
     * including copies feeding inlined List.len / str.len loads and NEON SIMD ops! */
    bool *agg_bad = arena_alloc(arena, (nslots + 1) * sizeof *agg_bad);
    uint32_t *agg_mc = arena_alloc(arena, (nslots + 1) * sizeof *agg_mc);
    uint32_t *agg_use_bb = arena_alloc(arena, (nslots + 1) * sizeof *agg_use_bb);
    uint32_t *v_add_slot = arena_alloc(arena, (nv + 1) * sizeof *v_add_slot);
    LirVReg *mc_src = arena_alloc(arena, (nslots + 1) * sizeof *mc_src);
    bool *slot_ok_fwd = arena_alloc(arena, (nslots + 1) * sizeof *slot_ok_fwd);

    for (int pass2_iter = 0; pass2_iter < 3; pass2_iter++) {
        memset(agg_bad, 0, (nslots + 1) * sizeof *agg_bad);
        memset(agg_mc, 0, (nslots + 1) * sizeof *agg_mc);
        for (uint32_t s = 0; s <= nslots; s++) agg_use_bb[s] = UINT32_MAX;
        for (uint32_t s = 0; s < first_temp_slot && s < nslots; s++) agg_bad[s] = true;
        for (uint32_t v = 0; v <= nv; v++) { v_def_slot[v] = UINT32_MAX; v_add_slot[v] = UINT32_MAX; }

        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR) {
                    if (in->imm == 0 && in->slot < nslots) {
                        v_def_slot[in->dst] = in->slot;
                        if (agg_use_bb[in->slot] == UINT32_MAX) agg_use_bb[in->slot] = bi;
                        else if (agg_use_bb[in->slot] != bi) agg_bad[in->slot] = true;
                    } else if (in->slot < nslots) {
                        agg_bad[in->slot] = true;
                    }
                } else if (in->op == LI_ADD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    /* Track derived field pointers (&tmp + off); only allowed if exclusively read via LI_LOAD. */
                    v_add_slot[in->dst] = v_def_slot[in->a];
                }
            }
        }
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_MEMCPY) {
                    if (in->a && v_def_slot[in->a] != UINT32_MAX) agg_mc[v_def_slot[in->a]]++;
                    if (in->a && v_add_slot[in->a] != UINT32_MAX) agg_bad[v_add_slot[in->a]] = true;
                    /* Source `in->b` is only read by LI_MEMCPY, so if it's a temp copy too, allow chaining! */
                    if (in->b && v_add_slot[in->b] != UINT32_MAX) agg_bad[v_add_slot[in->b]] = true;
                    continue;
                }
                if (in->op == LI_LOAD) {
                    /* Read-only load from &tmp or (&tmp + off) is safe! */
                    continue;
                }
                if (in->op == LI_V16_ANY || in->op == LI_V16_ALL || in->op == LI_V16_BITMASK) {
                    /* Read-only NEON reduction on `in->a` is safe! */
                    if (in->a && v_add_slot[in->a] != UINT32_MAX) agg_bad[v_add_slot[in->a]] = true;
                    continue;
                }
                if (in->op == LI_V16_BINOP || in->op == LI_VF_BINOP) {
                    /* Writes `in->a`, reads `in->b` and (when src_ty==0) `call_args[0]`. */
                    if (in->a && v_def_slot[in->a] != UINT32_MAX) agg_bad[v_def_slot[in->a]] = true;
                    if (in->a && v_add_slot[in->a] != UINT32_MAX) agg_bad[v_add_slot[in->a]] = true;
                    if (in->b && v_add_slot[in->b] != UINT32_MAX) agg_bad[v_add_slot[in->b]] = true;
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && v_add_slot[av] != UINT32_MAX) agg_bad[v_add_slot[av]] = true;
                    }
                    continue;
                }
                if (in->op == LI_ADD && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    /* Already tracked in v_add_slot; check in->b isn't a temp addr. */
                    if (in->b && v_def_slot[in->b] != UINT32_MAX) agg_bad[v_def_slot[in->b]] = true;
                    if (in->b && v_add_slot[in->b] != UINT32_MAX) agg_bad[v_add_slot[in->b]] = true;
                    continue;
                }
                if (in->a && v_def_slot[in->a] != UINT32_MAX) agg_bad[v_def_slot[in->a]] = true;
                if (in->b && v_def_slot[in->b] != UINT32_MAX) agg_bad[v_def_slot[in->b]] = true;
                if (in->a && v_add_slot[in->a] != UINT32_MAX) agg_bad[v_add_slot[in->a]] = true;
                if (in->b && v_add_slot[in->b] != UINT32_MAX) agg_bad[v_add_slot[in->b]] = true;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && v_def_slot[av] != UINT32_MAX) agg_bad[v_def_slot[av]] = true;
                        if (av && v_add_slot[av] != UINT32_MAX) agg_bad[v_add_slot[av]] = true;
                    }
                }
            }
            if (bb->term.val && v_def_slot[bb->term.val] != UINT32_MAX) agg_bad[v_def_slot[bb->term.val]] = true;
            if (bb->term.val && v_add_slot[bb->term.val] != UINT32_MAX) agg_bad[v_add_slot[bb->term.val]] = true;
        }

        /* Check within each block that every use of a candidate slot occurs after its LI_MEMCPY
         * and before any intervening clobber of its source. */
        for (uint32_t s = 0; s < nslots; s++) slot_ok_fwd[s] = (!agg_bad[s] && agg_mc[s] == 1);

        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len == 0) continue;
            memset(mc_src, 0, (nslots + 1) * sizeof *mc_src);
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_MEMCPY && in->a && v_def_slot[in->a] != UINT32_MAX) {
                    uint32_t dst_s = v_def_slot[in->a];
                    /* Check if source is itself a candidate slot not yet written. */
                    if (in->b && v_def_slot[in->b] != UINT32_MAX) {
                        uint32_t src_s = v_def_slot[in->b];
                        if (slot_ok_fwd[src_s] && !mc_src[src_s]) slot_ok_fwd[src_s] = false;
                    }
                    /* Writing to local slot dst_s only invalidates entries whose source is dst_s. */
                    for (uint32_t s = 0; s < nslots; s++) {
                        if (mc_src[s] && v_def_slot[mc_src[s]] == dst_s) mc_src[s] = 0;
                    }
                    if (slot_ok_fwd[dst_s]) {
                        LirVReg src = in->b;
                        if (src && v_def_slot[src] != UINT32_MAX && slot_ok_fwd[v_def_slot[src]] && mc_src[v_def_slot[src]])
                            src = mc_src[v_def_slot[src]];
                        mc_src[dst_s] = src;
                    }
                    continue;
                }
                /* Check uses of candidate slots (or derived pointers): if mc_src[s] == 0, abort forwarding s! */
                if (in->a) {
                    uint32_t s = v_def_slot[in->a] != UINT32_MAX ? v_def_slot[in->a] : v_add_slot[in->a];
                    if (s != UINT32_MAX && slot_ok_fwd[s] && !mc_src[s]) slot_ok_fwd[s] = false;
                }
                if (in->b) {
                    uint32_t s = v_def_slot[in->b] != UINT32_MAX ? v_def_slot[in->b] : v_add_slot[in->b];
                    if (s != UINT32_MAX && slot_ok_fwd[s] && !mc_src[s]) slot_ok_fwd[s] = false;
                }
                if (in->op == LI_V16_BINOP || in->op == LI_VF_BINOP) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && v_def_slot[av] != UINT32_MAX) {
                            uint32_t s = v_def_slot[av];
                            if (slot_ok_fwd[s] && !mc_src[s]) slot_ok_fwd[s] = false;
                        }
                    }
                    uint32_t dst_s = in->a ? v_def_slot[in->a] : UINT32_MAX;
                    if (dst_s != UINT32_MAX) {
                        for (uint32_t s = 0; s < nslots; s++) {
                            if (mc_src[s] && v_def_slot[mc_src[s]] == dst_s) mc_src[s] = 0;
                        }
                    } else {
                        memset(mc_src, 0, (nslots + 1) * sizeof *mc_src);
                    }
                    continue;
                }
                if (in->op == LI_STORE) {
                    uint32_t ds = (in->a && in->a <= nv) ? v_def_slot[in->a] : UINT32_MAX;
                    if (ds != UINT32_MAX && slot_ok[ds]) {
                        for (uint32_t s = 0; s < nslots; s++) {
                            if (mc_src[s] && v_def_slot[mc_src[s]] == ds) mc_src[s] = 0;
                        }
                    } else {
                        memset(mc_src, 0, (nslots + 1) * sizeof *mc_src);
                    }
                } else if (in->op == LI_MEMCPY || in->op == LI_MEMZERO ||
                           in->op == LI_CALL || in->op == LI_CALL_INDIRECT) {
                    memset(mc_src, 0, (nslots + 1) * sizeof *mc_src);
                }
            }
        }

        /* Perform forwarding: replace all uses of &s with mc_src[s] and delete LI_MEMCPY & LI_SLOT_ADDR(s). */
        bool any_changed = false;
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len == 0) continue;
            memset(mc_src, 0, (nslots + 1) * sizeof *mc_src);
            bool any = false;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_MEMCPY && in->a && v_def_slot[in->a] != UINT32_MAX && slot_ok_fwd[v_def_slot[in->a]]) {
                    LirVReg src = in->b;
                    if (src && v_def_slot[src] != UINT32_MAX && slot_ok_fwd[v_def_slot[src]] && mc_src[v_def_slot[src]])
                        src = mc_src[v_def_slot[src]];
                    mc_src[v_def_slot[in->a]] = src;
                    any = true;
                }
            }
            if (!any) continue;
            any_changed = true;
            uint32_t out_n = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot < nslots && slot_ok_fwd[in.slot])
                    continue;
                if (in.op == LI_MEMCPY && in.a && v_def_slot[in.a] != UINT32_MAX && slot_ok_fwd[v_def_slot[in.a]])
                    continue;
                if (in.a && v_def_slot[in.a] != UINT32_MAX && slot_ok_fwd[v_def_slot[in.a]])
                    in.a = mc_src[v_def_slot[in.a]];
                if (in.b && v_def_slot[in.b] != UINT32_MAX && slot_ok_fwd[v_def_slot[in.b]])
                    in.b = mc_src[v_def_slot[in.b]];
                if (lir_has_call_args(in.op)) {
                    for (uint32_t k = 0; k < in.nargs; k++) {
                        LirVReg av = f->call_args.items[in.first_arg + k];
                        if (av && v_def_slot[av] != UINT32_MAX && slot_ok_fwd[v_def_slot[av]])
                            f->call_args.items[in.first_arg + k] = mc_src[v_def_slot[av]];
                    }
                }
                bb->insts.items[out_n++] = in;
            }
            bb->insts.len = out_n;
        }
        if (!any_changed) break;
    }

    /* Pass 2b: Fuse `LI_V16_BINOP(tmp_slot, ...)` immediately followed by
     * `LI_MEMCPY(dst_ptr, tmp_slot, sz)` when `tmp_slot` has no other uses.
     * Writes the final NEON result directly into `dst_ptr`, eliminating the
     * double 5-cycle store-to-load stall before `LI_V16_ANY` / `LI_V16_BITMASK`! */
    {
        uint32_t *v16_uses = arena_alloc(arena, (nslots + 1) * sizeof *v16_uses);
        memset(v16_uses, 0, (nslots + 1) * sizeof *v16_uses);
        for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR) {
                    if (in->imm == 0 && in->slot < nslots) v_def_slot[in->dst] = in->slot;
                    else if (in->slot < nslots) v16_uses[in->slot] += 100;
                }
            }
        }
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->a && v_def_slot[in->a] != UINT32_MAX) v16_uses[v_def_slot[in->a]]++;
                if (in->b && v_def_slot[in->b] != UINT32_MAX) v16_uses[v_def_slot[in->b]]++;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && v_def_slot[av] != UINT32_MAX) v16_uses[v_def_slot[av]]++;
                    }
                }
            }
            if (bb->term.val && v_def_slot[bb->term.val] != UINT32_MAX)
                v16_uses[v_def_slot[bb->term.val]]++;
        }
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            bool changed = false;
            for (uint32_t ii = 0; ii + 1 < bb->insts.len; ii++) {
                LirInst *vop = &bb->insts.items[ii];
                if (vop->op != LI_V16_BINOP || !vop->a) continue;
                uint32_t ts = v_def_slot[vop->a];
                if (ts == UINT32_MAX || ts < first_temp_slot || v16_uses[ts] != 2) continue;
                /* Skip any intervening LI_SLOT_ADDRs (e.g. dst and/or src slot addrs for LI_MEMCPY). */
                uint32_t jj = ii + 1;
                while (jj < bb->insts.len && bb->insts.items[jj].op == LI_SLOT_ADDR) jj++;
                if (jj < bb->insts.len &&
                    bb->insts.items[jj].op == LI_MEMCPY &&
                    bb->insts.items[jj].b && v_def_slot[bb->insts.items[jj].b] == ts &&
                    bb->insts.items[jj].imm == vop->imm) {
                    LirVReg dst_v = bb->insts.items[jj].a;
                    /* Hoist any intervening LI_SLOT_ADDR(s) before LI_V16_BINOP so dst_v is defined first. */
                    if (jj > ii + 1) {
                        LirInst vop_copy = *vop;
                        uint32_t naddr = jj - (ii + 1);
                        for (uint32_t k = 0; k < naddr; k++)
                            bb->insts.items[ii + k] = bb->insts.items[ii + 1 + k];
                        bb->insts.items[ii + naddr] = vop_copy;
                        vop = &bb->insts.items[ii + naddr];
                    }
                    vop->a = dst_v;
                    bb->insts.items[jj].op = 255;
                    v16_uses[ts] = 0; /* mark tmp_slot dead so its LI_SLOT_ADDR is stripped */
                    changed = true;
                }
            }
            if (changed) {
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.op == 255) continue;
                    if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot < nslots &&
                        in.slot >= first_temp_slot && v16_uses[in.slot] == 0)
                        continue;
                    bb->insts.items[out_n++] = in;
                }
                bb->insts.len = out_n;
            }
        }
    }

    /* Pass 3: Constant branch folding (e.g. drop-flag `if (0)` / `if (1)`). */
    bool *v_known_c = arena_alloc(arena, (nv + 1) * sizeof *v_known_c);
    uint64_t *v_known_v = arena_alloc(arena, (nv + 1) * sizeof *v_known_v);
    memset(v_known_c, 0, (nv + 1) * sizeof *v_known_c);
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            if (in->op == LI_CONST) { v_known_c[in->dst] = true; v_known_v[in->dst] = in->imm; }
        }
    }
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
        LirBlock *bb = &f->blocks.items[bi];
        LirTerm *t = &bb->term;
        if (t->kind == LTERM_BR && t->val && v_known_c[t->val]) {
            t->target = v_known_v[t->val] ? t->target : t->other;
            t->other = 0;
            t->val = 0;
            t->kind = LTERM_JMP;
        } else if (t->kind == LTERM_BR && t->val && bb->insts.len > 0) {
            const LirInst *last = &bb->insts.items[bb->insts.len - 1];
            if (last->op == LI_XOR && last->dst == t->val && last->b && v_known_c[last->b] && v_known_v[last->b] == 1) {
                LirBlockId tmp = t->target;
                t->target = t->other;
                t->other = tmp;
                t->val = last->a;
                bb->insts.len--;
            }
        }
    }

    /* Pass 4: Empty-block jump threading (eliminate empty LTERM_JMP trampolines). */
    for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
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

    /* Pass 4c: Boolean short-circuit jump threading (SimplifyCFG).
     * Recognizes pure test-and-branch blocks `M: %v = load slot_x; br %v, T_true, T_false`
     * and threads predecessors that just stored a branch condition or constant into `slot_x`
     * directly to T_true / T_false (eliminating `cset + mov + cbnz` in `&&` / `||` chains!). */
    {
        bool *v_esc = compute_escaped_vregs(arena, f);
        uint32_t *tb_slot = arena_alloc(arena, (nb + 1) * sizeof *tb_slot);
        for (uint32_t bi = 0; bi < nb; bi++) {
            tb_slot[bi] = UINT32_MAX;
            const LirBlock *bb = &f->blocks.items[bi];
            if (bb->term.kind != LTERM_BR || !bb->term.val) continue;
            if (block_defs_escape(bb, v_esc, f->nvregs)) continue;
            if (bb->insts.len == 2 &&
                bb->insts.items[0].op == LI_SLOT_ADDR && bb->insts.items[0].imm == 0 &&
                bb->insts.items[1].op == LI_LOAD && bb->insts.items[1].a == bb->insts.items[0].dst &&
                bb->insts.items[1].dst == bb->term.val && bb->insts.items[1].ty == LT_I8) {
                tb_slot[bi] = bb->insts.items[0].slot;
            }
        }
        for (int pass = 0; pass < 3; pass++) {
            bool any_jt = false;
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                LirTerm *t = &bb->term;
                if (t->kind == LTERM_BR && t->val) {
                    /* Check if bb stored t->val into a slot right before branching. */
                    uint32_t st_slot = UINT32_MAX;
                    for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_STORE && in->ty == LT_I8 && in->b == t->val && in->a) {
                            /* Find slot of in->a in bb. */
                            for (int32_t jj = ii - 1; jj >= 0; jj--) {
                                if (bb->insts.items[jj].dst == in->a &&
                                    bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0) {
                                    st_slot = bb->insts.items[jj].slot;
                                    break;
                                }
                            }
                            break;
                        }
                    }
                    if (st_slot != UINT32_MAX) {
                        if (t->target < nb && tb_slot[t->target] == st_slot) {
                            LirBlockId nt = f->blocks.items[t->target].term.target;
                            if (nt != t->target) { t->target = nt; any_jt = true; }
                        }
                        if (t->other < nb && tb_slot[t->other] == st_slot) {
                            LirBlockId no = f->blocks.items[t->other].term.other;
                            if (no != t->other) { t->other = no; any_jt = true; }
                        }
                    }
                } else if (t->kind == LTERM_JMP && t->target < nb && tb_slot[t->target] != UINT32_MAX) {
                    uint32_t need_slot = tb_slot[t->target];
                    /* Find the last store to need_slot in bb (with no later store to need_slot). */
                    LirVReg stored_v = 0;
                    for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) break;
                        if (in->op == LI_STORE && in->ty == LT_I8 && in->a) {
                            uint32_t s = UINT32_MAX;
                            for (int32_t jj = ii - 1; jj >= 0; jj--) {
                                if (bb->insts.items[jj].dst == in->a &&
                                    bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0) {
                                    s = bb->insts.items[jj].slot;
                                    break;
                                }
                            }
                            if (s == need_slot) { stored_v = in->b; break; }
                        }
                    }
                    if (stored_v) {
                        const LirTerm *mt = &f->blocks.items[t->target].term;
                        if (v_known_c[stored_v]) {
                            t->target = v_known_v[stored_v] ? mt->target : mt->other;
                            any_jt = true;
                        } else {
                            /* Replace JMP(M) with BR(stored_v, M.target, M.other) directly! */
                            t->kind = LTERM_BR;
                            t->val = stored_v;
                            t->target = mt->target;
                            t->other = mt->other;
                            any_jt = true;
                        }
                    }
                }
            }
            if (!any_jt) break;
        }
    }

    /* Pass 4c2: Single-write Slot Copy Propagation (`s_dst = s_src` where `s_src` is immutable).
     * Eliminates redundant parameter/local copies (especially inlined `&self` / `len` params),
     * freeing registers and letting Pass 4d DSE, DomLoad, LICM, and prove see canonical slots! */
    {
        uint32_t *scnt = arena_alloc(arena, (nslots + 1) * sizeof *scnt);
        uint32_t *s_wr_bb = arena_alloc(arena, (nslots + 1) * sizeof *s_wr_bb);
        uint32_t *copy_of = arena_alloc(arena, (nslots + 1) * sizeof *copy_of);
        uint32_t *v_ld_slot = arena_alloc(arena, (nv + 1) * sizeof *v_ld_slot);
        memset(scnt, 0, (nslots + 1) * sizeof *scnt);
        for (uint32_t s = 0; s <= nslots; s++) { s_wr_bb[s] = UINT32_MAX; copy_of[s] = UINT32_MAX; }
        for (uint32_t v = 0; v <= nv; v++) v_ld_slot[v] = UINT32_MAX;

        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX) {
                    uint32_t ds = v_def_slot[in->a];
                    scnt[ds]++;
                    s_wr_bb[ds] = bi;
                }
            }
        }
        bool *is_imm_s = arena_alloc(arena, (nslots + 1) * sizeof *is_imm_s);
        for (uint32_t s = 0; s < nslots; s++) {
            if (!slot_ok[s]) is_imm_s[s] = false;
            else if (s < first_temp_slot) is_imm_s[s] = (scnt[s] == 0);
            else is_imm_s[s] = (scnt[s] == 1 && s_wr_bb[s] == 0);
        }
        bool any_cp = false;
        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_LOAD && in->dst && in->dst <= nv && in->a && in->a <= nv &&
                    v_def_slot[in->a] != UINT32_MAX && slot_ok[v_def_slot[in->a]]) {
                    v_ld_slot[in->dst] = v_def_slot[in->a];
                } else if (in->op == LI_STORE && in->a && in->a <= nv && in->b && in->b <= nv) {
                    uint32_t ds = v_def_slot[in->a];
                    uint32_t ss = v_ld_slot[in->b];
                    if (ds != UINT32_MAX && ds >= first_temp_slot && slot_ok[ds] && scnt[ds] == 1 &&
                        ss != UINT32_MAX && ss != ds && is_imm_s[ss] &&
                        f->slots.items[ds].size == f->slots.items[ss].size) {
                        copy_of[ds] = ss;
                        any_cp = true;
                    }
                }
            }
        }
        if (any_cp) {
            /* Collapse chains `ds -> s1 -> s2` with cycle guard. */
            for (uint32_t s = 0; s < nslots; s++) {
                uint32_t cur = copy_of[s];
                for (int hop = 0; hop < 8 && cur != UINT32_MAX && copy_of[cur] != UINT32_MAX; hop++)
                    cur = copy_of[cur];
                copy_of[s] = cur;
            }
            /* Rewrite LI_SLOT_ADDR(ds) feeding LI_LOAD to LI_SLOT_ADDR(copy_of[ds]). */
            bool *v_used_by_store = arena_alloc(arena, (nv + 1) * sizeof *v_used_by_store);
            memset(v_used_by_store, 0, (nv + 1) * sizeof *v_used_by_store);
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_STORE && in->a && in->a <= nv)
                        v_used_by_store[in->a] = true;
                }
            }
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots &&
                        copy_of[in->slot] != UINT32_MAX && in->dst <= nv && !v_used_by_store[in->dst]) {
                        in->slot = copy_of[in->slot];
                        v_def_slot[in->dst] = in->slot;
                    }
                }
            }
        }
    }

    /* Pass 4d: Dead scalar slot store elimination (DSE) over reachable blocks.
     * After Pass 4c jump threading, bypassed boolean slots have zero reachable loads;
     * deleting their dead stores lets `cmp + br` fuse directly with zero `cset + mov`! */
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
        bool *s_alive = arena_alloc(arena, (nslots + 1) * sizeof *s_alive);
        memset(s_alive, 0, (nslots + 1) * sizeof *s_alive);
        for (uint32_t s = 0; s < first_temp_slot && s < nslots; s++) s_alive[s] = true;
        for (uint32_t v = 0; v <= nv; v++) v_def_slot[v] = UINT32_MAX;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi]) continue;
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR) {
                    if (in->imm == 0 && in->slot < nslots) v_def_slot[in->dst] = in->slot;
                    else if (in->slot < nslots) s_alive[in->slot] = true;
                }
            }
        }
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi]) continue;
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE) {
                    if (in->b && v_def_slot[in->b] != UINT32_MAX) s_alive[v_def_slot[in->b]] = true;
                    continue;
                }
                if (in->a && v_def_slot[in->a] != UINT32_MAX) s_alive[v_def_slot[in->a]] = true;
                if (in->b && v_def_slot[in->b] != UINT32_MAX) s_alive[v_def_slot[in->b]] = true;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && v_def_slot[av] != UINT32_MAX) s_alive[v_def_slot[av]] = true;
                    }
                }
            }
            if (bb->term.val && v_def_slot[bb->term.val] != UINT32_MAX)
                s_alive[v_def_slot[bb->term.val]] = true;
        }
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi]) continue;
            LirBlock *bb = &f->blocks.items[bi];
            uint32_t out_n = 0;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot < nslots && !s_alive[in.slot])
                    continue;
                if (in.op == LI_STORE && in.a && v_def_slot[in.a] != UINT32_MAX && !s_alive[v_def_slot[in.a]])
                    continue;
                bb->insts.items[out_n++] = in;
            }
            bb->insts.len = out_n;
        }
    }

    /* Pass 4a: Constant-Null LI_CHECK_SOME Trap-Threading.
     * When block M begins with `s_opt = slot_addr; v = load.i8 s_opt; LI_CHECK_SOME(v)`,
     * any predecessor P ending in `LTERM_JMP(M)` that unconditionally zeroes `s_opt[0]`
     * (via `LI_MEMZERO(s_opt)` or `LI_STORE.i8(s_opt, 0)`) is guaranteed to trap on entry to M.
     * Materialize `LI_CHECK_SOME(0); LTERM_UNREACHABLE` directly in P so the `Some` predecessor
     * becomes M's sole predecessor and merges with M in Pass 4b! */
    {
        uint32_t *cs_slot = arena_alloc(arena, (nb + 1) * sizeof *cs_slot);
        bool any_cs = false;
        for (uint32_t bi = 0; bi < nb; bi++) {
            cs_slot[bi] = UINT32_MAX;
            const LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len >= 3 &&
                bb->insts.items[0].op == LI_SLOT_ADDR && bb->insts.items[0].imm == 0 &&
                bb->insts.items[0].slot < nslots &&
                bb->insts.items[1].op == LI_LOAD && bb->insts.items[1].ty == LT_I8 &&
                bb->insts.items[1].a == bb->insts.items[0].dst &&
                bb->insts.items[2].op == LI_CHECK_SOME &&
                bb->insts.items[2].a == bb->insts.items[1].dst) {
                cs_slot[bi] = bb->insts.items[0].slot;
                any_cs = true;
            }
        }
        if (any_cs) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                if (bb->term.kind != LTERM_JMP || bb->term.target >= nb) continue;
                uint32_t tid = bb->term.target;
                uint32_t s_opt = cs_slot[tid];
                if (s_opt == UINT32_MAX) continue;
                bool sets_zero = false;
                for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) break;
                    if (in->op == LI_MEMZERO && in->a && in->imm >= 1) {
                        uint32_t s = UINT32_MAX;
                        for (int32_t jj = ii - 1; jj >= 0; jj--) {
                            if (bb->insts.items[jj].dst == in->a) {
                                if (bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0)
                                    s = bb->insts.items[jj].slot;
                                break;
                            }
                        }
                        if (s == s_opt) { sets_zero = true; break; }
                    } else if (in->op == LI_STORE && in->ty == LT_I8 && in->a && in->b) {
                        uint32_t s = UINT32_MAX;
                        for (int32_t jj = ii - 1; jj >= 0; jj--) {
                            if (bb->insts.items[jj].dst == in->a) {
                                if (bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0)
                                    s = bb->insts.items[jj].slot;
                                break;
                            }
                        }
                        if (s == s_opt) {
                            if (in->b <= nv && v_known_c[in->b] && v_known_v[in->b] == 0)
                                sets_zero = true;
                            break;
                        }
                    } else if (in->op == LI_MEMCPY) {
                        break;
                    }
                }
                if (sets_zero) {
                    /* If `bb` only wrote to local `s_opt` (no calls/traps/other stores), clear dead pre-trap writes
                     * so `s_opt` is no longer pinned by this unreachable-after-trap block. */
                    bool only_s_opt = true;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->slot == s_opt) continue;
                        if (in->op == LI_CONST) continue;
                        if ((in->op == LI_MEMZERO || in->op == LI_STORE) && in->a &&
                            in->a <= nv && v_def_slot[in->a] == s_opt) continue;
                        only_s_opt = false;
                        break;
                    }
                    if (only_s_opt) bb->insts.len = 0;
                    const LirInst *cs_in = &f->blocks.items[tid].insts.items[2];
                    LirVReg v0 = ++f->nvregs;
                    vec_push(arena, &bb->insts, ((LirInst){
                        .op = LI_CONST, .ty = LT_I8, .dst = v0, .imm = 0,
                        .file_id = cs_in->file_id, .line = cs_in->line,
                    }));
                    vec_push(arena, &bb->insts, ((LirInst){
                        .op = LI_CHECK_SOME, .ty = LT_VOID, .a = v0,
                        .file_id = cs_in->file_id, .line = cs_in->line,
                    }));
                    bb->term = (LirTerm){ .kind = LTERM_UNREACHABLE };
                }
            }
            nv = f->nvregs;
            v_def_slot = arena_alloc(arena, (nv + 1) * sizeof *v_def_slot);
            v_add_slot = arena_alloc(arena, (nv + 1) * sizeof *v_add_slot);
            v_known_c = arena_alloc(arena, (nv + 1) * sizeof *v_known_c);
            v_known_v = arena_alloc(arena, (nv + 1) * sizeof *v_known_v);
            memset(v_known_c, 0, (nv + 1) * sizeof *v_known_c);
            for (uint32_t v = 0; v <= nv; v++) { v_def_slot[v] = UINT32_MAX; v_add_slot[v] = UINT32_MAX; }
            for (uint32_t bi = 0; bi < nb; bi++) {
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CONST && in->dst <= nv) { v_known_c[in->dst] = true; v_known_v[in->dst] = in->imm; }
                    else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots) v_def_slot[in->dst] = in->slot;
                }
            }
        }
        /* Also thread Option-copy-and-branch blocks:
         * `M: a1 = slot_addr s_dst; a2 = slot_addr s_src; memcpy a1, a2, N; v = load.i8 a1; br v ? T : F`
         * when predecessor P unconditionally zeroes `s_src[0]` and `s_dst` is only used in `M` and `T`
         * (e.g. `while let Some(x) = iter.next()` where `None` zeroes `s_src` and exits to `F`). */
        uint32_t *s_use_mask_bb0 = arena_alloc(arena, (nslots + 1) * sizeof *s_use_mask_bb0);
        uint32_t *s_use_mask_bb1 = arena_alloc(arena, (nslots + 1) * sizeof *s_use_mask_bb1);
        uint8_t *s_use_cnt = arena_alloc(arena, (nslots + 1) * sizeof *s_use_cnt);
        for (uint32_t s = 0; s <= nslots; s++) { s_use_mask_bb0[s] = UINT32_MAX; s_use_mask_bb1[s] = UINT32_MAX; s_use_cnt[s] = 0; }
        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_SLOT_ADDR && in->slot < nslots) {
                    uint32_t s = in->slot;
                    if (s_use_mask_bb0[s] != bi && s_use_mask_bb1[s] != bi) {
                        if (s_use_cnt[s] == 0) s_use_mask_bb0[s] = bi;
                        else if (s_use_cnt[s] == 1) s_use_mask_bb1[s] = bi;
                        if (s_use_cnt[s] < 3) s_use_cnt[s]++;
                    }
                }
            }
        }
        uint32_t *ocb_src = arena_alloc(arena, (nb + 1) * sizeof *ocb_src);
        bool any_ocb = false;
        for (uint32_t bi = 0; bi < nb; bi++) {
            ocb_src[bi] = UINT32_MAX;
            const LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len >= 4 && bb->insts.len <= 9 &&
                bb->term.kind == LTERM_BR && bb->term.val &&
                bb->insts.items[0].op == LI_SLOT_ADDR && bb->insts.items[0].imm == 0 &&
                bb->insts.items[0].slot >= first_temp_slot && bb->insts.items[0].slot < nslots &&
                bb->insts.items[1].op == LI_SLOT_ADDR && bb->insts.items[1].imm == 0 &&
                bb->insts.items[1].slot < nslots &&
                bb->insts.items[0].slot != bb->insts.items[1].slot &&
                bb->insts.items[2].op == LI_MEMCPY &&
                bb->insts.items[2].a == bb->insts.items[0].dst &&
                bb->insts.items[2].b == bb->insts.items[1].dst &&
                bb->insts.items[2].imm >= 1) {
                uint32_t sd = bb->insts.items[0].slot;
                uint32_t next = 3;
                LirVReg load_addr = bb->insts.items[0].dst;
                if (next < bb->insts.len &&
                    bb->insts.items[next].op == LI_SLOT_ADDR &&
                    bb->insts.items[next].imm == 0 &&
                    bb->insts.items[next].slot == sd) {
                    load_addr = bb->insts.items[next].dst;
                    next++;
                }
                if (next >= bb->insts.len ||
                    bb->insts.items[next].op != LI_LOAD ||
                    bb->insts.items[next].ty != LT_I8 ||
                    bb->insts.items[next].a != load_addr)
                    continue;
                LirVReg tag_v = bb->insts.items[next].dst;
                next++;
                bool cond_ok = false;
                if (next == bb->insts.len && tag_v == bb->term.val) {
                    cond_ok = true;
                } else if (next + 4 == bb->insts.len &&
                           bb->insts.items[next].op == LI_SLOT_ADDR &&
                           bb->insts.items[next].imm == 0 &&
                           bb->insts.items[next].slot >= first_temp_slot &&
                           bb->insts.items[next].slot < nslots &&
                           s_use_cnt[bb->insts.items[next].slot] == 1 &&
                           bb->insts.items[next + 1].op == LI_STORE &&
                           bb->insts.items[next + 1].ty == LT_I8 &&
                           bb->insts.items[next + 1].a == bb->insts.items[next].dst &&
                           bb->insts.items[next + 1].b == tag_v &&
                           bb->insts.items[next + 2].op == LI_SLOT_ADDR &&
                           bb->insts.items[next + 2].imm == 0 &&
                           bb->insts.items[next + 2].slot == bb->insts.items[next].slot &&
                           bb->insts.items[next + 3].op == LI_LOAD &&
                           bb->insts.items[next + 3].ty == LT_I8 &&
                           bb->insts.items[next + 3].a == bb->insts.items[next + 2].dst &&
                           bb->insts.items[next + 3].dst == bb->term.val) {
                    cond_ok = true;
                }
                if (!cond_ok) continue;
                LirBlockId t_bb = bb->term.target;
                bool sd_only_m_t = (s_use_cnt[sd] == 1) ||
                    (s_use_cnt[sd] == 2 &&
                     ((s_use_mask_bb0[sd] == bi && s_use_mask_bb1[sd] == t_bb) ||
                      (s_use_mask_bb1[sd] == bi && s_use_mask_bb0[sd] == t_bb)));
                if (sd_only_m_t) {
                    ocb_src[bi] = bb->insts.items[1].slot;
                    any_ocb = true;
                }
            }
        }
        if (any_ocb) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                if (bb->term.kind != LTERM_JMP || bb->term.target >= nb) continue;
                uint32_t tid = bb->term.target;
                uint32_t s_src = ocb_src[tid];
                if (s_src == UINT32_MAX) continue;
                bool sets_zero = false;
                for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT || in->op == LI_MEMCPY) break;
                    if (in->op == LI_MEMZERO && in->a && in->imm >= 1 &&
                        in->a <= nv && v_def_slot[in->a] == s_src) {
                        sets_zero = true; break;
                    }
                    if (in->op == LI_STORE && in->ty == LT_I8 && in->a && in->b &&
                        in->a <= nv && v_def_slot[in->a] == s_src) {
                        if (in->b <= nv && v_known_c[in->b] && v_known_v[in->b] == 0)
                            sets_zero = true;
                        break;
                    }
                }
                if (sets_zero) {
                    bool only_s_src = true;
                    for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_SLOT_ADDR && in->slot == s_src) continue;
                        if (in->op == LI_CONST) continue;
                        if ((in->op == LI_MEMZERO || in->op == LI_STORE) && in->a &&
                            in->a <= nv && v_def_slot[in->a] == s_src) continue;
                        only_s_src = false; break;
                    }
                    if (only_s_src) {
                        for (uint32_t ob = 0; ob < nb && only_s_src; ob++) {
                            if (ob == tid) continue;
                            const LirBlock *obb = &f->blocks.items[ob];
                            if (obb->term.kind == LTERM_JMP && obb->term.target == tid) continue;
                            for (uint32_t oi = 0; oi < obb->insts.len; oi++) {
                                if (obb->insts.items[oi].op == LI_SLOT_ADDR &&
                                    obb->insts.items[oi].slot == s_src) {
                                    only_s_src = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (only_s_src) bb->insts.len = 0;
                    bb->term.target = f->blocks.items[tid].term.other;
                }
            }
        }
    }

    /* Pass 4b: Merge A -> B when A ends with LTERM_JMP(B) and B has a single predecessor (pred_cnt[B] == 1). */
    {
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

    /* Pass 4b2: Dead-temp-copy redirection, sret call elision, and post-SROA. */
    lir_opt_mem_sret_sroa(arena, f, first_temp_slot,
                          &slot_ok, &access.type, &v_def_slot, &v_known_c, &v_known_v, stats);
    nb = f->blocks.len; nslots = f->slots.len; nv = f->nvregs;

    /* Pass 4c3 (Post-SROA Option/Result tag & short-circuit jump threading):
     * After Pass 4b2 SROA and slot copy-prop expose scalar tag/bool slots,
     * thread predecessors that just stored a constant, branch condition, or
     * computed i8 value into `slot` directly past `M: %v = load.i8 slot; br %v, T_t, T_f`
     * (eliminating `mov x5, #1; cbnz w5` and `cset + mov + cbnz` in inlined bools). */
    {
        /* First thread through any empty JMP trampolines left by Pass 4b2/SROA. */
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
        uint32_t *tb_slot = arena_alloc(arena, (nb + 1) * sizeof *tb_slot);
        bool *tb_inv = arena_alloc(arena, (nb + 1) * sizeof *tb_inv);
        bool *r2 = arena_alloc(arena, nb * sizeof *r2);
        uint32_t *q2 = arena_alloc(arena, nb * sizeof *q2);
        bool *s_ld = arena_alloc(arena, (nslots + 1) * sizeof *s_ld);
        for (int pass = 0; pass < 6; pass++) {
            bool *v_esc = compute_escaped_vregs(arena, f);
            for (uint32_t bi = 0; bi < nb; bi++) {
                tb_slot[bi] = UINT32_MAX;
                tb_inv[bi] = false;
                const LirBlock *bb = &f->blocks.items[bi];
                if (bb->term.kind != LTERM_BR || !bb->term.val) continue;
                if (block_defs_escape(bb, v_esc, f->nvregs)) continue;
                if (bb->insts.len == 2 &&
                    bb->insts.items[0].op == LI_SLOT_ADDR && bb->insts.items[0].imm == 0 &&
                    bb->insts.items[1].op == LI_LOAD && bb->insts.items[1].a == bb->insts.items[0].dst &&
                    bb->insts.items[1].dst == bb->term.val && bb->insts.items[1].ty == LT_I8) {
                    tb_slot[bi] = bb->insts.items[0].slot;
                } else if (bb->insts.len == 4 &&
                    bb->insts.items[0].op == LI_SLOT_ADDR && bb->insts.items[0].imm == 0 &&
                    bb->insts.items[1].op == LI_LOAD && bb->insts.items[1].a == bb->insts.items[0].dst &&
                    bb->insts.items[1].ty == LT_I8 &&
                    bb->insts.items[2].op == LI_CONST && bb->insts.items[2].imm == 0 &&
                    bb->insts.items[3].op == LI_ICMP && bb->insts.items[3].dst == bb->term.val &&
                    bb->insts.items[3].a == bb->insts.items[1].dst && bb->insts.items[3].b == bb->insts.items[2].dst &&
                    (bb->insts.items[3].cond == LC_NE || bb->insts.items[3].cond == LC_EQ)) {
                    tb_slot[bi] = bb->insts.items[0].slot;
                    tb_inv[bi] = (bb->insts.items[3].cond == LC_EQ);
                }
            }
            bool any_jt = false;
            for (uint32_t bi = 0; bi < nb; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                LirTerm *t = &bb->term;
                if (t->kind == LTERM_BR && t->val) {
                    /* Check if bb stored t->val into a non-aliased i8 slot with no later overwrite. */
                    uint32_t st_slot = UINT32_MAX;
                    for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) break;
                        if (in->op == LI_STORE && in->ty == LT_I8 && in->b == t->val &&
                            in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX &&
                            slot_ok[v_def_slot[in->a]]) {
                            uint32_t cand = v_def_slot[in->a];
                            bool clobbered = false;
                            for (int32_t jj = ii + 1; jj < (int32_t)bb->insts.len; jj++) {
                                const LirInst *jn = &bb->insts.items[jj];
                                if (jn->op == LI_STORE && jn->a && jn->a <= nv &&
                                    v_def_slot[jn->a] == cand) {
                                    clobbered = true;
                                    break;
                                }
                            }
                            if (!clobbered) st_slot = cand;
                            break;
                        }
                    }
                    if (st_slot != UINT32_MAX) {
                        if (t->target < nb && tb_slot[t->target] == st_slot) {
                            const LirTerm *mt = &f->blocks.items[t->target].term;
                            LirBlockId nt = tb_inv[t->target] ? mt->other : mt->target;
                            if (nt != t->target) { t->target = nt; any_jt = true; }
                        }
                        if (t->other < nb && tb_slot[t->other] == st_slot) {
                            const LirTerm *mt = &f->blocks.items[t->other].term;
                            LirBlockId no = tb_inv[t->other] ? mt->target : mt->other;
                            if (no != t->other) { t->other = no; any_jt = true; }
                        }
                    }
                } else if (t->kind == LTERM_JMP && t->target < nb && tb_slot[t->target] != UINT32_MAX) {
                    uint32_t need_slot = tb_slot[t->target];
                    bool inv = tb_inv[t->target];
                    LirVReg stored_v = 0;
                    for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                        const LirInst *in = &bb->insts.items[ii];
                        if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) break;
                        if (in->op == LI_STORE && in->ty == LT_I8 && in->a && in->a <= nv &&
                            v_def_slot[in->a] == need_slot) {
                            stored_v = in->b;
                            break;
                        }
                    }
                    if (stored_v && stored_v <= nv) {
                        const LirTerm *mt = &f->blocks.items[t->target].term;
                        if (v_known_c[stored_v]) {
                            bool cond_true = (v_known_v[stored_v] != 0) ^ inv;
                            LirBlockId dst_bb = cond_true ? mt->target : mt->other;
                            if (dst_bb != t->target) {
                                t->target = dst_bb;
                                any_jt = true;
                            }
                        } else if (slot_ok[need_slot]) {
                            /* Replace JMP(M) with BR(stored_v, ...) directly! */
                            t->kind = LTERM_BR;
                            t->val = stored_v;
                            t->target = inv ? mt->other : mt->target;
                            t->other = inv ? mt->target : mt->other;
                            any_jt = true;
                        }
                    }
                }
            }
            if (!any_jt) break;
            /* Re-run reachability + DSE on bypassed scalar slots (both LI_STORE and dead LI_SLOT_ADDR)
             * so outer levels of nested `||`/`&&` merge blocks shrink to 2 insts and thread next pass! */
            memset(r2, 0, nb);
            uint32_t qh = 0, qt = 0;
            r2[0] = true; q2[qt++] = 0;
            while (qh < qt) {
                const LirTerm *t = &f->blocks.items[q2[qh++]].term;
                if ((t->kind == LTERM_JMP || t->kind == LTERM_BR) && t->target < nb && !r2[t->target]) {
                    r2[t->target] = true; q2[qt++] = t->target;
                }
                if (t->kind == LTERM_BR && t->other < nb && !r2[t->other]) {
                    r2[t->other] = true; q2[qt++] = t->other;
                }
            }
            memset(s_ld, 0, (nslots + 1) * sizeof *s_ld);
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!r2[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_LOAD && in->a && in->a <= nv && v_def_slot[in->a] != UINT32_MAX)
                        s_ld[v_def_slot[in->a]] = true;
                }
            }
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!r2[bi]) continue;
                LirBlock *bb = &f->blocks.items[bi];
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.op == LI_STORE && in.a && in.a <= nv) {
                        uint32_t ds = v_def_slot[in.a];
                        if (ds != UINT32_MAX && slot_ok[ds] && !s_ld[ds]) continue;
                    } else if (in.op == LI_SLOT_ADDR && in.imm == 0 && in.slot < nslots &&
                               slot_ok[in.slot] && !s_ld[in.slot]) {
                        continue;
                    }
                    bb->insts.items[out_n++] = in;
                }
                bb->insts.len = out_n;
            }
        }
    }

    /* Pass 4c4: Strength-reduce `(x / C) == 0` and `(x / C) != 0` into range comparisons.
     * - Unsigned: `(x / C) == 0` <=> `x < C`, `(x / C) != 0` <=> `x >= C`.
     * - Signed (0 < C <= 2^30): `(x / C) == 0` <=> `(u)(x + (C - 1)) < (u)(2*C - 1)`.
     * Runs before Pass 4e/4f so deleting the dead LI_SDIV/LI_UDIV also unblocks Loop Rotation! */
    {
        bool any_div0 = false;
        for (uint32_t bi = 0; bi < nb; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            if (bb->insts.len < 2) continue;
            bool blk_hit = false;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op != LI_ICMP || (in->cond != LC_EQ && in->cond != LC_NE)) continue;
                if (in->src_ty != LT_I32 && in->src_ty != LT_I64) continue;
                if (!in->a || !in->b || in->a > nv || in->b > nv) continue;
                LirVReg qv = 0;
                if (v_known_c[in->b] && v_known_v[in->b] == 0) qv = in->a;
                else if (v_known_c[in->a] && v_known_v[in->a] == 0) qv = in->b;
                if (!qv) continue;
                for (uint32_t jj = 0; jj < ii; jj++) {
                    const LirInst *jn = &bb->insts.items[jj];
                    if (jn->dst == qv && (jn->op == LI_SDIV || jn->op == LI_UDIV) &&
                        jn->ty == in->src_ty && jn->a && jn->b && jn->b <= nv && v_known_c[jn->b]) {
                        uint64_t C = v_known_v[jn->b];
                        if (C > 0 && (jn->op == LI_UDIV ||
                            (jn->ty == LT_I64 && C <= 0x3FFFFFFFULL) ||
                            (jn->ty == LT_I32 && C <= 0x3FFFULL))) {
                            blk_hit = true;
                            break;
                        }
                    }
                }
                if (blk_hit) break;
            }
            if (!blk_hit) continue;

            Vec(LirInst) out = {0};
            bool *del_div = arena_alloc(arena, bb->insts.len * sizeof *del_div);
            memset(del_div, 0, bb->insts.len * sizeof *del_div);
            /* First identify single-use div instructions feeding `== 0` / `!= 0`. */
            int32_t *icmp_div = arena_alloc(arena, bb->insts.len * sizeof *icmp_div);
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) icmp_div[ii] = -1;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op != LI_ICMP || (in->cond != LC_EQ && in->cond != LC_NE)) continue;
                if (in->src_ty != LT_I32 && in->src_ty != LT_I64) continue;
                if (!in->a || !in->b || in->a > nv || in->b > nv) continue;
                LirVReg qv = 0;
                if (v_known_c[in->b] && v_known_v[in->b] == 0) qv = in->a;
                else if (v_known_c[in->a] && v_known_v[in->a] == 0) qv = in->b;
                if (!qv) continue;
                int32_t div_idx = -1;
                for (uint32_t jj = 0; jj < ii; jj++) {
                    const LirInst *jn = &bb->insts.items[jj];
                    if (jn->dst == qv && (jn->op == LI_SDIV || jn->op == LI_UDIV) &&
                        jn->ty == in->src_ty && jn->a && jn->b && jn->b <= nv && v_known_c[jn->b]) {
                        uint64_t C = v_known_v[jn->b];
                        if (C > 0 && (jn->op == LI_UDIV ||
                            (jn->ty == LT_I64 && C <= 0x3FFFFFFFULL) ||
                            (jn->ty == LT_I32 && C <= 0x3FFFULL))) {
                            div_idx = (int32_t)jj;
                        }
                        break;
                    }
                }
                if (div_idx < 0) continue;
                /* Verify qv is only used by this icmp across the entire function. */
                uint32_t uses = 0;
                for (uint32_t b2 = 0; b2 < nb && uses <= 1; b2++) {
                    const LirBlock *bb2 = &f->blocks.items[b2];
                    for (uint32_t kk = 0; kk < bb2->insts.len && uses <= 1; kk++) {
                        const LirInst *kn = &bb2->insts.items[kk];
                        if (kn->a == qv) uses++;
                        if (kn->b == qv) uses++;
                        if (lir_has_call_args(kn->op)) {
                            for (uint32_t m = 0; m < kn->nargs; m++)
                                if (f->call_args.items[kn->first_arg + m] == qv) uses++;
                        }
                    }
                    if (bb2->term.val == qv) uses++;
                    if (bb2->term.val2 == qv) uses++;
                }
                if (uses == 1) {
                    icmp_div[ii] = div_idx;
                    del_div[div_idx] = true;
                }
            }
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                if (del_div[ii]) continue;
                LirInst in = bb->insts.items[ii];
                if (icmp_div[ii] >= 0) {
                    LirInst dn = bb->insts.items[icmp_div[ii]];
                    uint64_t C = v_known_v[dn.b];
                    uint8_t new_cond = (in.cond == LC_EQ) ? LC_ULT : LC_UGE;
                    if (dn.op == LI_UDIV) {
                        in.cond = new_cond;
                        in.a = dn.a;
                        in.b = dn.b;
                        vec_push(arena, &out, in);
                    } else {
                        LirVReg vc1 = ++f->nvregs;
                        LirVReg vsum = ++f->nvregs;
                        LirVReg vlim = ++f->nvregs;
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_CONST, .ty = dn.ty, .dst = vc1, .imm = C - 1,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_ADD, .ty = dn.ty, .dst = vsum, .a = dn.a, .b = vc1,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_CONST, .ty = dn.ty, .dst = vlim, .imm = 2 * C - 1,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        in.cond = new_cond;
                        in.a = vsum;
                        in.b = vlim;
                        vec_push(arena, &out, in);
                    }
                    any_div0 = true;
                } else {
                    vec_push(arena, &out, in);
                }
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
        }
        /* Pass 4c5: Strength-reduce unsigned division/remainder by a power of 2
         * (`x / 2^k -> x >> k`, `x % 2^k -> x & (2^k - 1)`). */
        for (uint32_t bi = 0; bi < nb; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            bool hit = false;
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if ((in->op == LI_UDIV || in->op == LI_UREM) &&
                    (in->ty == LT_I8 || in->ty == LT_I16 || in->ty == LT_I32 || in->ty == LT_I64) &&
                    in->b && in->b <= nv && v_known_c[in->b]) {
                    uint64_t C = v_known_v[in->b];
                    if (C > 0 && (C & (C - 1)) == 0) { hit = true; break; }
                }
            }
            if (!hit) continue;
            Vec(LirInst) out = {0};
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                LirInst in = bb->insts.items[ii];
                if ((in.op == LI_UDIV || in.op == LI_UREM) &&
                    (in.ty == LT_I8 || in.ty == LT_I16 || in.ty == LT_I32 || in.ty == LT_I64) &&
                    in.b && in.b <= nv && v_known_c[in.b]) {
                    uint64_t C = v_known_v[in.b];
                    if (C > 0 && (C & (C - 1)) == 0) {
                        uint64_t rhs = 0;
                        if (in.op == LI_UREM) {
                            rhs = C - 1;
                            in.op = LI_AND;
                        } else {
                            uint64_t tmp = C;
                            while (tmp > 1) { tmp >>= 1; rhs++; }
                            in.op = LI_LSHR;
                        }
                        LirVReg vc = ++f->nvregs;
                        vec_push(arena, &out, ((LirInst){
                            .op = LI_CONST, .ty = in.ty, .dst = vc, .imm = rhs,
                            .file_id = in.file_id, .line = in.line,
                        }));
                        in.b = vc;
                        any_div0 = true;
                    }
                }
                vec_push(arena, &out, in);
            }
            bb->insts.items = out.items;
            bb->insts.len = out.len;
            bb->insts.cap = out.cap;
        }
        if (any_div0 && f->nvregs > nv) {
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
                    else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots && in->dst <= nv)
                        v_def_slot[in->dst] = in->slot;
                }
            }
        }
    }

    select_signed_negations(arena, f, slot_ok, nslots);
    /* Pass 4d-ssa: Scalar SSA Promotion (mem2reg) + Wegman-Zadeck SCCP + Acyclic Range + Copy Equiv + DSE. */
    lir_scalar_ssa_opt(arena, f, slot_ok, access.type, first_temp_slot, stats);
    if (f->nvregs > nv) {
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
                if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                    v_known_c[in->dst] = true;
                    v_known_v[in->dst] = in->imm;
                } else if (in->op == LI_SLOT_ADDR && in->imm == 0 && in->slot < nslots && in->dst && in->dst <= nv) {
                    v_def_slot[in->dst] = in->slot;
                }
            }
        }
    } else {
        for (uint32_t bi = 0; bi < nb; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_CONST && in->dst && in->dst <= nv) {
                    v_known_c[in->dst] = true;
                    v_known_v[in->dst] = in->imm;
                }
            }
        }
    }

    /* Pass 4e/4f: Dominator Tree LICM, Go-style prove, and Loop Rotation. */
    lir_opt_prove(arena, f, first_temp_slot, &slot_ok, &v_def_slot, &v_known_c, &v_known_v, stats);
    nb = f->blocks.len;
    nslots = f->slots.len;
    nv = f->nvregs;

    /* Passes 5a & 5: Pointer-offset reassociation and in-block Local CSE. */
    lir_opt_local_cse(arena, f, first_temp_slot, slot_ok, stats);
    nb = f->blocks.len; nslots = f->slots.len; nv = f->nvregs;

    /* Passes 5c-pre & 5c: Counted-loop invariant prover and scalar loop auto-vectorizer. */
    lir_opt_vec_counted_loops(arena, f, slot_ok, stats);


    /* Pass 5d: Post-CSE block merge and dead-temp LI_MEMCPY forwarding. */
    lir_opt_mem_post_cse_memcpy(arena, f, first_temp_slot, stats);

    /* Passes 5e & 5f: Countdown and strided signed i32 min/max SIMD vectorizers. */
    lir_opt_vec_i32_minmax(arena, f, stats);

    /* Real SSA phase: mem2reg -> unified interval/diff-bound prover & dominator GVN
     * -> integer peepholes (rotates, LE/BE byte-load combining) -> phi destruction. */
    lir_ssa_mem2reg(arena, f, first_temp_slot);
    lir_ssa_range_and_gvn(arena, f, stats);
    simplify_integer_expressions(arena, f, first_temp_slot);
    lir_ssa_phi_destruct(arena, f);

    remove_guarded_unwraps(arena, f);

    /* Pass 6: Mark-and-Sweep Dead Code Elimination (DCE) over reachable SSA vregs.
     * Roots are side-effecting / potentially trapping instructions and terminator operands;
     * backward worklist traces live operands to their defining instructions, then sweeps
     * all unmarked pure instructions (including entire dead chains left by DomLoad/LICM/CSE). */
    {
        nv = f->nvregs;
        nb = f->blocks.len;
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

        /* Note: do NOT implicitly fuse LI_VFMUL + LI_VFADD/LI_VFSUB into LI_VFMLA/LI_VFMLS:
         * BunnyHopper's floating-point contract requires IEEE-754 rounding between multiply and add
         * unless the user explicitly invokes fma(). */

        uint32_t *bb_base = arena_alloc(arena, (nb + 1) * sizeof *bb_base);
        uint32_t total_insts = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            bb_base[bi] = total_insts;
            if (reach[bi]) total_insts += f->blocks.items[bi].insts.len;
        }
        bb_base[nb] = total_insts;

        if (total_insts > 0) {
            uint32_t *id_bi = arena_alloc(arena, total_insts * sizeof *id_bi);
            uint32_t *id_ii = arena_alloc(arena, total_insts * sizeof *id_ii);
            uint32_t *def_id = arena_alloc(arena, (nv + 1) * sizeof *def_id);
            const LirInst **address = arena_alloc(arena, (nv + 1) * sizeof *address);
            bool *live = arena_alloc(arena, total_insts * sizeof *live);
            uint32_t *wl = arena_alloc(arena, total_insts * sizeof *wl);
            uint32_t wlen = 0;
            for (uint32_t v = 0; v <= nv; v++) { def_id[v] = UINT32_MAX; address[v] = NULL; }
            memset(live, 0, total_insts * sizeof *live);

            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                uint32_t base = bb_base[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    uint32_t id = base + ii;
                    id_bi[id] = bi;
                    id_ii[id] = ii;
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->dst && in->dst <= nv) {
                        if (def_id[in->dst] == UINT32_MAX) {
                            def_id[in->dst] = id;
                            if (in->op == LI_SLOT_ADDR) address[in->dst] = in;
                        } else {
                            address[in->dst] = NULL;
                            /* Non-SSA duplicate def: conservatively mark both live. */
                            uint32_t prev = def_id[in->dst];
                            if (!live[prev]) { live[prev] = true; wl[wlen++] = prev; }
                            if (!live[id]) { live[id] = true; wl[wlen++] = id; }
                        }
                    }
                }
            }

            /* A live load from a private scalar slot keeps its stores live.
             * Leave ABI slots and all slots with escaped or ambiguous addresses
             * in the ordinary side-effect roots. The index lists use id + 1. */
            const bool *private = lir_private_scalar_slots(arena, f, address);
            uint32_t *stores = arena_alloc(arena, (f->slots.len + 1) * sizeof *stores);
            memset(stores, 0, (f->slots.len + 1) * sizeof *stores);
            uint32_t *next_store = arena_alloc(arena, total_insts * sizeof *next_store);

            /* Mark roots: side-effecting / potentially trapping ops and terminator operands. */
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                uint32_t base = bb_base[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    uint32_t id = base + ii;
                    const LirInst *in = &bb->insts.items[ii];
                    const LirInst *addr = address[in->a];
                    if (in->op == LI_STORE && addr && addr->slot >= first_temp_slot && private[addr->slot]) {
                        next_store[id] = stores[addr->slot];
                        stores[addr->slot] = id + 1;
                        continue;
                    }
                    bool is_root = (in->dst == 0) ||
                        (lir_inst_may_trap(in) &&
                         !(in->op == LI_LOAD && addr));
                    if (is_root && !live[id]) {
                        live[id] = true;
                        wl[wlen++] = id;
                    }
                }
                const LirTerm *t = &bb->term;
                if (t->val && t->val <= nv && def_id[t->val] != UINT32_MAX) {
                    uint32_t did = def_id[t->val];
                    if (!live[did]) { live[did] = true; wl[wlen++] = did; }
                }
                if (t->val2 && t->val2 <= nv && def_id[t->val2] != UINT32_MAX) {
                    uint32_t did = def_id[t->val2];
                    if (!live[did]) { live[did] = true; wl[wlen++] = did; }
                }
            }

            /* Backward mark traversal. */
            while (wlen > 0) {
                uint32_t id = wl[--wlen];
                const LirInst *in = &f->blocks.items[id_bi[id]].insts.items[id_ii[id]];
                if (in->op == LI_LOAD && address[in->a]) {
                    unsigned slot = address[in->a]->slot;
                    while (stores[slot]) {
                        uint32_t store = stores[slot] - 1;
                        stores[slot] = next_store[store];
                        live[store] = true;
                        wl[wlen++] = store;
                    }
                }
                if (in->a && in->a <= nv && def_id[in->a] != UINT32_MAX) {
                    uint32_t did = def_id[in->a];
                    if (!live[did]) { live[did] = true; wl[wlen++] = did; }
                }
                if (in->b && in->b <= nv && def_id[in->b] != UINT32_MAX) {
                    uint32_t did = def_id[in->b];
                    if (!live[did]) { live[did] = true; wl[wlen++] = did; }
                }
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= nv && def_id[av] != UINT32_MAX) {
                            uint32_t did = def_id[av];
                            if (!live[did]) { live[did] = true; wl[wlen++] = did; }
                        }
                    }
                }
            }

            /* Sweep unmarked instructions. */
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                LirBlock *bb = &f->blocks.items[bi];
                uint32_t base = bb_base[bi];
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    if (live[base + ii])
                        bb->insts.items[out_n++] = bb->insts.items[ii];
                    else if (stats)
                        stats->dce_removed++;
                }
                bb->insts.len = out_n;
            }
        }
    }

    /* Pass 6b: Post-DCE Boolean Inversion + Short-Circuit Jump Threading.
     * First folds `v2 = xor(v, 1); br v2 ? T : F` -> `br v ? F : T` when `v` is boolean,
     * then threads any 2-inst `M: %v = load slot_x; br %v, T_true, T_false` exposed after
     * SSA, Prove, Pass 4g if-conversion, and Pass 6 DCE (e.g. `if (!is_digit(c))`),
     * and deletes dead stores to now-unread non-escaping boolean slots. */
    {
        uint32_t nb_h = f->blocks.len;
        nv = f->nvregs;
        uint32_t *tb_slot = arena_alloc(arena, (nb_h + 1) * sizeof *tb_slot);
        bool *hc_is = arena_alloc(arena, (nv + 1) * sizeof *hc_is);
        uint64_t *hc_val = arena_alloc(arena, (nv + 1) * sizeof *hc_val);
        bool *v_is_bool = arena_alloc(arena, (nv + 1) * sizeof *v_is_bool);
        bool *s_is_bool = arena_alloc(arena, (nslots + 1) * sizeof *s_is_bool);
        memset(hc_is, 0, (nv + 1) * sizeof *hc_is);
        memset(v_is_bool, 0, (nv + 1) * sizeof *v_is_bool);
        for (uint32_t s = 0; s < nslots; s++) s_is_bool[s] = slot_ok[s];
        for (uint32_t bi = 0; bi < nb_h; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->dst && in->dst <= nv) {
                    if (in->op == LI_CONST) {
                        hc_is[in->dst] = true; hc_val[in->dst] = in->imm;
                        if (in->imm <= 1) v_is_bool[in->dst] = true;
                    } else if (in->op == LI_ICMP || in->op == LI_FCMP ||
                               in->op == LI_V16_ANY || in->op == LI_V16_ALL) {
                        v_is_bool[in->dst] = true;
                    }
                }
            }
        }
        /* A non-escaping slot is provably boolean if every store to it writes a 0/1 value. */
        for (uint32_t bi = 0; bi < nb_h; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->op == LI_STORE && in->a) {
                    uint32_t s = UINT32_MAX;
                    for (int32_t jj = (int32_t)ii - 1; jj >= 0; jj--) {
                        if (bb->insts.items[jj].dst == in->a) {
                            if (bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0)
                                s = bb->insts.items[jj].slot;
                            break;
                        }
                    }
                    if (s < nslots && (in->ty != LT_I8 || !in->b || in->b > nv || !v_is_bool[in->b]))
                        s_is_bool[s] = false;
                }
            }
        }
        bool any_tb = false;
        for (uint32_t bi = 0; bi < nb_h; bi++) {
            tb_slot[bi] = UINT32_MAX;
            LirBlock *bb = &f->blocks.items[bi];
            /* Fold `v2 = xor.i8(v, 1); br v2 ? T : F` -> `br v ? F : T` when `v` is provably 0/1. */
            if (bb->term.kind == LTERM_BR && bb->term.val && bb->insts.len >= 2) {
                LirInst *last = &bb->insts.items[bb->insts.len - 1];
                if (last->op == LI_XOR && last->ty == LT_I8 && last->dst == bb->term.val &&
                    last->a && last->b && last->a <= nv && last->b <= nv) {
                    LirVReg orig = 0;
                    if (hc_is[last->b] && hc_val[last->b] == 1) orig = last->a;
                    else if (hc_is[last->a] && hc_val[last->a] == 1) orig = last->b;
                    bool orig_bool = (orig && orig <= nv && v_is_bool[orig]);
                    if (!orig_bool && orig) {
                        for (int32_t jj = (int32_t)bb->insts.len - 2; jj >= 0; jj--) {
                            if (bb->insts.items[jj].dst == orig && bb->insts.items[jj].op == LI_LOAD &&
                                bb->insts.items[jj].ty == LT_I8 && bb->insts.items[jj].a) {
                                for (int32_t kk = jj - 1; kk >= 0; kk--) {
                                    if (bb->insts.items[kk].dst == bb->insts.items[jj].a) {
                                        if (bb->insts.items[kk].op == LI_SLOT_ADDR &&
                                            bb->insts.items[kk].imm == 0 &&
                                            bb->insts.items[kk].slot < nslots &&
                                            s_is_bool[bb->insts.items[kk].slot])
                                            orig_bool = true;
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                    }
                    if (orig_bool) {
                        LirBlockId tmp_b = bb->term.target;
                        bb->term.target = bb->term.other;
                        bb->term.other = tmp_b;
                        bb->term.val = orig;
                        bb->insts.len--;
                        if (bb->insts.len > 0 && bb->insts.items[bb->insts.len - 1].op == LI_CONST &&
                            bb->insts.items[bb->insts.len - 1].imm == 1) {
                            LirVReg cv = bb->insts.items[bb->insts.len - 1].dst;
                            bool used = false;
                            for (uint32_t k = 0; k < bb->insts.len - 1; k++) {
                                if (bb->insts.items[k].a == cv || bb->insts.items[k].b == cv) { used = true; break; }
                            }
                            if (!used) bb->insts.len--;
                        }
                    }
                }
            }
            if (bb->term.kind != LTERM_BR || !bb->term.val) continue;
            if (bb->insts.len == 2 &&
                bb->insts.items[0].op == LI_SLOT_ADDR && bb->insts.items[0].imm == 0 &&
                bb->insts.items[1].op == LI_LOAD && bb->insts.items[1].a == bb->insts.items[0].dst &&
                bb->insts.items[1].dst == bb->term.val && bb->insts.items[1].ty == LT_I8) {
                tb_slot[bi] = bb->insts.items[0].slot;
                any_tb = true;
            }
        }
        if (any_tb) {
            bool *v_esc = compute_escaped_vregs(arena, f);
            any_tb = false;
            for (uint32_t bi = 0; bi < nb_h; bi++) {
                if (tb_slot[bi] != UINT32_MAX) {
                    if (block_defs_escape(&f->blocks.items[bi], v_esc, f->nvregs))
                        tb_slot[bi] = UINT32_MAX;
                    else
                        any_tb = true;
                }
            }
        }
        bool any_threaded = false;
        if (any_tb) {
            for (int pass = 0; pass < 3; pass++) {
                bool any_jt = false;
                for (uint32_t bi = 0; bi < nb_h; bi++) {
                    LirBlock *bb = &f->blocks.items[bi];
                    LirTerm *t = &bb->term;
                    if (t->kind == LTERM_BR && t->val) {
                        uint32_t st_slot = UINT32_MAX;
                        for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                            const LirInst *in = &bb->insts.items[ii];
                            if (in->op == LI_STORE && in->ty == LT_I8 && in->b == t->val && in->a) {
                                for (int32_t jj = ii - 1; jj >= 0; jj--) {
                                    if (bb->insts.items[jj].dst == in->a &&
                                        bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0) {
                                        st_slot = bb->insts.items[jj].slot;
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                        if (st_slot != UINT32_MAX) {
                            if (t->target < nb_h && tb_slot[t->target] == st_slot) {
                                LirBlockId nt = f->blocks.items[t->target].term.target;
                                if (nt != t->target) { t->target = nt; any_jt = true; }
                            }
                            if (t->other < nb_h && tb_slot[t->other] == st_slot) {
                                LirBlockId no = f->blocks.items[t->other].term.other;
                                if (no != t->other) { t->other = no; any_jt = true; }
                            }
                        }
                    } else if (t->kind == LTERM_JMP && t->target < nb_h && tb_slot[t->target] != UINT32_MAX) {
                        uint32_t need_slot = tb_slot[t->target];
                        LirVReg stored_v = 0;
                        for (int32_t ii = (int32_t)bb->insts.len - 1; ii >= 0; ii--) {
                            const LirInst *in = &bb->insts.items[ii];
                            if (in->op == LI_CALL || in->op == LI_CALL_INDIRECT) break;
                            if (in->op == LI_STORE && in->ty == LT_I8 && in->a) {
                                uint32_t s = UINT32_MAX;
                                for (int32_t jj = ii - 1; jj >= 0; jj--) {
                                    if (bb->insts.items[jj].dst == in->a &&
                                        bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0) {
                                        s = bb->insts.items[jj].slot;
                                        break;
                                    }
                                }
                                if (s == need_slot) { stored_v = in->b; break; }
                            }
                        }
                        if (stored_v) {
                            const LirTerm *mt = &f->blocks.items[t->target].term;
                            if (stored_v <= nv && hc_is[stored_v]) {
                                t->target = hc_val[stored_v] ? mt->target : mt->other;
                                any_jt = true;
                            } else {
                                t->kind = LTERM_BR;
                                t->val = stored_v;
                                t->target = mt->target;
                                t->other = mt->other;
                                any_jt = true;
                            }
                        }
                    }
                }
                if (any_jt) any_threaded = true;
                else break;
            }
        }
        if (any_threaded) {
            bool *hreach = arena_alloc(arena, (nb_h + 1) * sizeof *hreach);
            uint32_t *hq = arena_alloc(arena, (nb_h + 1) * sizeof *hq);
            memset(hreach, 0, (nb_h + 1) * sizeof *hreach);
            uint32_t hqh = 0, hqt = 0;
            hreach[0] = true; hq[hqt++] = 0;
            while (hqh < hqt) {
                const LirTerm *t = &f->blocks.items[hq[hqh++]].term;
                if ((t->kind == LTERM_JMP || t->kind == LTERM_BR) && t->target < nb_h && !hreach[t->target]) {
                    hreach[t->target] = true; hq[hqt++] = t->target;
                }
                if (t->kind == LTERM_BR && t->other < nb_h && !hreach[t->other]) {
                    hreach[t->other] = true; hq[hqt++] = t->other;
                }
            }
            bool *s_read = arena_alloc(arena, (nslots + 1) * sizeof *s_read);
            memset(s_read, 0, (nslots + 1) * sizeof *s_read);
            for (uint32_t bi = 0; bi < nb_h; bi++) {
                if (!hreach[bi]) continue;
                const LirBlock *bb = &f->blocks.items[bi];
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    const LirInst *in = &bb->insts.items[ii];
                    if (in->op == LI_LOAD && in->a && in->a <= nv) {
                        for (int32_t jj = (int32_t)ii - 1; jj >= 0; jj--) {
                            if (bb->insts.items[jj].dst == in->a) {
                                if (bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].slot < nslots)
                                    s_read[bb->insts.items[jj].slot] = true;
                                break;
                            }
                        }
                    }
                }
            }
            for (uint32_t bi = 0; bi < nb_h; bi++) {
                LirBlock *bb = &f->blocks.items[bi];
                if (!hreach[bi]) { bb->insts.len = 0; bb->term = (LirTerm){ .kind = LTERM_UNREACHABLE }; continue; }
                uint32_t out_n = 0;
                for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                    LirInst in = bb->insts.items[ii];
                    if (in.op == LI_STORE && in.ty == LT_I8 && in.a) {
                        uint32_t s = UINT32_MAX;
                        for (int32_t jj = (int32_t)out_n - 1; jj >= 0; jj--) {
                            if (bb->insts.items[jj].dst == in.a) {
                                if (bb->insts.items[jj].op == LI_SLOT_ADDR && bb->insts.items[jj].imm == 0)
                                    s = bb->insts.items[jj].slot;
                                break;
                            }
                        }
                        if (s < nslots && slot_ok[s] && !s_read[s]) {
                            if (out_n > 0 && bb->insts.items[out_n - 1].dst == in.a &&
                                bb->insts.items[out_n - 1].op == LI_SLOT_ADDR) {
                                bool used_later = false;
                                for (uint32_t kk = ii + 1; kk < bb->insts.len; kk++) {
                                    const LirInst *kn = &bb->insts.items[kk];
                                    if (kn->a == in.a || kn->b == in.a) { used_later = true; break; }
                                }
                                if (!used_later) out_n--;
                            }
                            continue;
                        }
                    }
                    bb->insts.items[out_n++] = in;
                }
                bb->insts.len = out_n;
            }
        }
    }
    bool diamond_merged = select_pure_diamonds(arena, f);
    coalesce_slot_copies(arena, f, first_temp_slot);
    if (diamond_merged) {
        SlotAccessInfo post = lir_scan_slot_accesses(arena, f, true);
        lir_opt_local_cse(arena, f, first_temp_slot, post.eligible, stats);
    }
    fold_guard_chains(arena, f, sets);
    /* Sink single-use LI_ICMP immediately before its sole LI_SELECT consumer in the same block
     * so ARM64/x86-64 backends fuse `cmp + csel/cmov` without materializing a boolean via cset. */
    {
        uint32_t nv_s = f->nvregs;
        uint32_t *uc = arena_alloc(arena, ((size_t)nv_s + 1) * sizeof *uc);
        memset(uc, 0, ((size_t)nv_s + 1) * sizeof *uc);
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            const LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
                const LirInst *in = &bb->insts.items[ii];
                if (in->a && in->a <= nv_s) uc[in->a]++;
                if (in->b && in->b <= nv_s) uc[in->b]++;
                if (lir_has_call_args(in->op)) {
                    for (uint32_t k = 0; k < in->nargs; k++) {
                        LirVReg av = f->call_args.items[in->first_arg + k];
                        if (av && av <= nv_s) uc[av]++;
                    }
                }
            }
            if (bb->term.val && bb->term.val <= nv_s) uc[bb->term.val]++;
            if (bb->term.val2 && bb->term.val2 <= nv_s) uc[bb->term.val2]++;
        }
        for (uint32_t bi = 0; bi < f->blocks.len; bi++) {
            LirBlock *bb = &f->blocks.items[bi];
            for (uint32_t sj = 0; sj < bb->insts.len; sj++) {
                LirInst *sel = &bb->insts.items[sj];
                if (sel->op != LI_SELECT || sel->nargs != 1) continue;
                LirVReg cv = f->call_args.items[sel->first_arg];
                if (!cv || cv > nv_s || uc[cv] != 1) continue;
                int32_t di = -1;
                for (int32_t k = (int32_t)sj - 1; k >= 0; k--) {
                    if (bb->insts.items[k].dst == cv) {
                        if (bb->insts.items[k].op == LI_ICMP) di = k;
                        break;
                    }
                }
                if (di >= 0 && (uint32_t)di + 1 < sj) {
                    LirInst cmp = bb->insts.items[di];
                    memmove(&bb->insts.items[di], &bb->insts.items[di + 1],
                            (sj - 1u - (uint32_t)di) * sizeof cmp);
                    bb->insts.items[sj - 1] = cmp;
                }
            }
        }
    }
}

void lir_opt_func(Arena *arena, LirFunc *f, LirOptStats *stats)
{
    opt_func(arena, f, stats, NULL);
}

void lir_opt_program(Arena *arena, LirProgram *lp, LirOptStats *stats)
{
    if (!lp) return;
    ByteSets sets = {.program = lp};
    for (uint32_t i = 0; i < lp->funcs.len; i++)
        opt_func(arena, lp->funcs.items[i], stats, &sets);
}

void lir_opt_stats_dump(const LirOptStats *s, FILE *out)
{
    if (!s || !out) return;
    fprintf(out,
        "lir-stats: funcs=%llu (empty=%llu) licm_loops=%llu hoisted=%llu skip_call=%llu skip_alias=%llu "
        "cse=%llu cse_loads=%llu cse_inval_call=%llu bounds_elim=%llu ovf_elim=%llu dce=%llu vec_loops=%llu "
        "ssa_slots=%llu ssa_phis=%llu ssa_const=%llu ssa_br=%llu ssa_dstores=%llu ssa_bnd=%llu ssa_ovf=%llu\n",
        (unsigned long long)s->funcs_total,
        (unsigned long long)s->funcs_empty_skipped,
        (unsigned long long)s->licm_loops_seen,
        (unsigned long long)s->licm_hoisted,
        (unsigned long long)s->licm_skipped_call,
        (unsigned long long)s->licm_skipped_alias,
        (unsigned long long)s->cse_eliminated,
        (unsigned long long)s->cse_loads_eliminated,
        (unsigned long long)s->cse_invalidated_call,
        (unsigned long long)s->bounds_eliminated,
        (unsigned long long)s->ovf_eliminated,
        (unsigned long long)s->dce_removed,
        (unsigned long long)s->loops_vectorized,
        (unsigned long long)s->ssa_slots_promoted,
        (unsigned long long)s->ssa_phis_inserted,
        (unsigned long long)s->ssa_consts_folded,
        (unsigned long long)s->ssa_branches_folded,
        (unsigned long long)s->ssa_dead_stores,
        (unsigned long long)s->ssa_bounds_elim,
        (unsigned long long)s->ssa_ovf_elim);
}


bool lir_is_cold_callee(const char *sym)
{
    if (!sym) return false;
    return strcmp(sym, "bhop_errbox_new") == 0 ||
           strcmp(sym, "bhop_trace_push") == 0 ||
           strncmp(sym, "bhop_panic", 10) == 0 ||
           strcmp(sym, "bhop_oob") == 0 ||
           strcmp(sym, "bhop_div0") == 0 ||
           strcmp(sym, "bhop_ovf") == 0 ||
           strcmp(sym, "bhop_buf_resize") == 0 ||
           strncmp(sym, "bhop_assert", 11) == 0;
}

uint8_t *lir_loop_depths(Arena *arena, const LirFunc *f, int32_t **dominators, bool **headers)
{
    uint32_t nblks = f->blocks.len;
    uint8_t *loop_depth = arena_alloc(arena, nblks + 1);
    memset(loop_depth, 0, nblks + 1);
    uint32_t *pcnt = arena_alloc(arena, (nblks + 1) * sizeof *pcnt);
    memset(pcnt, 0, (nblks + 1) * sizeof *pcnt);
    for (uint32_t bi = 0; bi < nblks; bi++) {
        const LirTerm *t = &f->blocks.items[bi].term;
        if (t->kind == LTERM_JMP && t->target < nblks) pcnt[t->target]++;
        else if (t->kind == LTERM_BR) {
            if (t->target < nblks) pcnt[t->target]++;
            if (t->other < nblks && t->other != t->target) pcnt[t->other]++;
        }
    }
    uint32_t *poff = arena_alloc(arena, (nblks + 1) * sizeof *poff);
    poff[0] = 0;
    for (uint32_t bi = 0; bi < nblks; bi++) poff[bi + 1] = poff[bi] + pcnt[bi];
    uint32_t *preds = arena_alloc(arena, (poff[nblks] + 1) * sizeof *preds);
    uint32_t *pfill = arena_alloc(arena, (nblks + 1) * sizeof *pfill);
    memcpy(pfill, poff, (nblks + 1) * sizeof *pfill);
    for (uint32_t bi = 0; bi < nblks; bi++) {
        const LirTerm *t = &f->blocks.items[bi].term;
        if (t->kind == LTERM_JMP && t->target < nblks) preds[pfill[t->target]++] = bi;
        else if (t->kind == LTERM_BR) {
            if (t->target < nblks) preds[pfill[t->target]++] = bi;
            if (t->other < nblks && t->other != t->target) preds[pfill[t->other]++] = bi;
        }
    }
    /* Exact Cooper-Harvey-Kennedy RPO + immediate dominators for true natural loops
     * (an edge u -> h is a backedge iff h dominates u; raw block IDs are not in RPO after inlining!). */
    uint32_t *rpo = arena_alloc(arena, (nblks + 1) * sizeof *rpo);
    int32_t *rpo_num = arena_alloc(arena, (nblks + 1) * sizeof *rpo_num);
    uint8_t *dvis = arena_alloc(arena, (nblks + 1) * sizeof *dvis);
    uint32_t *dfs_b = arena_alloc(arena, (nblks + 1) * sizeof *dfs_b);
    uint8_t *dfs_s = arena_alloc(arena, (nblks + 1) * sizeof *dfs_s);
    for (uint32_t i = 0; i < nblks; i++) { rpo_num[i] = -1; dvis[i] = 0; }
    uint32_t dsp = 0, nrpo = 0;
    if (nblks > 0) { dvis[0] = 1; dfs_b[dsp] = 0; dfs_s[dsp] = 0; dsp++; }
    while (dsp > 0) {
        uint32_t b = dfs_b[dsp - 1];
        uint8_t st = dfs_s[dsp - 1]++;
        const LirTerm *t = &f->blocks.items[b].term;
        uint32_t succ = UINT32_MAX;
        if (st == 0 && (t->kind == LTERM_JMP || t->kind == LTERM_BR)) succ = t->target;
        else if (st == 1 && t->kind == LTERM_BR) succ = t->other;
        else { dsp--; rpo[nrpo++] = b; continue; }
        if (succ < nblks && !dvis[succ]) {
            dvis[succ] = 1; dfs_b[dsp] = succ; dfs_s[dsp] = 0; dsp++;
        }
    }
    for (uint32_t i = 0; i < nrpo / 2; i++) {
        uint32_t tmp = rpo[i]; rpo[i] = rpo[nrpo - 1 - i]; rpo[nrpo - 1 - i] = tmp;
    }
    for (uint32_t i = 0; i < nrpo; i++) rpo_num[rpo[i]] = (int32_t)i;
    int32_t *idom = arena_alloc(arena, (nblks + 1) * sizeof *idom);
    for (uint32_t i = 0; i < nblks; i++) idom[i] = -1;
    if (nblks > 0) idom[0] = 0;
    for (;;) {
        bool ch = false;
        for (uint32_t ri = 1; ri < nrpo; ri++) {
            uint32_t b = rpo[ri];
            int32_t nid = -1;
            for (uint32_t pi = poff[b]; pi < poff[b + 1]; pi++) {
                uint32_t p = preds[pi];
                if (idom[p] < 0) continue;
                if (nid < 0) { nid = (int32_t)p; }
                else {
                    int32_t f1 = (int32_t)p, f2 = nid;
                    while (f1 != f2) {
                        while (rpo_num[f1] > rpo_num[f2]) f1 = idom[f1];
                        while (rpo_num[f2] > rpo_num[f1]) f2 = idom[f2];
                    }
                    nid = f1;
                }
            }
            if (nid >= 0 && idom[b] != nid) { idom[b] = nid; ch = true; }
        }
        if (!ch) break;
    }

    uint32_t *lq = arena_alloc(arena, (nblks + 1) * sizeof *lq);
    bool *lvis = arena_alloc(arena, (nblks + 1) * sizeof *lvis);
    bool *hdr_done = arena_alloc(arena, (nblks + 1) * sizeof *hdr_done);
    memset(hdr_done, 0, (nblks + 1) * sizeof *hdr_done);
    for (uint32_t bi = 0; bi < nblks; bi++) {
        if (idom[bi] < 0) continue;
        const LirTerm *t = &f->blocks.items[bi].term;
        uint32_t hs[2] = { UINT32_MAX, UINT32_MAX };
        if ((t->kind == LTERM_JMP || t->kind == LTERM_BR) && t->target < nblks) hs[0] = t->target;
        if (t->kind == LTERM_BR && t->other < nblks && t->other != hs[0]) hs[1] = t->other;
        for (int k = 0; k < 2; k++) {
            uint32_t h = hs[k];
            if (h == UINT32_MAX || hdr_done[h] || idom[h] < 0) continue;
            int32_t cur = (int32_t)bi;
            while (cur >= 0 && (uint32_t)cur != h && cur != 0) cur = idom[cur];
            if ((uint32_t)cur != h) continue;
            hdr_done[h] = true;
            memset(lvis, 0, nblks * sizeof *lvis);
            lvis[h] = true;
            uint32_t qt = 0;
            for (uint32_t u = 0; u < nblks; u++) {
                if (idom[u] < 0) continue;
                const LirTerm *ut = &f->blocks.items[u].term;
                bool is_edge = ((ut->kind == LTERM_JMP || ut->kind == LTERM_BR) && ut->target == h) ||
                               (ut->kind == LTERM_BR && ut->other == h);
                if (!is_edge) continue;
                int32_t dc = (int32_t)u;
                while (dc >= 0 && (uint32_t)dc != h && dc != 0) dc = idom[dc];
                if ((uint32_t)dc == h && !lvis[u]) { lvis[u] = true; lq[qt++] = u; }
            }
            for (uint32_t qh = 0; qh < qt; qh++) {
                uint32_t cblk = lq[qh];
                for (uint32_t pi = poff[cblk]; pi < poff[cblk + 1]; pi++) {
                    uint32_t pr = preds[pi];
                    if (idom[pr] >= 0 && !lvis[pr]) { lvis[pr] = true; lq[qt++] = pr; }
                }
            }
            for (uint32_t b = 0; b < nblks; b++) {
                if (lvis[b] && loop_depth[b] < 255) loop_depth[b]++;
            }
        }
    }
    if (dominators) *dominators = idom;
    if (headers) *headers = hdr_done;
    return loop_depth;
}

uint32_t lir_layout_blocks(Arena *arena, const LirFunc *f, const uint8_t *loop_depth, uint32_t *order)
{
    uint32_t nblks = f->blocks.len;
    /* Greedy hot-trace basic-block layout: keeps fallthrough hot paths contiguous
     * (pushing cold `List.grow` / call blocks out-of-line) and skips unreachable blocks! */
    bool *placed = arena_alloc(arena, (nblks + 1) * sizeof *placed);
    bool *bb_has_call = arena_alloc(arena, (nblks + 1) * sizeof *bb_has_call);
    bool *bb_cold = arena_alloc(arena, (nblks + 1) * sizeof *bb_cold);
    memset(placed, 0, (nblks + 1) * sizeof *placed);
    memset(bb_has_call, 0, (nblks + 1) * sizeof *bb_has_call);
    memset(bb_cold, 0, (nblks + 1) * sizeof *bb_cold);
    for (uint32_t bi = 0; bi < nblks; bi++) {
        const LirBlock *bb = &f->blocks.items[bi];
        if (bb->term.kind == LTERM_UNREACHABLE) bb_cold[bi] = true;
        for (uint32_t ii = 0; ii < bb->insts.len; ii++) {
            const LirInst *in = &bb->insts.items[ii];
            uint8_t op = in->op;
            if (op == LI_CALL || op == LI_CALL_INDIRECT || op == LI_TRAP)
                bb_has_call[bi] = true;
            if (op == LI_TRAP || (op == LI_CALL && lir_is_cold_callee(in->callee)))
                bb_cold[bi] = true;
        }
    }
    for (int cpass = 0; cpass < 4; cpass++) {
        bool cchg = false;
        for (uint32_t bi = 1; bi < nblks; bi++) {
            if (bb_cold[bi]) continue;
            const LirTerm *t = &f->blocks.items[bi].term;
            if (t->kind == LTERM_JMP && t->target < nblks && bb_cold[t->target]) {
                bb_cold[bi] = true; cchg = true;
            } else if (t->kind == LTERM_BR &&
                       t->target < nblks && bb_cold[t->target] &&
                       t->other < nblks && bb_cold[t->other]) {
                bb_cold[bi] = true; cchg = true;
            }
        }
        if (!cchg) break;
    }
    uint32_t nemit = 0;
    uint32_t *hot_work = arena_alloc(arena, (nblks + 1) * sizeof *hot_work);
    uint32_t *cold_work = arena_alloc(arena, (nblks + 1) * sizeof *cold_work);
    uint32_t htop = 0, ctop = 0;
    if (nblks > 0) hot_work[htop++] = 0;
    while (htop > 0 || ctop > 0) {
        uint32_t cur = (htop > 0) ? hot_work[--htop] : cold_work[--ctop];
        while (cur < nblks && !placed[cur]) {
            placed[cur] = true;
            order[nemit++] = cur;
            const LirTerm *t = &f->blocks.items[cur].term;
            if (t->kind == LTERM_JMP) {
                uint32_t nxt = t->target;
                if (nxt < nblks && !placed[nxt] && !bb_cold[cur] && bb_cold[nxt]) {
                    cold_work[ctop++] = nxt;
                    break;
                }
                cur = nxt;
            } else if (t->kind == LTERM_BR) {
                uint32_t a = t->target, b = t->other;
                bool a_ok = (a < nblks && !placed[a]);
                bool b_ok = (b < nblks && !placed[b]);
                if (a_ok && b_ok) {
                    if (bb_cold[a] && !bb_cold[b]) {
                        cold_work[ctop++] = a;
                        cur = b;
                    } else if (!bb_cold[a] && bb_cold[b]) {
                        cold_work[ctop++] = b;
                        cur = a;
                    } else if (a != b && !bb_cold[a] && !bb_cold[b] &&
                               f->blocks.items[a].term.kind == LTERM_JMP &&
                               f->blocks.items[b].term.kind == LTERM_JMP &&
                               f->blocks.items[a].term.target == f->blocks.items[b].term.target &&
                               !bb_has_call[a] && !bb_has_call[b] &&
                               f->blocks.items[a].term.target < nblks &&
                               !placed[f->blocks.items[a].term.target]) {
                        /* Keep both arms of a hot diamond inline before their common join:
                         * `cur` falls through to `a` (which jumps to `join`), followed immediately
                         * by `b` (which falls straight through to `join`), at most 1 branch per arm! */
                        placed[a] = true;
                        order[nemit++] = a;
                        cur = b;
                    } else {
                        uint32_t *dst_w = bb_cold[a] ? cold_work : hot_work;
                        uint32_t *dst_top = bb_cold[a] ? &ctop : &htop;
                        /* Prefer deeper loop, non-call, loop-back-edge, non-exit successor as fallthrough! */
                        uint8_t da = loop_depth ? loop_depth[a] : 0;
                        uint8_t db = loop_depth ? loop_depth[b] : 0;
                        bool a_exit = (f->blocks.items[a].term.kind == LTERM_RET || f->blocks.items[a].term.kind == LTERM_UNREACHABLE);
                        bool b_exit = (f->blocks.items[b].term.kind == LTERM_RET || f->blocks.items[b].term.kind == LTERM_UNREACHABLE);
                        bool a_back = (f->blocks.items[a].term.kind == LTERM_JMP && f->blocks.items[a].term.target <= cur);
                        bool b_back = (f->blocks.items[b].term.kind == LTERM_JMP && f->blocks.items[b].term.target <= cur);
                        if (da > db) {
                            dst_w[(*dst_top)++] = b;
                            cur = a;
                        } else if (db > da) {
                            dst_w[(*dst_top)++] = a;
                            cur = b;
                        } else if (bb_has_call[a] && !bb_has_call[b]) {
                            dst_w[(*dst_top)++] = a;
                            cur = b;
                        } else if (!bb_has_call[a] && bb_has_call[b]) {
                            dst_w[(*dst_top)++] = b;
                            cur = a;
                        } else if (a_back && !b_back) {
                            dst_w[(*dst_top)++] = b;
                            cur = a;
                        } else if (!a_back && b_back) {
                            dst_w[(*dst_top)++] = a;
                            cur = b;
                        } else if (!a_exit && b_exit) {
                            dst_w[(*dst_top)++] = b;
                            cur = a;
                        } else {
                            dst_w[(*dst_top)++] = a;
                            cur = b;
                        }
                    }
                } else if (b_ok) {
                    if (!bb_cold[cur] && bb_cold[b]) { cold_work[ctop++] = b; break; }
                    cur = b;
                } else if (a_ok) {
                    if (!bb_cold[cur] && bb_cold[a]) { cold_work[ctop++] = a; break; }
                    cur = a;
                } else {
                    break;
                }
            } else {
                break;
            }
        }
    }
    return nemit;
}
