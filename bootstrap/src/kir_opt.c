/* KIR-level middle-end optimizations (run on KirProgram before backend lowering).
 *
 * Pass 1: Static Drop Elaboration (3-state definite-move forward dataflow).
 * Tracks every pure drop-flag local across the KIR CFG in the 2-bit lattice
 * { BOT=0, FALSE=1, TRUE=2, MAYBE=3 } with join = bitwise OR:
 *   - KS_DROP with provably FALSE flag -> deleted completely.
 *   - KS_DROP with provably TRUE  flag -> made unconditional (st->local = 0).
 *   - Dead KS_ASSIGNs to drop flags no longer referenced by any KS_DROP -> deleted.
 * When structured concurrency is present in the program, any drop flag that is
 * TRUE or MAYBE at a call/runtime/format statement is conservatively preserved
 * so stack-threaded cancellation cleanup (bhop_frec) remains exact.
 *
 * Pass 2: Retain+Drop Elision (last-use retained copy -> move).
 * Turns `dst = copy src retained; ...; drop(src)` (with unconditional drop and
 * no intervening use/side-effect) into `dst = move src; ...;`, eliminating both
 * the refcount increment/decrement pair and the drop.
 *
 * Pass 3: Destination & Copy Propagation (iterated to fixed point).
 *   3A. Destination propagation (intra-block and single-pred cross-block):
 *       Redirects single-def, single-use locals (including user variables and
 *       `KR_ERR_OK` payloads) directly into their move/copy destination, or
 *       sinks a pure non-trapping def past an intervening `drop(dst)`.
 *   3B. Forward copy/move propagation:
 *       Replaces uses of redundant `x = copy/move src` locals with `src` when
 *       `src` is unmodified and not dropped across `x`'s live range. */
#include "kir.h"

#include <string.h>

enum {
    DF_BOT   = 0,
    DF_FALSE = 1,
    DF_TRUE  = 2,
    DF_MAYBE = 3,
};

static bool is_const_bool_assign(const KirBody *kb, const KirStmt *st, bool *out_val)
{
    if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj != 0)
        return false;
    if (st->rv.kind != KR_USE || st->rv.nops != 1 || (st->rv.flags & KRF_RETAIN))
        return false;
    const KirOperand *op = &kb->operands.items[st->rv.first_op];
    if (op->kind != KO_CONST)
        return false;
    const ConstValue *cv = &kb->consts.items[op->konst];
    if (cv->kind != CV_BOOL)
        return false;
    *out_val = (cv->mag != 0);
    return true;
}

static bool stmt_may_cancel(const KirStmt *st)
{
    if (st->kind == KS_RUNTIME || st->kind == KS_FORMAT)
        return true;
    if (st->kind == KS_ASSIGN && (st->rv.kind == KR_CALL || st->rv.kind == KR_DYN_CALL))
        return true;
    return false;
}

static bool stmt_may_touch_mem(const KirStmt *st)
{
    switch (st->kind) {
    case KS_ASSIGN:
        if (st->rv.kind == KR_CALL || st->rv.kind == KR_DYN_CALL || st->rv.kind == KR_BUF ||
            st->rv.kind == KR_MANAGED || st->rv.kind == KR_TO_ERROR || st->rv.kind == KR_GPU_OP)
            return true;
        if (st->place.base_kind == KB_GLOBAL)
            return true;
        return false;
    case KS_RUNTIME:
    case KS_FORMAT:
    case KS_DROP:
    case KS_KPRINT:
    case KS_PANIC:
    case KS_ONCE:
    case KS_TRACE:
    case KS_BARRIER:
        return true;
    default:
        return false;
    }
}

static void kir_elaborate_drops_body(Arena *arena, KirBody *kb, bool has_concurrency)
{
    uint32_t nb = kb->blocks.len;
    uint32_t nl = kb->locals.len;
    if (nb == 0 || nl <= kb->nparams + 1)
        return;

    /* 1. Identify pure drop-flag locals: referenced as KS_DROP.local, never read or
     *    address-taken, and only ever assigned boolean constants. */
    bool *seen_as_flag = arena_alloc(arena, nl * sizeof *seen_as_flag);
    bool *flag_bad = arena_alloc(arena, nl * sizeof *flag_bad);
    memset(seen_as_flag, 0, nl * sizeof *seen_as_flag);
    memset(flag_bad, 0, nl * sizeof *flag_bad);
    for (uint32_t l = 0; l <= kb->nparams && l < nl; l++)
        flag_bad[l] = true;

    for (uint32_t bi = 0; bi < nb; bi++) {
        const KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_DROP) {
                if (st->local && st->local < nl)
                    seen_as_flag[st->local] = true;
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl)
                    flag_bad[st->place.base] = true;
            } else if (st->kind == KS_ASSIGN) {
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl) {
                    bool bv = false;
                    if (!is_const_bool_assign(kb, st, &bv))
                        flag_bad[st->place.base] = true;
                }
                if ((st->rv.kind == KR_REF || st->rv.kind == KR_SLICE ||
                     st->rv.kind == KR_DISCRIMINANT || st->rv.kind == KR_DYN) &&
                    st->rv.place.base_kind == KB_LOCAL && st->rv.place.base < nl) {
                    flag_bad[st->rv.place.base] = true;
                }
            } else if (st->kind == KS_FORMAT || st->kind == KS_TRACE) {
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl)
                    flag_bad[st->place.base] = true;
            }
        }
    }
    for (uint32_t oi = 0; oi < kb->operands.len; oi++) {
        const KirOperand *op = &kb->operands.items[oi];
        if ((op->kind == KO_COPY || op->kind == KO_MOVE) &&
            op->place.base_kind == KB_LOCAL && op->place.base < nl) {
            flag_bad[op->place.base] = true;
        }
    }

    uint32_t *local_to_fi = arena_alloc(arena, nl * sizeof *local_to_fi);
    uint32_t nf = 0;
    for (uint32_t l = 0; l < nl; l++) {
        if (seen_as_flag[l] && !flag_bad[l])
            local_to_fi[l] = nf++;
        else
            local_to_fi[l] = UINT32_MAX;
    }
    if (nf == 0)
        return;

    /* 2. Forward 3-state definite-drop-flag dataflow to fixed point. */
    uint8_t *in_st = arena_alloc(arena, (size_t)nb * nf * sizeof *in_st);
    memset(in_st, DF_BOT, (size_t)nb * nf * sizeof *in_st);
    for (uint32_t f = 0; f < nf; f++)
        in_st[f] = DF_FALSE; /* entry of bb0: all drop flags start false */

    uint8_t *cur = arena_alloc(arena, nf * sizeof *cur);
    bool *in_wl = arena_alloc(arena, nb * sizeof *in_wl);
    uint32_t *wl = arena_alloc(arena, nb * sizeof *wl);
    memset(in_wl, 0, nb * sizeof *in_wl);
    uint32_t wtop = 0;
    in_wl[0] = true;
    wl[wtop++] = 0;

    while (wtop > 0) {
        uint32_t bi = wl[--wtop];
        in_wl[bi] = false;

        memcpy(cur, in_st + (size_t)bi * nf, nf);
        const KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.base < nl) {
                uint32_t fi = local_to_fi[st->place.base];
                if (fi != UINT32_MAX) {
                    bool bv = false;
                    is_const_bool_assign(kb, st, &bv);
                    cur[fi] = bv ? DF_TRUE : DF_FALSE;
                }
            } else if (st->kind == KS_DROP && st->local && st->local < nl) {
                uint32_t fi = local_to_fi[st->local];
                if (fi != UINT32_MAX)
                    cur[fi] = DF_FALSE;
            }
        }

        const KirTerm *t = &bb->term;
        uint32_t nsucc = 0;
        uint32_t succ_buf[4];
        const KirCase *cases = NULL;
        uint32_t ncases = 0;
        if (t->kind == KT_GOTO) {
            succ_buf[nsucc++] = t->target;
        } else if (t->kind == KT_BRANCH) {
            succ_buf[nsucc++] = t->target;
            succ_buf[nsucc++] = t->other;
        } else if (t->kind == KT_SWITCH) {
            succ_buf[nsucc++] = t->other;
            cases = t->cases.items;
            ncases = t->cases.len;
        }
        uint32_t total_s = nsucc + ncases;
        for (uint32_t k = 0; k < total_s; k++) {
            uint32_t succ = (k < nsucc) ? succ_buf[k] : cases[k - nsucc].target;
            if (succ >= nb) continue;
            uint8_t *dst = in_st + (size_t)succ * nf;
            bool changed = false;
            for (uint32_t f = 0; f < nf; f++) {
                uint8_t nv = (uint8_t)(dst[f] | cur[f]);
                if (nv != dst[f]) {
                    dst[f] = nv;
                    changed = true;
                }
            }
            if (changed && !in_wl[succ]) {
                in_wl[succ] = true;
                wl[wtop++] = succ;
            }
        }
    }

    /* 3. Under structured concurrency, preserve any drop flag that may be true across
     *    a call/runtime/format statement so bhop_frec cancellation unwind stays exact. */
    bool *flag_live_cancel = arena_alloc(arena, nf * sizeof *flag_live_cancel);
    memset(flag_live_cancel, 0, nf * sizeof *flag_live_cancel);
    if (has_concurrency) {
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (in_st[(size_t)bi * nf] == DF_BOT) continue;
            memcpy(cur, in_st + (size_t)bi * nf, nf);
            const KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (stmt_may_cancel(st)) {
                    for (uint32_t f = 0; f < nf; f++) {
                        if (cur[f] & DF_TRUE)
                            flag_live_cancel[f] = true;
                    }
                }
                if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.base < nl) {
                    uint32_t fi = local_to_fi[st->place.base];
                    if (fi != UINT32_MAX) {
                        bool bv = false;
                        is_const_bool_assign(kb, st, &bv);
                        cur[fi] = bv ? DF_TRUE : DF_FALSE;
                    }
                } else if (st->kind == KS_DROP && st->local && st->local < nl) {
                    uint32_t fi = local_to_fi[st->local];
                    if (fi != UINT32_MAX)
                        cur[fi] = DF_FALSE;
                }
            }
        }
    }

    /* 4. Rewrite KS_DROP statements using converged dataflow state. */
    bool *flag_still_used = arena_alloc(arena, nf * sizeof *flag_still_used);
    memset(flag_still_used, 0, nf * sizeof *flag_still_used);
    for (uint32_t bi = 0; bi < nb; bi++) {
        if (in_st[(size_t)bi * nf] == DF_BOT) continue;
        memcpy(cur, in_st + (size_t)bi * nf, nf);
        KirBlock *bb = &kb->blocks.items[bi];
        uint32_t out_n = 0;
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            KirStmt st = bb->stmts.items[si];
            if (st.kind == KS_ASSIGN && st.place.base_kind == KB_LOCAL && st.place.base < nl) {
                uint32_t fi = local_to_fi[st.place.base];
                if (fi != UINT32_MAX) {
                    bool bv = false;
                    is_const_bool_assign(kb, &st, &bv);
                    cur[fi] = bv ? DF_TRUE : DF_FALSE;
                }
                bb->stmts.items[out_n++] = st;
            } else if (st.kind == KS_DROP && st.local && st.local < nl) {
                uint32_t fi = local_to_fi[st.local];
                if (fi != UINT32_MAX && !flag_live_cancel[fi]) {
                    uint8_t s = cur[fi];
                    cur[fi] = DF_FALSE;
                    if (s == DF_FALSE) {
                        /* Provably dead drop: delete completely! */
                        continue;
                    }
                    if (s == DF_TRUE) {
                        /* Provably live drop: make unconditional (no runtime flag)! */
                        st.local = 0;
                        bb->stmts.items[out_n++] = st;
                        continue;
                    }
                    flag_still_used[fi] = true;
                } else if (fi != UINT32_MAX) {
                    cur[fi] = DF_FALSE;
                    flag_still_used[fi] = true;
                }
                bb->stmts.items[out_n++] = st;
            } else {
                bb->stmts.items[out_n++] = st;
            }
        }
        bb->stmts.len = out_n;
    }

    /* 5. Delete dead KS_ASSIGN statements to drop flags no longer referenced by any KS_DROP. */
    bool any_dead_flag = false;
    for (uint32_t f = 0; f < nf; f++) {
        if (!flag_still_used[f] && !flag_live_cancel[f]) {
            any_dead_flag = true;
            break;
        }
    }
    if (!any_dead_flag)
        return;

    for (uint32_t bi = 0; bi < nb; bi++) {
        KirBlock *bb = &kb->blocks.items[bi];
        uint32_t out_n = 0;
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            KirStmt st = bb->stmts.items[si];
            if (st.kind == KS_ASSIGN && st.place.base_kind == KB_LOCAL && st.place.base < nl) {
                uint32_t fi = local_to_fi[st.place.base];
                if (fi != UINT32_MAX && !flag_still_used[fi] && !flag_live_cancel[fi])
                    continue;
            }
            bb->stmts.items[out_n++] = st;
        }
        bb->stmts.len = out_n;
    }
}

/* ---- Helpers for Pass 2 & Pass 3 ----------------------------------------- */

static bool place_mentions_local(const KirBody *kb, const KirPlace *p, LocalId l)
{
    if (p->base_kind == KB_LOCAL && p->base == l)
        return true;
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pr = &kb->projs.items[p->first_proj + i];
        if (pr->kind == KP_INDEX && pr->a == l)
            return true;
    }
    return false;
}

static bool place_may_access_indirect_storage(const KirBody *kb, const KirPlace *p)
{
    if (p->base_kind == KB_GLOBAL) return true;
    if (p->base_kind == KB_LOCAL &&
        (kb->locals.items[p->base].by_ref || kb->locals.items[p->base].by_pointer)) return true;
    /* Indexing a buffer or slice reads through it. The owning local can
     * remain unchanged while a call or destructor invalidates its storage. */
    for (uint32_t i = 0; i < p->nproj; i++) {
        uint8_t kind = kb->projs.items[p->first_proj + i].kind;
        if (kind == KP_DEREF || kind == KP_INDEX) return true;
    }
    return false;
}

static bool ops_mention_local(const KirBody *kb, uint32_t first, uint32_t n, LocalId l)
{
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &kb->operands.items[first + i];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && place_mentions_local(kb, &o->place, l))
            return true;
    }
    return false;
}

/* True if statement `st` reads, writes, takes address of, or drops local `l`. */
static bool stmt_mentions_local(const KirBody *kb, const KirStmt *st, LocalId l)
{
    switch (st->kind) {
    case KS_ASSIGN:
        if (place_mentions_local(kb, &st->place, l))
            return true;
        if (kir_rvalue_has_place(&st->rv) && place_mentions_local(kb, &st->rv.place, l))
            return true;
        if (ops_mention_local(kb, st->rv.first_op, st->rv.nops, l))
            return true;
        return false;
    case KS_DROP:
        if (place_mentions_local(kb, &st->place, l))
            return true;
        if (st->local == l)
            return true;
        return false;
    case KS_TRACE:
    case KS_FORMAT:
        if (place_mentions_local(kb, &st->place, l))
            return true;
        return ops_mention_local(kb, st->first_op, st->nops, l);
    case KS_STORAGE_DEAD:
        return false;
    default:
        return ops_mention_local(kb, st->first_op, st->nops, l);
    }
}

/* True if statement `st` writes, takes address of, or drops local `l`. */
static bool stmt_writes_or_drops_local(const KirBody *kb, const KirStmt *st, LocalId l,
                                       bool ignore_cond_drop)
{
    switch (st->kind) {
    case KS_ASSIGN:
        if (st->place.base_kind == KB_LOCAL && st->place.base == l) {
            /* If the write goes through KP_DEREF (*l = ...), l itself isn't overwritten;
             * otherwise l's storage is modified. */
            bool has_deref = false;
            for (uint32_t i = 0; i < st->place.nproj; i++) {
                if (kb->projs.items[st->place.first_proj + i].kind == KP_DEREF) {
                    has_deref = true;
                    break;
                }
            }
            if (!has_deref)
                return true;
        }
        if ((st->rv.kind == KR_REF || st->rv.kind == KR_SLICE || st->rv.kind == KR_DYN ||
             (st->rv.kind == KR_VIEW && st->rv.op == KV_OF_ARRAY)) &&
            st->rv.place.base_kind == KB_LOCAL && st->rv.place.base == l)
            return true;
        return false;
    case KS_DROP:
        if (st->place.base_kind == KB_LOCAL && st->place.base == l) {
            if (ignore_cond_drop && st->local != 0)
                return false;
            return true;
        }
        return false;
    default:
        return false;
    }
}

static bool rvalue_is_pure_sinkable(const KirBody *kb, const KirRvalue *rv, bool *reads_mem)
{
    *reads_mem = false;
    switch (rv->kind) {
    case KR_USE:
        if (rv->flags & (KRF_RETAIN | KRF_FIXED | KRF_ALIAS))
            return false;
        break;
    case KR_AGGREGATE:
    case KR_OPT_SOME:
    case KR_OPT_NULL:
    case KR_OPT_IS_SOME:
    case KR_ERR_OK:
    case KR_ERR_IS_ERR:
    case KR_LEN:
    case KR_DISCRIMINANT:
    case KR_RANGE:
    case KR_FN_VALUE:
    case KR_DYN_UPCAST:
        break;
    case KR_UNARY:
        if (rv->flags & KRF_CHECKED)
            return false;
        break;
    case KR_BINARY:
        if ((rv->flags & KRF_CHECKED) || rv->op == BOP_DIV || rv->op == BOP_REM)
            return false;
        break;
    case KR_CAST:
        if (rv->flags & KRF_CHECKED)
            return false;
        break;
    default:
        return false;
    }
    if (kir_rvalue_has_place(rv) && place_may_access_indirect_storage(kb, &rv->place))
        *reads_mem = true;
    for (uint32_t i = 0; i < rv->nops; i++) {
        const KirOperand *o = &kb->operands.items[rv->first_op + i];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && place_may_access_indirect_storage(kb, &o->place))
            *reads_mem = true;
    }
    return true;
}

static bool rvalue_mentions_local(const KirBody *kb, const KirRvalue *rv, LocalId l)
{
    if (kir_rvalue_has_place(rv) && place_mentions_local(kb, &rv->place, l))
        return true;
    return ops_mention_local(kb, rv->first_op, rv->nops, l);
}

static bool rvalue_inputs_clobbered_by_stmt(const KirBody *kb, const KirRvalue *rv,
                                            bool rv_reads_mem, const KirStmt *st)
{
    if (rv_reads_mem) {
        if (stmt_may_touch_mem(st))
            return true;
        if (st->kind == KS_ASSIGN && place_may_access_indirect_storage(kb, &st->place))
            return true;
    }
    if (kir_rvalue_has_place(rv)) {
        if (rv->place.base_kind == KB_LOCAL &&
            stmt_writes_or_drops_local(kb, st, rv->place.base, false))
            return true;
        for (uint32_t i = 0; i < rv->place.nproj; i++) {
            const KirProj *pr = &kb->projs.items[rv->place.first_proj + i];
            if (pr->kind == KP_INDEX && stmt_writes_or_drops_local(kb, st, pr->a, false))
                return true;
        }
    }
    for (uint32_t i = 0; i < rv->nops; i++) {
        const KirOperand *o = &kb->operands.items[rv->first_op + i];
        if (o->kind == KO_COPY || o->kind == KO_MOVE) {
            if (o->place.base_kind == KB_LOCAL &&
                stmt_writes_or_drops_local(kb, st, o->place.base, false))
                return true;
            for (uint32_t j = 0; j < o->place.nproj; j++) {
                const KirProj *pr = &kb->projs.items[o->place.first_proj + j];
                if (pr->kind == KP_INDEX && stmt_writes_or_drops_local(kb, st, pr->a, false))
                    return true;
            }
        }
    }
    return false;
}

/* ---- Pass 2: Intra-block Retain+Drop Elision ----------------------------- */

static void kir_elide_retain_drop_body(Arena *arena, const KirProgram *kp, KirBody *kb,
                                       bool has_concurrency)
{
    uint32_t nb = kb->blocks.len;
    uint32_t nl = kb->locals.len;
    if (nb == 0 || nl <= kb->nparams + 1)
        return;

    bool *addr_taken = arena_alloc(arena, nl * sizeof *addr_taken);
    memset(addr_taken, 0, nl * sizeof *addr_taken);
    for (uint32_t i = 0; i < kb->parts.len; i++)
        if (kb->parts.items[i].owner < nl)
            addr_taken[kb->parts.items[i].owner] = true;
    for (uint32_t bi = 0; bi < nb; bi++) {
        const KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN &&
                (st->rv.kind == KR_REF || st->rv.kind == KR_SLICE || st->rv.kind == KR_DYN ||
                 (st->rv.kind == KR_VIEW && st->rv.op == KV_OF_ARRAY)) &&
                st->rv.place.base_kind == KB_LOCAL && st->rv.place.base < nl) {
                addr_taken[st->rv.place.base] = true;
            }
        }
    }

    for (uint32_t bi = 0; bi < nb; bi++) {
        KirBlock *bb = &kb->blocks.items[bi];
        bool changed = false;
        for (uint32_t i = 0; i < bb->stmts.len; i++) {
            KirStmt *st = &bb->stmts.items[i];
            if (st->kind != KS_ASSIGN || st->rv.kind != KR_USE || st->rv.nops != 1)
                continue;
            if (!(st->rv.flags & KRF_RETAIN) || (st->rv.flags & KRF_FIXED))
                continue;
            KirOperand *op = &kb->operands.items[st->rv.first_op];
            if (op->kind != KO_COPY || op->place.base_kind != KB_LOCAL || op->place.nproj != 0)
                continue;
            LocalId src = op->place.base;
            if (src <= kb->nparams || src >= nl || addr_taken[src])
                continue;
            if (kb->locals.items[src].by_pointer || kb->locals.items[src].by_ref)
                continue;
            if (st->place.base_kind == KB_LOCAL && st->place.base == src)
                continue;

            /* Scan forward in the same block for an unconditional KS_DROP(src)
             * with no intervening use/write of src and no observable side effects. */
            uint32_t drop_j = UINT32_MAX;
            for (uint32_t j = i + 1; j < bb->stmts.len; j++) {
                const KirStmt *sj = &bb->stmts.items[j];
                if (sj->kind == KS_DROP && sj->local == 0 &&
                    sj->place.base_kind == KB_LOCAL && sj->place.base == src &&
                    sj->place.nproj == 0 && sj->rv.op != KDROP_BOX) {
                    drop_j = j;
                    break;
                }
                if (stmt_mentions_local(kb, sj, src))
                    break;
                if (has_concurrency && stmt_may_cancel(sj))
                    break;
                /* Allow pure local assignments, storage-dead, and non-custom drops of
                 * other locals between the retain-copy and the drop. */
                if (sj->kind == KS_DROP) {
                    if (sj->aux < kp->drops.len && kp->drops.items[sj->aux].inst != 0)
                        break;
                } else if (sj->kind == KS_ASSIGN) {
                    if (sj->rv.kind == KR_CALL || sj->rv.kind == KR_DYN_CALL ||
                        sj->rv.kind == KR_BUF || sj->rv.kind == KR_MANAGED ||
                        sj->rv.kind == KR_GPU_OP)
                        break;
                } else if (sj->kind != KS_STORAGE_DEAD) {
                    break;
                }
            }
            if (drop_j == UINT32_MAX)
                continue;

            /* Retain+Drop pair collapses into a pure move! */
            st->rv.flags &= (uint16_t)~(KRF_RETAIN | KRF_LASTUSE | KRF_ELIDE | KRF_BORROW);
            op->kind = KO_MOVE;
            bb->stmts.items[drop_j].kind = KS_STORAGE_DEAD;
            bb->stmts.items[drop_j].local = src;
            changed = true;
        }
        if (changed) {
            uint32_t w = 0;
            for (uint32_t i = 0; i < bb->stmts.len; i++) {
                if (bb->stmts.items[i].kind == KS_STORAGE_DEAD)
                    continue;
                bb->stmts.items[w++] = bb->stmts.items[i];
            }
            bb->stmts.len = w;
        }
    }
}

/* ---- Pass 3: Destination & Copy Propagation ------------------------------ */

typedef struct DestStats {
    uint32_t *ndef;
    uint32_t *nuse;
    uint32_t *ndrop;
    bool *addr_taken;
    uint32_t *def_bb;
    uint32_t *def_si;
    bool *def_is_whole;
    uint32_t *use_bb;
    uint32_t *use_si;
    bool *use_in_term;
    uint32_t *pred_cnt;
} DestStats;

static void ds_use_place(const KirBody *kb, DestStats *ds, const KirPlace *p,
                         uint32_t bi, uint32_t si, bool in_term, bool is_addr)
{
    uint32_t nl = kb->locals.len;
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pr = &kb->projs.items[p->first_proj + i];
        if (pr->kind == KP_INDEX && pr->a < nl) {
            ds->nuse[pr->a]++;
            ds->use_bb[pr->a] = bi;
            ds->use_si[pr->a] = si;
            ds->use_in_term[pr->a] = in_term;
        }
    }
    if (p->base_kind == KB_LOCAL && p->base < nl) {
        ds->nuse[p->base]++;
        ds->use_bb[p->base] = bi;
        ds->use_si[p->base] = si;
        ds->use_in_term[p->base] = in_term;
        if (is_addr)
            ds->addr_taken[p->base] = true;
    }
}

static void ds_use_ops(const KirBody *kb, DestStats *ds, uint32_t first, uint32_t n,
                       uint32_t bi, uint32_t si, bool in_term)
{
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &kb->operands.items[first + i];
        if (o->kind == KO_COPY || o->kind == KO_MOVE)
            ds_use_place(kb, ds, &o->place, bi, si, in_term, false);
    }
}

static void collect_dest_stats(const KirBody *kb, DestStats *ds)
{
    uint32_t nl = kb->locals.len;
    uint32_t nb = kb->blocks.len;
    memset(ds->ndef, 0, nl * sizeof *ds->ndef);
    memset(ds->nuse, 0, nl * sizeof *ds->nuse);
    memset(ds->ndrop, 0, nl * sizeof *ds->ndrop);
    memset(ds->addr_taken, 0, nl * sizeof *ds->addr_taken);
    memset(ds->def_is_whole, 0, nl * sizeof *ds->def_is_whole);
    memset(ds->use_in_term, 0, nl * sizeof *ds->use_in_term);
    memset(ds->pred_cnt, 0, nb * sizeof *ds->pred_cnt);

    for (uint32_t i = 0; i < kb->parts.len; i++)
        if (kb->parts.items[i].owner < nl)
            ds->addr_taken[kb->parts.items[i].owner] = true;

    for (uint32_t bi = 0; bi < nb; bi++) {
        const KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            switch (st->kind) {
            case KS_ASSIGN:
                if (kir_rvalue_has_place(&st->rv)) {
                    bool is_addr = (st->rv.kind == KR_REF || st->rv.kind == KR_SLICE ||
                                    st->rv.kind == KR_DYN ||
                                    (st->rv.kind == KR_VIEW && st->rv.op == KV_OF_ARRAY));
                    ds_use_place(kb, ds, &st->rv.place, bi, si, false, is_addr);
                }
                ds_use_ops(kb, ds, st->rv.first_op, st->rv.nops, bi, si, false);
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl) {
                    bool has_deref = false;
                    for (uint32_t j = 0; j < st->place.nproj; j++) {
                        const KirProj *pr = &kb->projs.items[st->place.first_proj + j];
                        if (pr->kind == KP_DEREF)
                            has_deref = true;
                        else if (pr->kind == KP_INDEX && pr->a < nl) {
                            ds->nuse[pr->a]++;
                            ds->use_bb[pr->a] = bi;
                            ds->use_si[pr->a] = si;
                        }
                    }
                    if (has_deref) {
                        ds->nuse[st->place.base]++;
                        ds->use_bb[st->place.base] = bi;
                        ds->use_si[st->place.base] = si;
                    } else {
                        LocalId d = st->place.base;
                        ds->ndef[d]++;
                        ds->def_bb[d] = bi;
                        ds->def_si[d] = si;
                        ds->def_is_whole[d] = (st->place.nproj == 0);
                    }
                } else {
                    for (uint32_t j = 0; j < st->place.nproj; j++) {
                        const KirProj *pr = &kb->projs.items[st->place.first_proj + j];
                        if (pr->kind == KP_INDEX && pr->a < nl) {
                            ds->nuse[pr->a]++;
                            ds->use_bb[pr->a] = bi;
                            ds->use_si[pr->a] = si;
                        }
                    }
                }
                break;
            case KS_DROP:
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl)
                    ds->ndrop[st->place.base]++;
                for (uint32_t j = 0; j < st->place.nproj; j++) {
                    const KirProj *pr = &kb->projs.items[st->place.first_proj + j];
                    if (pr->kind == KP_INDEX && pr->a < nl) {
                        ds->nuse[pr->a]++;
                        ds->use_bb[pr->a] = bi;
                        ds->use_si[pr->a] = si;
                    }
                }
                if (st->local && st->local < nl) {
                    ds->nuse[st->local]++;
                    ds->use_bb[st->local] = bi;
                    ds->use_si[st->local] = si;
                }
                break;
            case KS_TRACE:
            case KS_FORMAT:
                ds_use_place(kb, ds, &st->place, bi, si, false, st->kind == KS_FORMAT);
                ds_use_ops(kb, ds, st->first_op, st->nops, bi, si, false);
                break;
            case KS_STORAGE_DEAD:
                break;
            default:
                ds_use_ops(kb, ds, st->first_op, st->nops, bi, si, false);
                break;
            }
        }
        const KirTerm *t = &bb->term;
        ds_use_ops(kb, ds, t->first_op, t->nops, bi, 0, true);
        if (t->kind == KT_GOTO && t->target < nb)
            ds->pred_cnt[t->target]++;
        else if (t->kind == KT_BRANCH) {
            if (t->target < nb) ds->pred_cnt[t->target]++;
            if (t->other < nb) ds->pred_cnt[t->other]++;
        } else if (t->kind == KT_SWITCH) {
            if (t->other < nb) ds->pred_cnt[t->other]++;
            for (uint32_t k = 0; k < t->cases.len; k++)
                if (t->cases.items[k].target < nb)
                    ds->pred_cnt[t->cases.items[k].target]++;
        }
    }
}

/* Check if destination `dst_l` is untouched across statements [lo, hi) of block `bb`. */
static bool dest_free_in_range(const KirBody *kb, const DestStats *ds, const KirBlock *bb,
                               uint32_t lo, uint32_t hi, LocalId dst_l, bool has_concurrency)
{
    for (uint32_t k = lo; k < hi; k++) {
        const KirStmt *sk = &bb->stmts.items[k];
        if (stmt_mentions_local(kb, sk, dst_l))
            return false;
        if (ds->addr_taken[dst_l] && stmt_may_touch_mem(sk))
            return false;
        if (dst_l == 0 && has_concurrency && stmt_may_cancel(sk))
            return false;
    }
    return true;
}

static void replace_local_in_place(KirBody *kb, KirPlace *p, LocalId from, LocalId to)
{
    if (p->base_kind == KB_LOCAL && p->base == from)
        p->base = to;
    for (uint32_t i = 0; i < p->nproj; i++) {
        KirProj *pr = &kb->projs.items[p->first_proj + i];
        if (pr->kind == KP_INDEX && pr->a == from)
            pr->a = to;
    }
}

static void replace_local_in_ops(KirBody *kb, uint32_t first, uint32_t n,
                                 LocalId from, LocalId to, bool force_copy)
{
    for (uint32_t i = 0; i < n; i++) {
        KirOperand *o = &kb->operands.items[first + i];
        if (o->kind == KO_COPY || o->kind == KO_MOVE) {
            bool hit = (o->place.base_kind == KB_LOCAL && o->place.base == from);
            replace_local_in_place(kb, &o->place, from, to);
            if (hit && force_copy && o->kind == KO_MOVE)
                o->kind = KO_COPY;
        }
    }
}

static void replace_local_in_stmt(KirBody *kb, KirStmt *st, LocalId from, LocalId to,
                                  bool force_copy)
{
    switch (st->kind) {
    case KS_ASSIGN:
        if (kir_rvalue_has_place(&st->rv))
            replace_local_in_place(kb, &st->rv.place, from, to);
        replace_local_in_ops(kb, st->rv.first_op, st->rv.nops, from, to, force_copy);
        /* Replace KP_INDEX in LHS place, and LHS base when writing through KP_DEREF (*from = ...). */
        if (st->place.base_kind == KB_LOCAL && st->place.base == from) {
            for (uint32_t i = 0; i < st->place.nproj; i++) {
                if (kb->projs.items[st->place.first_proj + i].kind == KP_DEREF) {
                    st->place.base = to;
                    break;
                }
            }
        }
        for (uint32_t i = 0; i < st->place.nproj; i++) {
            KirProj *pr = &kb->projs.items[st->place.first_proj + i];
            if (pr->kind == KP_INDEX && pr->a == from)
                pr->a = to;
        }
        break;
    case KS_TRACE:
    case KS_FORMAT:
        replace_local_in_place(kb, &st->place, from, to);
        replace_local_in_ops(kb, st->first_op, st->nops, from, to, force_copy);
        break;
    case KS_STORAGE_DEAD:
        break;
    case KS_DROP:
        for (uint32_t i = 0; i < st->place.nproj; i++) {
            KirProj *pr = &kb->projs.items[st->place.first_proj + i];
            if (pr->kind == KP_INDEX && pr->a == from)
                pr->a = to;
        }
        break;
    default:
        replace_local_in_ops(kb, st->first_op, st->nops, from, to, force_copy);
        break;
    }
}

/* Returns true if `src` is NOT written, mut-borrowed, or unconditionally dropped in
 * any block reachable from `start_bb`'s successors. */
static bool src_clean_in_reachable(const KirBody *kb, uint32_t start_bb, LocalId src,
                                   bool ignore_cond_drop, bool *vis, uint32_t *wl)
{
    uint32_t nb = kb->blocks.len;
    memset(vis, 0, nb * sizeof *vis);
    uint32_t wtop = 0;

    const KirTerm *t0 = &kb->blocks.items[start_bb].term;
    if (t0->kind == KT_GOTO && t0->target < nb) {
        vis[t0->target] = true;
        wl[wtop++] = t0->target;
    } else if (t0->kind == KT_BRANCH) {
        if (t0->target < nb && !vis[t0->target]) { vis[t0->target] = true; wl[wtop++] = t0->target; }
        if (t0->other < nb && !vis[t0->other]) { vis[t0->other] = true; wl[wtop++] = t0->other; }
    } else if (t0->kind == KT_SWITCH) {
        if (t0->other < nb && !vis[t0->other]) { vis[t0->other] = true; wl[wtop++] = t0->other; }
        for (uint32_t k = 0; k < t0->cases.len; k++) {
            uint32_t tg = t0->cases.items[k].target;
            if (tg < nb && !vis[tg]) { vis[tg] = true; wl[wtop++] = tg; }
        }
    }

    while (wtop > 0) {
        uint32_t bi = wl[--wtop];
        const KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            if (stmt_writes_or_drops_local(kb, &bb->stmts.items[si], src, ignore_cond_drop))
                return false;
        }
        const KirTerm *t = &bb->term;
        if (t->kind == KT_GOTO && t->target < nb && !vis[t->target]) {
            vis[t->target] = true;
            wl[wtop++] = t->target;
        } else if (t->kind == KT_BRANCH) {
            if (t->target < nb && !vis[t->target]) { vis[t->target] = true; wl[wtop++] = t->target; }
            if (t->other < nb && !vis[t->other]) { vis[t->other] = true; wl[wtop++] = t->other; }
        } else if (t->kind == KT_SWITCH) {
            if (t->other < nb && !vis[t->other]) { vis[t->other] = true; wl[wtop++] = t->other; }
            for (uint32_t k = 0; k < t->cases.len; k++) {
                uint32_t tg = t->cases.items[k].target;
                if (tg < nb && !vis[tg]) { vis[tg] = true; wl[wtop++] = tg; }
            }
        }
    }
    return true;
}

static void kir_dest_prop_body(Compiler *c, Arena *arena, KirBody *kb, bool has_concurrency)
{
    uint32_t nb = kb->blocks.len;
    uint32_t nl = kb->locals.len;
    if (nb == 0 || nl <= kb->nparams + 1)
        return;

    DestStats ds;
    ds.ndef = arena_alloc(arena, nl * sizeof *ds.ndef);
    ds.nuse = arena_alloc(arena, nl * sizeof *ds.nuse);
    ds.ndrop = arena_alloc(arena, nl * sizeof *ds.ndrop);
    ds.addr_taken = arena_alloc(arena, nl * sizeof *ds.addr_taken);
    ds.def_bb = arena_alloc(arena, nl * sizeof *ds.def_bb);
    ds.def_si = arena_alloc(arena, nl * sizeof *ds.def_si);
    ds.def_is_whole = arena_alloc(arena, nl * sizeof *ds.def_is_whole);
    ds.use_bb = arena_alloc(arena, nl * sizeof *ds.use_bb);
    ds.use_si = arena_alloc(arena, nl * sizeof *ds.use_si);
    ds.use_in_term = arena_alloc(arena, nl * sizeof *ds.use_in_term);
    ds.pred_cnt = arena_alloc(arena, nb * sizeof *ds.pred_cnt);
    bool *vis = arena_alloc(arena, nb * sizeof *vis);
    uint32_t *wl = arena_alloc(arena, nb * sizeof *wl);
    bool *touched = arena_alloc(arena, nl * sizeof *touched);

    for (uint32_t round = 0; round < 16; round++) {
        collect_dest_stats(kb, &ds);
        bool changed = false;

        /* 3A. Destination propagation (intra-block & single-pred cross-block). */
        memset(touched, 0, nl * sizeof *touched);
        for (uint32_t bi = 0; bi < nb; bi++) {
            KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t ui = 0; ui < bb->stmts.len; ui++) {
                KirStmt *ust = &bb->stmts.items[ui];
                if (ust->kind != KS_ASSIGN || ust->place.base_kind != KB_LOCAL)
                    continue;
                bool is_ok = (ust->rv.kind == KR_ERR_OK && ust->rv.nops == 1 && ust->place.nproj == 0);
                bool is_use = (ust->rv.kind == KR_USE && ust->rv.nops == 1 &&
                               !(ust->rv.flags & (KRF_RETAIN | KRF_FIXED | KRF_ALIAS)));
                if (!is_ok && !is_use)
                    continue;
                if (ust->place.nproj > 0) {
                    /* Allow projected destinations without deref/index (e.g. _0.ok). */
                    bool bad_proj = false;
                    for (uint32_t p = 0; p < ust->place.nproj; p++) {
                        uint8_t pk = kb->projs.items[ust->place.first_proj + p].kind;
                        if (pk == KP_DEREF || pk == KP_INDEX) {
                            bad_proj = true;
                            break;
                        }
                    }
                    if (bad_proj) continue;
                }

                const KirOperand *op = &kb->operands.items[ust->rv.first_op];
                if ((op->kind != KO_MOVE && op->kind != KO_COPY) ||
                    op->place.base_kind != KB_LOCAL || op->place.nproj != 0)
                    continue;
                LocalId a = op->place.base;
                LocalId dst_l = ust->place.base;
                if (a <= kb->nparams || a >= nl || a == dst_l)
                    continue;
                if (touched[a] || touched[dst_l])
                    continue;
                if (dst_l > 0 && dst_l <= kb->nparams)
                    continue;
                if (kb->locals.items[a].by_pointer || kb->locals.items[a].by_ref ||
                    kb->locals.items[a].is_flag)
                    continue;
                if (kb->locals.items[dst_l].by_pointer || kb->locals.items[dst_l].by_ref ||
                    kb->locals.items[dst_l].is_flag)
                    continue;
                if (ds.ndef[a] != 1 || ds.nuse[a] != 1 || ds.ndrop[a] != 0 ||
                    ds.addr_taken[a] || !ds.def_is_whole[a] || ds.use_in_term[a])
                    continue;
                if (is_use && kb->locals.items[a].type != ust->place.type)
                    continue;
                if (is_ok && type_elem(c, ust->place.type) != kb->locals.items[a].type)
                    continue;

                uint32_t dbi = ds.def_bb[a];
                uint32_t dsi = ds.def_si[a];
                if (dbi == bi && dsi < ui) {
                    KirStmt *dst_def = &bb->stmts.items[dsi];
                    if (dst_def->kind != KS_ASSIGN)
                        continue;
                    /* Way 1: Rewrite def in place to write directly into dst (or dst.ok). */
                    if (dest_free_in_range(kb, &ds, bb, dsi, ui, dst_l, has_concurrency)) {
                        if (is_ok) {
                            dst_def->place = kir_place_project(c, kb, kir_place_local(kb, dst_l),
                                (KirProj){ .kind = KP_ERR_VALUE }, kb->locals.items[a].type);
                            ust->rv.nops = 0;
                        } else {
                            dst_def->place = ust->place;
                            ust->kind = KS_STORAGE_DEAD;
                            ust->local = a;
                        }
                        touched[a] = true;
                        touched[dst_l] = true;
                        changed = true;
                        continue;
                    }
                    /* Way 2: Sink pure non-trapping def down to `ui` (e.g. past drop(dst)). */
                    bool rv_reads_mem = false;
                    if (is_use && rvalue_is_pure_sinkable(kb, &dst_def->rv, &rv_reads_mem) &&
                        !rvalue_mentions_local(kb, &dst_def->rv, dst_l)) {
                        bool ok_sink = true;
                        for (uint32_t k = dsi + 1; k < ui; k++) {
                            if (rvalue_inputs_clobbered_by_stmt(kb, &dst_def->rv, rv_reads_mem,
                                                                &bb->stmts.items[k])) {
                                ok_sink = false;
                                break;
                            }
                        }
                        if (ok_sink) {
                            ust->rv = dst_def->rv;
                            dst_def->kind = KS_STORAGE_DEAD;
                            dst_def->local = a;
                            touched[a] = true;
                            touched[dst_l] = true;
                            changed = true;
                            continue;
                        }
                    }
                } else if (dbi != bi && kb->blocks.items[dbi].term.kind == KT_GOTO &&
                           kb->blocks.items[dbi].term.target == bi && ds.pred_cnt[bi] == 1) {
                    /* Single-pred cross-block destination propagation (e.g. try-unwrap -> return). */
                    KirBlock *dbb = &kb->blocks.items[dbi];
                    KirStmt *dst_def = &dbb->stmts.items[dsi];
                    if (dst_def->kind != KS_ASSIGN)
                        continue;
                    if (dest_free_in_range(kb, &ds, dbb, dsi, dbb->stmts.len, dst_l, has_concurrency) &&
                        dest_free_in_range(kb, &ds, bb, 0, ui, dst_l, has_concurrency)) {
                        if (is_ok) {
                            dst_def->place = kir_place_project(c, kb, kir_place_local(kb, dst_l),
                                (KirProj){ .kind = KP_ERR_VALUE }, kb->locals.items[a].type);
                            ust->rv.nops = 0;
                        } else {
                            dst_def->place = ust->place;
                            ust->kind = KS_STORAGE_DEAD;
                            ust->local = a;
                        }
                        touched[a] = true;
                        touched[dst_l] = true;
                        changed = true;
                        continue;
                    }
                }
            }
        }
        if (changed) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                KirBlock *bb = &kb->blocks.items[bi];
                uint32_t w = 0;
                for (uint32_t i = 0; i < bb->stmts.len; i++) {
                    if (bb->stmts.items[i].kind == KS_STORAGE_DEAD)
                        continue;
                    bb->stmts.items[w++] = bb->stmts.items[i];
                }
                bb->stmts.len = w;
            }
            continue;
        }

        /* 3B. Forward copy/move propagation: `x = copy/move src`. */
        memset(touched, 0, nl * sizeof *touched);
        for (uint32_t bi = 0; bi < nb; bi++) {
            KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t di = 0; di < bb->stmts.len; di++) {
                KirStmt *dst_st = &bb->stmts.items[di];
                if (dst_st->kind != KS_ASSIGN || dst_st->place.base_kind != KB_LOCAL ||
                    dst_st->place.nproj != 0)
                    continue;
                if (dst_st->rv.kind != KR_USE || dst_st->rv.nops != 1)
                    continue;
                if (dst_st->rv.flags & (KRF_RETAIN | KRF_FIXED | KRF_ALIAS))
                    continue;
                const KirOperand *op = &kb->operands.items[dst_st->rv.first_op];
                if ((op->kind != KO_COPY && op->kind != KO_MOVE) ||
                    op->place.base_kind != KB_LOCAL || op->place.nproj != 0)
                    continue;
                LocalId x = dst_st->place.base;
                LocalId src = op->place.base;
                if (x <= kb->nparams || x >= nl || src >= nl || x == src)
                    continue;
                if (touched[x] || touched[src])
                    continue;
                if (kb->locals.items[x].type != kb->locals.items[src].type)
                    continue;
                if (kb->locals.items[x].by_pointer || kb->locals.items[x].by_ref ||
                    kb->locals.items[x].is_flag)
                    continue;
                if (kb->locals.items[src].by_pointer || kb->locals.items[src].by_ref ||
                    kb->locals.items[src].is_flag)
                    continue;
                if (ds.ndef[x] != 1 || ds.ndrop[x] != 0 || ds.addr_taken[x])
                    continue;
                if (ds.addr_taken[src])
                    continue;

                bool is_move = (op->kind == KO_MOVE);
                bool can_prop = false;
                bool whole_body = false;

                if (ds.ndef[src] == 0 && ds.ndrop[src] == 0) {
                    /* Immutable param/local: safe to propagate across the entire body! */
                    can_prop = true;
                    whole_body = true;
                } else {
                    uint32_t last_use_si = di;
                    bool used_in_term = ops_mention_local(kb, bb->term.first_op, bb->term.nops, x);
                    for (uint32_t k = di + 1; k < bb->stmts.len; k++) {
                        if (stmt_mentions_local(kb, &bb->stmts.items[k], x))
                            last_use_si = k;
                    }
                    bool used_outside = false;
                    for (uint32_t ob = 0; ob < nb && !used_outside; ob++) {
                        if (ob == bi) {
                            for (uint32_t k = 0; k < di; k++) {
                                if (stmt_mentions_local(kb, &bb->stmts.items[k], x)) {
                                    used_outside = true;
                                    break;
                                }
                            }
                            continue;
                        }
                        const KirBlock *obb = &kb->blocks.items[ob];
                        for (uint32_t k = 0; k < obb->stmts.len; k++) {
                            if (stmt_mentions_local(kb, &obb->stmts.items[k], x)) {
                                used_outside = true;
                                break;
                            }
                        }
                        if (!used_outside && ops_mention_local(kb, obb->term.first_op, obb->term.nops, x))
                            used_outside = true;
                    }

                    if (!used_outside) {
                        uint32_t end_k = used_in_term ? bb->stmts.len : (last_use_si + 1);
                        bool ok = true;
                        for (uint32_t k = di + 1; k < end_k; k++) {
                            if (stmt_writes_or_drops_local(kb, &bb->stmts.items[k], src, is_move)) {
                                ok = false;
                                break;
                            }
                        }
                        if (ok) {
                            can_prop = true;
                            whole_body = false;
                        }
                    } else if (is_move) {
                        /* Cross-block propagation of `x = move src` when `src` is never written,
                         * mut-borrowed, or unconditionally dropped after `di` on any reachable path. */
                        bool ok = true;
                        for (uint32_t k = di + 1; k < bb->stmts.len; k++) {
                            if (stmt_writes_or_drops_local(kb, &bb->stmts.items[k], src, true)) {
                                ok = false;
                                break;
                            }
                        }
                        if (ok && src_clean_in_reachable(kb, bi, src, true, vis, wl)) {
                            can_prop = true;
                            whole_body = true;
                        }
                    }
                }

                if (!can_prop)
                    continue;

                bool force_copy = !is_move;
                if (whole_body) {
                    for (uint32_t ob = 0; ob < nb; ob++) {
                        KirBlock *obb = &kb->blocks.items[ob];
                        for (uint32_t k = 0; k < obb->stmts.len; k++) {
                            if (ob == bi && k == di) continue;
                            replace_local_in_stmt(kb, &obb->stmts.items[k], x, src, force_copy);
                        }
                        replace_local_in_ops(kb, obb->term.first_op, obb->term.nops, x, src, force_copy);
                    }
                } else {
                    for (uint32_t k = di + 1; k < bb->stmts.len; k++)
                        replace_local_in_stmt(kb, &bb->stmts.items[k], x, src, force_copy);
                    replace_local_in_ops(kb, bb->term.first_op, bb->term.nops, x, src, force_copy);
                }

                dst_st->kind = KS_STORAGE_DEAD;
                dst_st->local = x;
                touched[x] = true;
                touched[src] = true;
                changed = true;
            }
        }
        if (changed) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                KirBlock *bb = &kb->blocks.items[bi];
                uint32_t w = 0;
                for (uint32_t i = 0; i < bb->stmts.len; i++) {
                    if (bb->stmts.items[i].kind == KS_STORAGE_DEAD)
                        continue;
                    bb->stmts.items[w++] = bb->stmts.items[i];
                }
                bb->stmts.len = w;
            }
        }

        if (!changed)
            break;
    }
}

/* ---- Pass 0: Cross-Block Last-Use Retain -> Move -------------------------
 * Runs BEFORE Static Drop Elaboration while every KS_DROP(src) still guards on
 * `src`'s drop flag. If `dst = copy src retained` is the last non-drop mention
 * of `src` along every reachable path (and `src` has no custom drop method),
 * rewrites it to `dst = move src; flag = const false;`. Pass 1 then folds the
 * cleared drop flag away on normal exits while keeping shared error cleanups exact. */

static void kir_last_use_retain_to_move_body(Compiler *c, Arena *arena,
                                             const KirProgram *kp, KirBody *kb)
{
    (void)arena;
    (void)kp;
    uint32_t nb = kb->blocks.len;
    uint32_t nl = kb->locals.len;
    if (nb == 0 || nl == 0)
        return;

    /* Materialize spec-7.2 KRF_LASTUSE (computed by kir.c's exact last-use analysis):
     * convert the retained copy into a move and clear the source local's drop flag. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t i = 0; i < bb->stmts.len; i++) {
            KirStmt *st = &bb->stmts.items[i];
            if (st->kind != KS_ASSIGN || st->rv.kind != KR_USE || st->rv.nops != 1)
                continue;
            if (!(st->rv.flags & KRF_LASTUSE))
                continue;
            KirOperand *op = &kb->operands.items[st->rv.first_op];
            if (op->kind != KO_COPY || op->place.base_kind != KB_LOCAL || op->place.nproj != 0)
                continue;
            LocalId src = op->place.base;
            if (src >= nl)
                continue;
            st->rv.flags &= (uint16_t)~(KRF_RETAIN | KRF_LASTUSE | KRF_ELIDE | KRF_BORROW);
            op->kind = KO_MOVE;
            LocalId fl = kb->locals.items[src].flag;
            if (fl && fl < nl) {
                KirOperand kf = kir_const(c, kb, kb->locals.items[fl].type,
                                          (ConstValue){ .kind = CV_BOOL, .mag = 0 });
                uint32_t fop = kir_operands(c, kb, &kf, 1);
                KirStmt clr = {
                    .kind = KS_ASSIGN,
                    .place = kir_place_local(kb, fl),
                    .rv = {
                        .kind = KR_USE,
                        .type = kb->locals.items[fl].type,
                        .first_op = fop,
                        .nops = 1,
                    },
                    .span = st->span,
                };
                vec_push(KIR_AR(c), &bb->stmts, clr);
                for (uint32_t k = bb->stmts.len - 1; k > i + 1; k--)
                    bb->stmts.items[k] = bb->stmts.items[k - 1];
                bb->stmts.items[i + 1] = clr;
                i++;
            }
        }
    }
}

/* ---- Pass A: KIR CFG Simplification --------------------------------------
 * Threads empty KT_GOTO trampolines, folds constant KT_BRANCH / KT_SWITCH,
 * merges single-predecessor blocks, and compacts away unreachable blocks. */

static void kir_simplify_cfg_body(Compiler *c, Arena *arena, KirBody *kb)
{
    uint32_t nb = kb->blocks.len;
    if (nb == 0)
        return;

    bool *reach = arena_alloc(arena, nb * sizeof *reach);
    uint32_t *wl = arena_alloc(arena, nb * sizeof *wl);
    uint32_t *pred_cnt = arena_alloc(arena, nb * sizeof *pred_cnt);
    uint32_t *remap = arena_alloc(arena, nb * sizeof *remap);

    for (int iter = 0; iter < 6; iter++) {
        nb = kb->blocks.len;
        if (nb == 0)
            return;
        bool changed = false;

        /* 1. Fold constant KT_BRANCH / KT_SWITCH and same-target KT_BRANCH. */
        for (uint32_t bi = 0; bi < nb; bi++) {
            KirTerm *t = &kb->blocks.items[bi].term;
            if (t->kind == KT_BRANCH) {
                if (t->target == t->other) {
                    t->kind = KT_GOTO;
                    t->other = 0;
                    t->nops = 0;
                    changed = true;
                } else if (t->nops == 1) {
                    const KirOperand *op = &kb->operands.items[t->first_op];
                    if (op->kind == KO_CONST) {
                        const ConstValue *cv = &kb->consts.items[op->konst];
                        if (cv->kind == CV_BOOL) {
                            t->target = (cv->mag != 0) ? t->target : t->other;
                            t->kind = KT_GOTO;
                            t->other = 0;
                            t->nops = 0;
                            changed = true;
                        }
                    }
                }
            } else if (t->kind == KT_SWITCH && t->nops == 1) {
                const KirOperand *op = &kb->operands.items[t->first_op];
                if (op->kind == KO_CONST) {
                    const ConstValue *cv = &kb->consts.items[op->konst];
                    if (cv->kind == CV_INT) {
                        BlockId dst = t->other;
                        for (uint32_t k = 0; k < t->cases.len; k++) {
                            const ConstValue *cc = &t->cases.items[k].value;
                            if (cc->kind == CV_INT && cc->neg == cv->neg && cc->mag == cv->mag) {
                                dst = t->cases.items[k].target;
                                break;
                            }
                        }
                        t->kind = KT_GOTO;
                        t->target = dst;
                        t->other = 0;
                        t->nops = 0;
                        t->cases.len = 0;
                        changed = true;
                    }
                }
            }
        }

        /* 2. Thread empty KT_GOTO trampolines. */
        for (uint32_t bi = 0; bi < nb; bi++) {
            KirTerm *t = &kb->blocks.items[bi].term;
            if (t->kind == KT_GOTO || t->kind == KT_BRANCH) {
                for (int hop = 0; hop < 8; hop++) {
                    if (t->target >= nb) break;
                    const KirBlock *tb = &kb->blocks.items[t->target];
                    if (tb->stmts.len == 0 && tb->term.kind == KT_GOTO && tb->term.target != t->target) {
                        t->target = tb->term.target;
                        changed = true;
                    } else break;
                }
            }
            if (t->kind == KT_BRANCH || t->kind == KT_SWITCH) {
                for (int hop = 0; hop < 8; hop++) {
                    if (t->other >= nb) break;
                    const KirBlock *tb = &kb->blocks.items[t->other];
                    if (tb->stmts.len == 0 && tb->term.kind == KT_GOTO && tb->term.target != t->other) {
                        t->other = tb->term.target;
                        changed = true;
                    } else break;
                }
            }
            if (t->kind == KT_SWITCH) {
                for (uint32_t k = 0; k < t->cases.len; k++) {
                    for (int hop = 0; hop < 8; hop++) {
                        BlockId tg = t->cases.items[k].target;
                        if (tg >= nb) break;
                        const KirBlock *tb = &kb->blocks.items[tg];
                        if (tb->stmts.len == 0 && tb->term.kind == KT_GOTO && tb->term.target != tg) {
                            t->cases.items[k].target = tb->term.target;
                            changed = true;
                        } else break;
                    }
                }
            }
        }

        /* 3. Reachability from bb0 + predecessor counts over reachable blocks. */
        memset(reach, 0, nb * sizeof *reach);
        memset(pred_cnt, 0, nb * sizeof *pred_cnt);
        uint32_t wtop = 0;
        reach[0] = true;
        wl[wtop++] = 0;
        while (wtop > 0) {
            uint32_t bi = wl[--wtop];
            const KirTerm *t = &kb->blocks.items[bi].term;
            if (t->kind == KT_GOTO && t->target < nb) {
                pred_cnt[t->target]++;
                if (!reach[t->target]) { reach[t->target] = true; wl[wtop++] = t->target; }
            } else if (t->kind == KT_BRANCH) {
                if (t->target < nb) {
                    pred_cnt[t->target]++;
                    if (!reach[t->target]) { reach[t->target] = true; wl[wtop++] = t->target; }
                }
                if (t->other < nb) {
                    pred_cnt[t->other]++;
                    if (!reach[t->other]) { reach[t->other] = true; wl[wtop++] = t->other; }
                }
            } else if (t->kind == KT_SWITCH) {
                if (t->other < nb) {
                    pred_cnt[t->other]++;
                    if (!reach[t->other]) { reach[t->other] = true; wl[wtop++] = t->other; }
                }
                for (uint32_t k = 0; k < t->cases.len; k++) {
                    BlockId tg = t->cases.items[k].target;
                    if (tg < nb) {
                        pred_cnt[tg]++;
                        if (!reach[tg]) { reach[tg] = true; wl[wtop++] = tg; }
                    }
                }
            }
        }

        /* 4. Merge single-predecessor KT_GOTO chains. */
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (!reach[bi]) continue;
            KirBlock *a = &kb->blocks.items[bi];
            while (a->term.kind == KT_GOTO) {
                BlockId tid = a->term.target;
                if (tid == 0 || tid == bi || tid >= nb || !reach[tid] || pred_cnt[tid] != 1)
                    break;
                KirBlock *b = &kb->blocks.items[tid];
                for (uint32_t k = 0; k < b->stmts.len; k++)
                    vec_push(KIR_AR(c), &a->stmts, b->stmts.items[k]);
                a->term = b->term;
                b->stmts.len = 0;
                b->term = (KirTerm){ .kind = KT_UNREACHABLE };
                reach[tid] = false;
                pred_cnt[tid] = 0;
                changed = true;
            }
        }

        /* 5. Compact reachable blocks into dense 0..new_nb-1. */
        uint32_t new_nb = 0;
        for (uint32_t bi = 0; bi < nb; bi++) {
            if (reach[bi]) remap[bi] = new_nb++;
            else remap[bi] = UINT32_MAX;
        }
        if (new_nb < nb) {
            for (uint32_t bi = 0; bi < nb; bi++) {
                if (!reach[bi]) continue;
                uint32_t ni = remap[bi];
                if (ni != bi) kb->blocks.items[ni] = kb->blocks.items[bi];
                KirTerm *t = &kb->blocks.items[ni].term;
                if (t->kind == KT_GOTO && t->target < nb)
                    t->target = remap[t->target];
                else if (t->kind == KT_BRANCH) {
                    if (t->target < nb) t->target = remap[t->target];
                    if (t->other < nb) t->other = remap[t->other];
                } else if (t->kind == KT_SWITCH) {
                    if (t->other < nb) t->other = remap[t->other];
                    for (uint32_t k = 0; k < t->cases.len; k++)
                        if (t->cases.items[k].target < nb)
                            t->cases.items[k].target = remap[t->cases.items[k].target];
                }
            }
            kb->blocks.len = new_nb;
            changed = true;
        }

        if (!changed)
            break;
    }
}

/* ---- Pass B: Ok/Fail/Some/None Jump Threading & Unwrap Folding -----------
 * 1. If block `p` ends with `KT_GOTO j` where `j` only tests `IsErr(r)` or
 *    `IsSome(r)` and branches, and `p`'s last write to `r` is `Ok`/`Fail`/
 *    `Some`/`Null`, threads `p` directly to the known successor of `j`!
 * 2. Within a block, if `r = Ok(v)` (or `Some(v)`) is followed by
 *    `dst = copy/move r.ok` (or `r.some`) with no intervening write to `r`,
 *    rewrites the unwrap to `dst = copy/move v` (and deletes the dead wrapper
 *    if `r` is unused afterwards). */

static void kir_fold_tagged_unwraps_body(KirBody *kb)
{
    uint32_t nb = kb->blocks.len;
    uint32_t nl = kb->locals.len;
    if (nb == 0 || nl == 0)
        return;

    /* 1. Jump-thread KT_GOTO into pure IsErr / IsSome branch blocks. */
    for (uint32_t bi = 0; bi < nb; bi++) {
        KirBlock *p = &kb->blocks.items[bi];
        if (p->term.kind != KT_GOTO || p->term.target >= nb)
            continue;
        BlockId jid = p->term.target;
        if (jid == bi) continue;
        const KirBlock *j = &kb->blocks.items[jid];
        if (j->term.kind != KT_BRANCH || j->term.nops != 1)
            continue;
        const KirOperand *top = &kb->operands.items[j->term.first_op];
        if ((top->kind != KO_COPY && top->kind != KO_MOVE) ||
            top->place.base_kind != KB_LOCAL || top->place.nproj != 0)
            continue;
        LocalId cond_l = top->place.base;
        /* Verify `j` contains ONLY `cond_l = IsErr(r)` or `cond_l = IsSome(r)` (plus StorageDead). */
        const KirStmt *test_st = NULL;
        bool j_pure = true;
        for (uint32_t si = 0; si < j->stmts.len; si++) {
            const KirStmt *st = &j->stmts.items[si];
            if (st->kind == KS_STORAGE_DEAD) continue;
            if (!test_st && st->kind == KS_ASSIGN &&
                st->place.base_kind == KB_LOCAL && st->place.nproj == 0 &&
                st->place.base == cond_l &&
                (st->rv.kind == KR_ERR_IS_ERR || st->rv.kind == KR_OPT_IS_SOME) &&
                st->rv.nops == 1) {
                test_st = st;
            } else {
                j_pure = false;
                break;
            }
        }
        if (!j_pure || !test_st) continue;
        const KirOperand *rop = &kb->operands.items[test_st->rv.first_op];
        if ((rop->kind != KO_COPY && rop->kind != KO_MOVE) ||
            rop->place.base_kind != KB_LOCAL || rop->place.nproj != 0)
            continue;
        LocalId r = rop->place.base;
        bool want_err = (test_st->rv.kind == KR_ERR_IS_ERR);

        /* Scan backwards in `p` for the last write to `r`. */
        int known = -1; /* 0 = false, 1 = true */
        for (int32_t si = (int32_t)p->stmts.len - 1; si >= 0; si--) {
            const KirStmt *st = &p->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL &&
                st->place.base == r && st->place.nproj == 0) {
                if (want_err) {
                    if (st->rv.kind == KR_ERR_OK) known = 0;
                    else if (st->rv.kind == KR_ERR_FAIL) known = 1;
                } else {
                    if (st->rv.kind == KR_OPT_SOME) known = 1;
                    else if (st->rv.kind == KR_OPT_NULL) known = 0;
                    else if (st->rv.kind == KR_USE && st->rv.nops == 1) {
                        const KirOperand *co = &kb->operands.items[st->rv.first_op];
                        if (co->kind == KO_CONST && kb->consts.items[co->konst].kind == CV_NONE)
                            known = 0;
                    }
                }
                break;
            }
            if (stmt_writes_or_drops_local(kb, st, r, false))
                break;
        }
        if (known >= 0) {
            p->term.target = known ? j->term.target : j->term.other;
        }
    }

    /* 2. Intra-block unwrap folding:
     *    `r = Ok(op)` + `dst = copy/move r.ok` -> `dst = op` (if r is not modified in between)
     *    `r = Some(op)` + `dst = copy/move r.some` -> `dst = op` (if r is not modified in between)
     *    Also handles header-only `r.ok = rv; r = Ok(); dst = copy/move r.ok` -> let DestProp handle it
     *    when `r = Ok()` is deleted if `r` is dead! */
    for (uint32_t bi = 0; bi < nb; bi++) {
        KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t i = 0; i < bb->stmts.len; i++) {
            KirStmt *st = &bb->stmts.items[i];
            if (st->kind != KS_ASSIGN || st->place.base_kind != KB_LOCAL || st->place.nproj != 0)
                continue;
            bool is_ok = (st->rv.kind == KR_ERR_OK && st->rv.nops == 1);
            bool is_some = (st->rv.kind == KR_OPT_SOME && st->rv.nops == 1);
            if (!is_ok && !is_some)
                continue;
            LocalId r = st->place.base;
            uint8_t want_proj = is_ok ? KP_ERR_VALUE : KP_OPT_VALUE;
            const KirOperand *vop = &kb->operands.items[st->rv.first_op];
            if (vop->kind != KO_COPY && vop->kind != KO_MOVE && vop->kind != KO_CONST)
                continue;

            /* Find an immediate-or-nearby `dst = copy/move r.ok` (or `r.some`) in the same block. */
            for (uint32_t j = i + 1; j < bb->stmts.len; j++) {
                KirStmt *sj = &bb->stmts.items[j];
                if (sj->kind == KS_ASSIGN && sj->rv.kind == KR_USE && sj->rv.nops == 1 &&
                    !(sj->rv.flags & (KRF_RETAIN | KRF_FIXED | KRF_ALIAS))) {
                    const KirOperand *uop = &kb->operands.items[sj->rv.first_op];
                    if ((uop->kind == KO_COPY || uop->kind == KO_MOVE) &&
                        uop->place.base_kind == KB_LOCAL && uop->place.base == r &&
                        uop->place.nproj == 1 &&
                        kb->projs.items[uop->place.first_proj].kind == want_proj) {
                        /* Only fold if vop's base (if local) wasn't written/dropped in (i, j)
                         * and `r` has no other uses after `j` (so we can move `vop` cleanly!). */
                        bool ok_fold = true;
                        if (vop->kind == KO_COPY || vop->kind == KO_MOVE) {
                            if (vop->place.base_kind != KB_LOCAL || vop->place.nproj != 0)
                                ok_fold = false;
                            else {
                                for (uint32_t k = i + 1; k < j; k++) {
                                    if (stmt_writes_or_drops_local(kb, &bb->stmts.items[k], vop->place.base, false)) {
                                        ok_fold = false; break;
                                    }
                                }
                            }
                        }
                        if (ok_fold) {
                            /* Check that `r` is not used anywhere else in the entire body! */
                            bool r_other_use = false;
                            for (uint32_t ob = 0; ob < nb && !r_other_use; ob++) {
                                const KirBlock *obb = &kb->blocks.items[ob];
                                for (uint32_t k = 0; k < obb->stmts.len; k++) {
                                    if (ob == bi && (k == i || k == j)) continue;
                                    if (stmt_mentions_local(kb, &obb->stmts.items[k], r)) {
                                        r_other_use = true; break;
                                    }
                                }
                                if (!r_other_use && ops_mention_local(kb, obb->term.first_op, obb->term.nops, r))
                                    r_other_use = true;
                            }
                            if (!r_other_use) {
                                /* Rewrite `dst = copy/move r.ok` -> `dst = vop` and delete `r = Ok(vop)`! */
                                sj->rv.first_op = st->rv.first_op;
                                st->kind = KS_STORAGE_DEAD;
                                st->local = r;
                                break;
                            }
                        }
                    }
                }
                if (stmt_writes_or_drops_local(kb, sj, r, false))
                    break;
            }
        }
        uint32_t w = 0;
        for (uint32_t i = 0; i < bb->stmts.len; i++) {
            if (bb->stmts.items[i].kind == KS_STORAGE_DEAD) continue;
            bb->stmts.items[w++] = bb->stmts.items[i];
        }
        bb->stmts.len = w;
    }
}

/* ---- Pass C: Whole-Program KIR Function Inliner -------------------------- */

static KirPlace clone_place(Compiler *c, KirBody *dst, const KirBody *src,
                            KirPlace p, const LocalId *lmap)
{
    if (p.base_kind == KB_LOCAL)
        p.base = lmap[p.base];
    if (p.nproj > 0) {
        uint32_t fp = dst->projs.len;
        for (uint32_t i = 0; i < p.nproj; i++) {
            KirProj pr = src->projs.items[p.first_proj + i];
            if (pr.kind == KP_INDEX)
                pr.a = lmap[pr.a];
            vec_push(KIR_AR(c), &dst->projs, pr);
        }
        p.first_proj = fp;
    }
    return p;
}

static uint32_t clone_ops(Compiler *c, KirBody *dst, const KirBody *src,
                          uint32_t first, uint32_t n, const LocalId *lmap)
{
    if (n == 0) return 0;
    uint32_t out_first = dst->operands.len;
    for (uint32_t i = 0; i < n; i++) {
        KirOperand op = src->operands.items[first + i];
        if (op.kind == KO_COPY || op.kind == KO_MOVE) {
            op.place = clone_place(c, dst, src, op.place, lmap);
        } else if (op.kind == KO_CONST) {
            ConstValue cv = src->consts.items[op.konst];
            vec_push(KIR_AR(c), &dst->consts, cv);
            op.konst = dst->consts.len - 1;
        }
        vec_push(KIR_AR(c), &dst->operands, op);
    }
    return out_first;
}

static uint32_t kir_xblk_scalars(Compiler *c, Arena *arena, const KirBody *kb)
{
    uint32_t nl = kb->locals.len;
    if (nl <= 1 || kb->blocks.len <= 1) return 0;
    uint32_t *first_bb = arena_alloc(arena, nl * sizeof *first_bb);
    bool *multi = arena_alloc(arena, nl * sizeof *multi);
    for (uint32_t l = 0; l < nl; l++) { first_bb[l] = UINT32_MAX; multi[l] = false; }

    for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
        const KirBlock *bb = &kb->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN) {
                if (st->place.base_kind == KB_LOCAL && st->place.base < nl) {
                    LocalId l = st->place.base;
                    if (first_bb[l] == UINT32_MAX) first_bb[l] = bi;
                    else if (first_bb[l] != bi) multi[l] = true;
                }
                if (kir_rvalue_has_place(&st->rv) && st->rv.place.base_kind == KB_LOCAL && st->rv.place.base < nl) {
                    LocalId l = st->rv.place.base;
                    if (first_bb[l] == UINT32_MAX) first_bb[l] = bi;
                    else if (first_bb[l] != bi) multi[l] = true;
                }
                for (uint32_t k = 0; k < st->rv.nops; k++) {
                    const KirOperand *op = &kb->operands.items[st->rv.first_op + k];
                    if ((op->kind == KO_COPY || op->kind == KO_MOVE) &&
                        op->place.base_kind == KB_LOCAL && op->place.base < nl) {
                        LocalId l = op->place.base;
                        if (first_bb[l] == UINT32_MAX) first_bb[l] = bi;
                        else if (first_bb[l] != bi) multi[l] = true;
                    }
                }
            }
        }
        for (uint32_t k = 0; k < bb->term.nops; k++) {
            const KirOperand *op = &kb->operands.items[bb->term.first_op + k];
            if ((op->kind == KO_COPY || op->kind == KO_MOVE) &&
                op->place.base_kind == KB_LOCAL && op->place.base < nl) {
                LocalId l = op->place.base;
                if (first_bb[l] == UINT32_MAX) first_bb[l] = bi;
                else if (first_bb[l] != bi) multi[l] = true;
            }
        }
    }
    uint32_t cnt = 0;
    for (uint32_t l = 1; l < nl; l++) {
        if (!multi[l] || kb->locals.items[l].is_flag) continue;
        uint64_t sz = 0, al = 1;
        if (type_layout(c, kb->locals.items[l].type, &sz, &al) && sz > 0 && sz <= 8)
            cnt++;
    }
    return cnt;
}

static bool callee_inline_eligible(Compiler *c, const KirProgram *kp, uint32_t caller_xblk, const KirBody *callee,
                                   uint32_t callee_xblk, uint32_t call_cnt, bool in_loop, bool has_concurrency)
{
    if (!callee || callee->closure || callee->parts.len > 0 || callee->blocks.len == 0)
        return false;
    uint32_t dattrs = 0;
    if (kp && callee->inst < kp->instances.len && kp->instances.items[callee->inst].fn)
        dattrs = decl_get(c, kp->instances.items[callee->inst].fn)->attrs;
    if (dattrs & (DA_NOINLINE | DA_TRACK_CALLER))
        return false;
    uint32_t nstmts = 0;
    uint32_t ncalls = 0;
    bool has_return = false;
    for (uint32_t bi = 0; bi < callee->blocks.len; bi++) {
        const KirBlock *bb = &callee->blocks.items[bi];
        if (bb->term.kind == KT_RETURN)
            has_return = true;
        nstmts += bb->stmts.len;
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ONCE) return false;
            if (st->kind == KS_RUNTIME && strncmp(sym_text(&c->names, st->format), "bhop_x:", 7) == 0)
                return false;
            if (has_concurrency && (st->kind == KS_DROP || stmt_may_cancel(st) ||
                                    (st->kind == KS_ASSIGN && (st->rv.flags & KRF_RETAIN))))
                return false;
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL) {
                if (st->rv.flags & (KRF_SPAWN | KRF_BOUND)) return false;
                ncalls++;
            } else if (st->kind == KS_ASSIGN && st->rv.kind == KR_DYN_CALL) {
                ncalls++;
            }
        }
    }
    if (!has_return) return false;
    uint32_t nblks = callee->blocks.len;
    /* Do not inline large-stack-frame helpers (> 2 KiB of local arrays/structs):
     * they already dominate call overhead and inlining bloats the caller's stack frame
     * and exhausts slot-promotion budgets (e.g., dispatcher `main` calling benchmarks). */
    if (!(dattrs & DA_INLINE)) {
        uint64_t stack_bytes = 0;
        for (uint32_t l = callee->nparams + 1; l < callee->locals.len; l++) {
            uint64_t lsz = 0, lal = 1;
            type_layout(c, callee->locals.items[l].type, &lsz, &lal);
            stack_bytes += lsz;
            if (stack_bytes > 2048) return false;
        }
    }
    /* Parameters alias caller arguments and copy-propagate away after inlining. */
    uint32_t net_xblk = (callee_xblk > callee->nparams) ? (callee_xblk - callee->nparams) : 0;
    /* Honor explicit `@inline` hints for small/medium helpers within ARM64's 17-GPR budget. */
    if ((dattrs & DA_INLINE) && nblks <= 24 && nstmts <= 80 && ncalls <= 4 && caller_xblk + net_xblk <= 16)
        return true;
    /* Baseline small/leaf/single-call thresholds. */
    if (nblks <= 12 && nstmts <= 45 && ncalls <= 2) return true;
    if (ncalls == 0 && nblks <= 20 && nstmts <= 70) return true;
    if (call_cnt == 1 && nblks <= 32 && nstmts <= 120 && ncalls <= 4) return true;
    /* Zero-pressure tiny wrappers add no cross-block scalar pressure regardless of caller size. */
    if (net_xblk == 0 && nblks <= 8 && nstmts <= 24 && ncalls <= 3) return true;
    /* Register-pressure-aware tiers (with caller_xblk updated dynamically after each inline):
     * - Leaf / single-call helpers (callee_xblk <= 8) fit in ARM64's 17-GPR budget (<= 15).
     * - Loop-nested leaf / single-call sret helpers (e.g. scan_i64) have huge per-iteration
     *   payoff (eliminating prologue/sret + exposing caller bounds); subtract aliased params.
     * - Multi-call helpers stay strictly <= 12 (and callee_xblk <= 9) so heavy loop bodies
     *   don't merge into dispatchers and spill. */
    if (ncalls <= 1 && callee_xblk <= 8 && caller_xblk + callee_xblk <= 15) {
        if (nblks <= 20 && nstmts <= 75) return true;
        if (ncalls == 0 && nblks <= 32 && nstmts <= 110) return true;
    }
    if (in_loop && ncalls <= 1 && net_xblk <= 10 && caller_xblk <= 18) {
        uint64_t ret_sz = 0, ret_al = 1;
        type_layout(c, callee->locals.items[0].type, &ret_sz, &ret_al);
        if (ret_sz > 16 && nblks <= 44 && nstmts <= 110) return true;
        if (ncalls == 0 && caller_xblk + net_xblk <= 16 && nblks <= 32 && nstmts <= 110) return true;
    }
    if (caller_xblk + callee_xblk <= 12 && callee_xblk <= 9) {
        if (nblks <= 20 && nstmts <= 75 && ncalls <= 3) return true;
        if (call_cnt == 1 && nblks <= 48 && nstmts <= 160 && ncalls <= 6) return true;
    }
    return false;
}

static bool *kir_find_loop_blocks(Arena *arena, const KirBody *kb, uint32_t cap)
{
    uint32_t nb = kb->blocks.len;
    bool *in_loop = arena_alloc(arena, cap * sizeof *in_loop);
    memset(in_loop, 0, cap * sizeof *in_loop);
    if (nb < 2) return in_loop;
    /* Iterative DFS for RPO numbers. */
    int32_t *rpo_num = arena_alloc(arena, nb * sizeof *rpo_num);
    uint8_t *vis = arena_alloc(arena, nb * sizeof *vis);
    uint32_t *stk_b = arena_alloc(arena, nb * sizeof *stk_b);
    uint32_t *stk_s = arena_alloc(arena, nb * sizeof *stk_s);
    uint32_t *rpo = arena_alloc(arena, nb * sizeof *rpo);
    for (uint32_t i = 0; i < nb; i++) { rpo_num[i] = -1; vis[i] = 0; }
    uint32_t sp = 0, nrpo = 0;
    vis[0] = 1; stk_b[sp] = 0; stk_s[sp] = 0; sp++;
    while (sp > 0) {
        uint32_t b = stk_b[sp - 1];
        uint32_t st = stk_s[sp - 1]++;
        const KirTerm *t = &kb->blocks.items[b].term;
        uint32_t succ = UINT32_MAX;
        if (t->kind == KT_GOTO && st == 0) succ = t->target;
        else if (t->kind == KT_BRANCH) {
            if (st == 0) succ = t->target;
            else if (st == 1) succ = t->other;
        } else if (t->kind == KT_SWITCH) {
            if (st < t->cases.len) succ = t->cases.items[st].target;
            else if (st == t->cases.len) succ = t->other;
        }
        if (succ == UINT32_MAX) {
            sp--;
            rpo[nrpo++] = b;
            continue;
        }
        if (succ < nb && !vis[succ]) {
            vis[succ] = 1;
            stk_b[sp] = succ; stk_s[sp] = 0; sp++;
        }
    }
    for (uint32_t i = 0; i < nrpo; i++) rpo_num[rpo[nrpo - 1 - i]] = (int32_t)i;
    /* Build predecessor list for backward BFS from backedges (rpo_num[succ] <= rpo_num[b]). */
    uint32_t *pcnt = arena_alloc(arena, (nb + 1) * sizeof *pcnt);
    memset(pcnt, 0, (nb + 1) * sizeof *pcnt);
    for (uint32_t b = 0; b < nb; b++) {
        if (rpo_num[b] < 0) continue;
        const KirTerm *t = &kb->blocks.items[b].term;
        if (t->kind == KT_GOTO && t->target < nb) pcnt[t->target]++;
        else if (t->kind == KT_BRANCH) {
            if (t->target < nb) pcnt[t->target]++;
            if (t->other < nb) pcnt[t->other]++;
        } else if (t->kind == KT_SWITCH) {
            for (uint32_t k = 0; k < t->cases.len; k++)
                if (t->cases.items[k].target < nb) pcnt[t->cases.items[k].target]++;
            if (t->other < nb) pcnt[t->other]++;
        }
    }
    uint32_t *poff = arena_alloc(arena, (nb + 1) * sizeof *poff);
    poff[0] = 0;
    for (uint32_t i = 0; i < nb; i++) poff[i + 1] = poff[i] + pcnt[i];
    uint32_t *preds = arena_alloc(arena, (poff[nb] + 1) * sizeof *preds);
    uint32_t *pcur = arena_alloc(arena, nb * sizeof *pcur);
    memcpy(pcur, poff, nb * sizeof *pcur);
    for (uint32_t b = 0; b < nb; b++) {
        if (rpo_num[b] < 0) continue;
        const KirTerm *t = &kb->blocks.items[b].term;
        if (t->kind == KT_GOTO && t->target < nb) preds[pcur[t->target]++] = b;
        else if (t->kind == KT_BRANCH) {
            if (t->target < nb) preds[pcur[t->target]++] = b;
            if (t->other < nb) preds[pcur[t->other]++] = b;
        } else if (t->kind == KT_SWITCH) {
            for (uint32_t k = 0; k < t->cases.len; k++)
                if (t->cases.items[k].target < nb) preds[pcur[t->cases.items[k].target]++] = b;
            if (t->other < nb) preds[pcur[t->other]++] = b;
        }
    }
    uint32_t *q = arena_alloc(arena, nb * sizeof *q);
    uint8_t *seen = arena_alloc(arena, nb * sizeof *seen);
    for (uint32_t b = 0; b < nb; b++) {
        if (rpo_num[b] < 0) continue;
        const KirTerm *t = &kb->blocks.items[b].term;
        uint32_t nsucc = (t->kind == KT_GOTO) ? 1 : (t->kind == KT_BRANCH) ? 2
                       : (t->kind == KT_SWITCH) ? (t->cases.len + 1) : 0;
        for (uint32_t si = 0; si < nsucc; si++) {
            uint32_t h = (t->kind == KT_GOTO) ? t->target
                       : (t->kind == KT_BRANCH) ? (si == 0 ? t->target : t->other)
                       : (si < t->cases.len ? t->cases.items[si].target : t->other);
            if (h >= nb || rpo_num[h] < 0 || rpo_num[h] > rpo_num[b]) continue;
            memset(seen, 0, nb);
            seen[h] = 1; in_loop[h] = true;
            uint32_t qh = 0, qt = 0;
            if (!seen[b]) { seen[b] = 1; in_loop[b] = true; q[qt++] = b; }
            while (qh < qt) {
                uint32_t cur = q[qh++];
                for (uint32_t pi = poff[cur]; pi < poff[cur + 1]; pi++) {
                    uint32_t p = preds[pi];
                    if (!seen[p] && rpo_num[p] >= rpo_num[h]) {
                        seen[p] = 1; in_loop[p] = true; q[qt++] = p;
                    }
                }
            }
        }
    }
    return in_loop;
}

/* Constant-argument partial specialization check for inlining:
 * When a callee is too large overall (e.g. StringBuilder.push_char with 4 UTF-8 branches),
 * check if constant call-site arguments resolve KT_BRANCH terminators in `callee` so the
 * reachable specialized subgraph fits within the small-inline budget (<= 12 blks, <= 45 stmts,
 * <= 2 calls). On success, fills `out_vis` (reachable blocks) and `out_res_target` (resolved
 * single target for folded branches, else UINT32_MAX) and returns true. */
static bool callee_const_spec_inline(Compiler *c, Arena *arena, const KirProgram *kp,
                                     const KirBody *caller, uint32_t caller_bi, uint32_t caller_si,
                                     const KirStmt *call_st, const KirBody *callee,
                                     bool has_concurrency,
                                     bool **out_vis, uint32_t **out_res_target)
{
    if (!callee || callee->closure || callee->parts.len > 0 || callee->blocks.len == 0 || callee->nparams == 0)
        return false;
    uint32_t dattrs = 0;
    if (kp && callee->inst < kp->instances.len && kp->instances.items[callee->inst].fn)
        dattrs = decl_get(c, kp->instances.items[callee->inst].fn)->attrs;
    if (dattrs & (DA_NOINLINE | DA_TRACK_CALLER))
        return false;

    uint32_t np = callee->nparams;
    if (np > 16) return false;
    bool p_is_c[17] = {0};
    ConstValue p_cv[17];
    bool any_c = false;
    const KirBlock *cbb = &caller->blocks.items[caller_bi];
    for (uint32_t p = 1; p <= np; p++) {
        KirOperand aop = caller->operands.items[call_st->rv.first_op + p];
        if (aop.kind == KO_CONST) {
            ConstValue cv = caller->consts.items[aop.konst];
            if (cv.kind == CV_INT || cv.kind == CV_BOOL || cv.kind == CV_CHAR) {
                p_is_c[p] = true; p_cv[p] = cv; any_c = true;
            }
        } else if ((aop.kind == KO_COPY || aop.kind == KO_MOVE) &&
                   aop.place.base_kind == KB_LOCAL && aop.place.nproj == 0) {
            LocalId al = aop.place.base;
            for (int32_t k = (int32_t)caller_si - 1; k >= 0; k--) {
                const KirStmt *ks = &cbb->stmts.items[k];
                if (ks->kind == KS_ASSIGN && ks->place.base_kind == KB_LOCAL && ks->place.base == al) {
                    if (ks->place.nproj == 0 && ks->rv.kind == KR_USE && ks->rv.nops == 1 &&
                        !(ks->rv.flags & KRF_RETAIN)) {
                        KirOperand src = caller->operands.items[ks->rv.first_op];
                        if (src.kind == KO_CONST) {
                            ConstValue cv = caller->consts.items[src.konst];
                            if (cv.kind == CV_INT || cv.kind == CV_BOOL || cv.kind == CV_CHAR) {
                                p_is_c[p] = true; p_cv[p] = cv; any_c = true;
                            }
                        }
                    }
                    break;
                }
            }
        }
    }
    if (!any_c) return false;

    /* Verify constant params are never mutated or address-taken in callee. */
    uint32_t c_nb = callee->blocks.len;
    uint32_t c_nl = callee->locals.len;
    for (uint32_t p = 1; p <= np; p++) {
        if (p_is_c[p] && (callee->locals.items[p].by_pointer || callee->locals.items[p].by_ref))
            p_is_c[p] = false;
    }
    for (uint32_t bi = 0; bi < c_nb; bi++) {
        const KirBlock *bb = &callee->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.base <= np)
                p_is_c[st->place.base] = false;
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_REF &&
                st->rv.place.base_kind == KB_LOCAL && st->rv.place.base <= np)
                p_is_c[st->rv.place.base] = false;
        }
    }
    any_c = false;
    for (uint32_t p = 1; p <= np; p++) if (p_is_c[p]) any_c = true;
    if (!any_c) return false;

    bool *vis = arena_alloc(arena, c_nb * sizeof *vis);
    uint32_t *res_t = arena_alloc(arena, c_nb * sizeof *res_t);
    uint32_t *q = arena_alloc(arena, c_nb * sizeof *q);
    memset(vis, 0, c_nb * sizeof *vis);
    for (uint32_t bi = 0; bi < c_nb; bi++) res_t[bi] = UINT32_MAX;

    bool *l_is_c = arena_alloc(arena, (c_nl + 1) * sizeof *l_is_c);
    ConstValue *l_cv = arena_alloc(arena, (c_nl + 1) * sizeof *l_cv);

    uint32_t qh = 0, qt = 0;
    vis[0] = true; q[qt++] = 0;
    bool any_folded = false;
    uint32_t eff_blks = 0, eff_stmts = 0, eff_calls = 0;
    bool eff_has_ret = false;

    while (qh < qt) {
        uint32_t bi = q[qh++];
        const KirBlock *bb = &callee->blocks.items[bi];
        eff_blks++;
        eff_stmts += bb->stmts.len;
        if (bb->term.kind == KT_RETURN) eff_has_ret = true;

        memset(l_is_c, 0, (c_nl + 1) * sizeof *l_is_c);
        for (uint32_t p = 1; p <= np; p++) {
            if (p_is_c[p]) { l_is_c[p] = true; l_cv[p] = p_cv[p]; }
        }

        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st->kind == KS_ONCE) return false;
            if (st->kind == KS_RUNTIME && strncmp(sym_text(&c->names, st->format), "bhop_x:", 7) == 0)
                return false;
            if (has_concurrency && (st->kind == KS_DROP || stmt_may_cancel(st) ||
                                    (st->kind == KS_ASSIGN && (st->rv.flags & KRF_RETAIN))))
                return false;
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL) {
                if (st->rv.flags & (KRF_SPAWN | KRF_BOUND)) return false;
                eff_calls++;
            } else if (st->kind == KS_ASSIGN && st->rv.kind == KR_DYN_CALL) {
                eff_calls++;
            }
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL && st->place.base < c_nl) {
                LocalId dl = st->place.base;
                l_is_c[dl] = false;
                if (st->place.nproj != 0) continue;
                if (st->rv.kind == KR_USE && st->rv.nops == 1 && !(st->rv.flags & KRF_RETAIN)) {
                    KirOperand op = callee->operands.items[st->rv.first_op];
                    if (op.kind == KO_CONST) {
                        ConstValue cv = callee->consts.items[op.konst];
                        if (cv.kind == CV_INT || cv.kind == CV_BOOL || cv.kind == CV_CHAR) {
                            l_is_c[dl] = true; l_cv[dl] = cv;
                        }
                    } else if ((op.kind == KO_COPY || op.kind == KO_MOVE) &&
                               op.place.base_kind == KB_LOCAL && op.place.nproj == 0 &&
                               op.place.base < c_nl && l_is_c[op.place.base]) {
                        l_is_c[dl] = true; l_cv[dl] = l_cv[op.place.base];
                    }
                } else if (st->rv.kind == KR_CAST && st->rv.nops == 1 && st->rv.op == 0) {
                    KirOperand op = callee->operands.items[st->rv.first_op];
                    ConstValue scv = {0};
                    bool sok = false;
                    if (op.kind == KO_CONST) { scv = callee->consts.items[op.konst]; sok = true; }
                    else if ((op.kind == KO_COPY || op.kind == KO_MOVE) &&
                             op.place.base_kind == KB_LOCAL && op.place.nproj == 0 &&
                             op.place.base < c_nl && l_is_c[op.place.base]) {
                        scv = l_cv[op.place.base]; sok = true;
                    }
                    uint8_t dk = type_kind(c, type_underlying(c, st->place.type));
                    if (sok && (scv.kind == CV_INT || scv.kind == CV_CHAR) && !scv.neg && scv.mag <= 0x7FFFFFFFu &&
                        (dk == TY_U32 || dk == TY_I32 || dk == TY_U64 || dk == TY_I64 ||
                         dk == TY_USIZE || dk == TY_ISIZE || dk == TY_CHAR ||
                         (dk == TY_U8 && scv.mag <= 0xFFu) || (dk == TY_U16 && scv.mag <= 0xFFFFu))) {
                        l_is_c[dl] = true;
                        l_cv[dl] = (ConstValue){ .kind = (dk == TY_CHAR ? CV_CHAR : CV_INT), .neg = false, .mag = scv.mag };
                    }
                } else if (st->rv.kind == KR_UNARY && st->rv.op == UOP_NOT && st->rv.nops == 1) {
                    KirOperand op = callee->operands.items[st->rv.first_op];
                    if ((op.kind == KO_COPY || op.kind == KO_MOVE) &&
                        op.place.base_kind == KB_LOCAL && op.place.nproj == 0 &&
                        op.place.base < c_nl && l_is_c[op.place.base] && l_cv[op.place.base].kind == CV_BOOL) {
                        l_is_c[dl] = true;
                        l_cv[dl] = (ConstValue){ .kind = CV_BOOL, .mag = !l_cv[op.place.base].mag };
                    }
                } else if (st->rv.kind == KR_BINARY && st->rv.nops == 2 &&
                           (st->rv.op == BOP_EQ || st->rv.op == BOP_NE || st->rv.op == BOP_LT ||
                            st->rv.op == BOP_LE || st->rv.op == BOP_GT || st->rv.op == BOP_GE)) {
                    KirOperand o0 = callee->operands.items[st->rv.first_op];
                    KirOperand o1 = callee->operands.items[st->rv.first_op + 1];
                    ConstValue cv0 = {0}, cv1 = {0};
                    bool ok0 = false, ok1 = false;
                    if (o0.kind == KO_CONST) { cv0 = callee->consts.items[o0.konst]; ok0 = true; }
                    else if ((o0.kind == KO_COPY || o0.kind == KO_MOVE) &&
                             o0.place.base_kind == KB_LOCAL && o0.place.nproj == 0 &&
                             o0.place.base < c_nl && l_is_c[o0.place.base]) { cv0 = l_cv[o0.place.base]; ok0 = true; }
                    if (o1.kind == KO_CONST) { cv1 = callee->consts.items[o1.konst]; ok1 = true; }
                    else if ((o1.kind == KO_COPY || o1.kind == KO_MOVE) &&
                             o1.place.base_kind == KB_LOCAL && o1.place.nproj == 0 &&
                             o1.place.base < c_nl && l_is_c[o1.place.base]) { cv1 = l_cv[o1.place.base]; ok1 = true; }
                    if (ok0 && ok1 &&
                        (cv0.kind == CV_INT || cv0.kind == CV_CHAR || cv0.kind == CV_BOOL) &&
                        (cv1.kind == CV_INT || cv1.kind == CV_CHAR || cv1.kind == CV_BOOL)) {
                        int cmp = 0;
                        if (cv0.neg != cv1.neg) {
                            cmp = cv0.neg ? -1 : 1;
                        } else if (cv0.mag != cv1.mag) {
                            cmp = (cv0.mag < cv1.mag) ? -1 : 1;
                            if (cv0.neg) cmp = -cmp;
                        }
                        bool r = false;
                        switch (st->rv.op) {
                        case BOP_EQ: r = (cmp == 0); break;
                        case BOP_NE: r = (cmp != 0); break;
                        case BOP_LT: r = (cmp < 0); break;
                        case BOP_LE: r = (cmp <= 0); break;
                        case BOP_GT: r = (cmp > 0); break;
                        case BOP_GE: r = (cmp >= 0); break;
                        default: break;
                        }
                        l_is_c[dl] = true;
                        l_cv[dl] = (ConstValue){ .kind = CV_BOOL, .mag = r ? 1 : 0 };
                    }
                }
            }
        }

        if (bb->term.kind == KT_GOTO) {
            if (bb->term.target < c_nb && !vis[bb->term.target]) {
                vis[bb->term.target] = true; q[qt++] = bb->term.target;
            }
        } else if (bb->term.kind == KT_BRANCH) {
            bool resolved = false, rval = false;
            if (bb->term.nops == 1) {
                KirOperand cop = callee->operands.items[bb->term.first_op];
                if (cop.kind == KO_CONST && callee->consts.items[cop.konst].kind == CV_BOOL) {
                    resolved = true; rval = (callee->consts.items[cop.konst].mag != 0);
                } else if ((cop.kind == KO_COPY || cop.kind == KO_MOVE) &&
                           cop.place.base_kind == KB_LOCAL && cop.place.nproj == 0 &&
                           cop.place.base < c_nl && l_is_c[cop.place.base] &&
                           l_cv[cop.place.base].kind == CV_BOOL) {
                    resolved = true; rval = (l_cv[cop.place.base].mag != 0);
                }
            }
            if (resolved) {
                uint32_t t = rval ? bb->term.target : bb->term.other;
                res_t[bi] = t;
                any_folded = true;
                if (t < c_nb && !vis[t]) { vis[t] = true; q[qt++] = t; }
            } else {
                if (bb->term.target < c_nb && !vis[bb->term.target]) {
                    vis[bb->term.target] = true; q[qt++] = bb->term.target;
                }
                if (bb->term.other < c_nb && !vis[bb->term.other]) {
                    vis[bb->term.other] = true; q[qt++] = bb->term.other;
                }
            }
        } else if (bb->term.kind == KT_SWITCH) {
            if (bb->term.other < c_nb && !vis[bb->term.other]) {
                vis[bb->term.other] = true; q[qt++] = bb->term.other;
            }
            for (uint32_t k = 0; k < bb->term.cases.len; k++) {
                uint32_t t = bb->term.cases.items[k].target;
                if (t < c_nb && !vis[t]) { vis[t] = true; q[qt++] = t; }
            }
        }
        if (eff_blks > 12 || eff_stmts > 45 || eff_calls > 2)
            return false;
    }
    if (!any_folded || !eff_has_ret) return false;
    *out_vis = vis;
    *out_res_target = res_t;
    return true;
}

/* A temporary with a single defining call can receive the inlined result
 * directly if every other use reads its value and cannot retain its address. */
static bool inline_result_is_private(Compiler *c, const KirBody *caller,
                                     const KirStmt *call, const KirBody *callee)
{
    const KirPlace *dest = &call->place;
    if (dest->base_kind != KB_LOCAL || dest->nproj || dest->base <= caller->nparams)
        return false;
    const KirLocal *local = &caller->locals.items[dest->base];
    /* Values wider than two machine words normally use an indirect result. */
    uint64_t size, align;
    if (local->type != dest->type || local->user || local->owner || local->flag ||
        local->by_ref || local->by_pointer || callee->locals.items[0].flag ||
        !type_layout(c, dest->type, &size, &align) || size <= 16)
        return false;
    for (uint32_t i = 0; i < caller->parts.len; i++)
        if (caller->parts.items[i].owner == dest->base)
            return false;
    for (uint32_t bi = 0; bi < caller->blocks.len; bi++) {
        const KirBlock *bb = &caller->blocks.items[bi];
        for (uint32_t si = 0; si < bb->stmts.len; si++) {
            const KirStmt *st = &bb->stmts.items[si];
            if (st == call) {
                if (ops_mention_local(caller, st->rv.first_op, st->rv.nops, dest->base))
                    return false;
                continue;
            }
            if (!stmt_mentions_local(caller, st, dest->base))
                continue;
            if (st->kind == KS_TRACE)
                continue;
            if (st->kind != KS_ASSIGN || place_mentions_local(caller, &st->place, dest->base) ||
                (st->rv.flags & (KRF_ALIAS | KRF_FIXED)))
                return false;
            switch (st->rv.kind) {
            case KR_USE:
            case KR_OPT_IS_SOME:
            case KR_ERR_IS_ERR:
            case KR_ERR_FAIL:
            case KR_ERR_OK:
            case KR_OPT_SOME:
                break;
            default:
                return false;
            }
        }
        if (ops_mention_local(caller, bb->term.first_op, bb->term.nops, dest->base))
            return false;
    }
    return true;
}

static bool kir_inline_body(Compiler *c, Arena *arena, const KirProgram *kp, KirBody *caller,
                            KirBody **inst_to_body, const uint32_t *call_cnt,
                            const uint32_t *body_xblk, uint32_t ninsts, bool has_concurrency)
{
    bool any_inlined = false;
    uint32_t inlines_done = 0;
    uint32_t caller_xblk = kir_xblk_scalars(c, arena, caller);
    uint32_t loop_cap = caller->blocks.len + 512;
    bool *in_loop = kir_find_loop_blocks(arena, caller, loop_cap);

    for (uint32_t bi = 0; bi < caller->blocks.len && inlines_done < 96; bi++) {
        if (caller->blocks.len >= 600)
            break;
        bool over_budget = (caller->blocks.len >= 220 || inlines_done >= 24);
        bool blk_in_loop = (bi < loop_cap) ? in_loop[bi] : false;
        for (uint32_t si = 0; si < caller->blocks.items[bi].stmts.len; si++) {
            if (caller->blocks.len >= 600 || inlines_done >= 96)
                break;
            over_budget = (caller->blocks.len >= 220 || inlines_done >= 24);
            KirStmt st = caller->blocks.items[bi].stmts.items[si];
            if (st.kind != KS_ASSIGN || st.rv.kind != KR_CALL || st.rv.nops == 0)
                continue;
            if (st.rv.flags & (KRF_SPAWN | KRF_BOUND))
                continue;
            KirOperand fn_op = caller->operands.items[st.rv.first_op];
            if (fn_op.kind != KO_FN || fn_op.inst >= ninsts)
                continue;
            KirBody *callee = inst_to_body[fn_op.inst];
            if (!callee || callee == caller)
                continue;
            if (st.rv.nops != callee->nparams + 1)
                continue;
            /* At --opt=debug and --opt=1, preserve ordinary call sites for debug
             * symbols, frame pointers, and call-site columns; still inline calls
             * exceeding LIR's standalone 30-argument cap. */
            if (c->opt_level < 2 && callee->nparams <= 30)
                continue;
            if (over_budget) {
                /* Even in large callers, always allow tiny leaf helpers (e.g., math.min/max)
                 * that collapse into branchless ops and never bloat register pressure. */
                if (callee->blocks.len > 6) continue;
                uint32_t c_stmts = 0, c_calls = 0;
                for (uint32_t cbi = 0; cbi < callee->blocks.len; cbi++) {
                    const KirBlock *cbb = &callee->blocks.items[cbi];
                    c_stmts += cbb->stmts.len;
                    for (uint32_t csi = 0; csi < cbb->stmts.len; csi++) {
                        const KirStmt *cst = &cbb->stmts.items[csi];
                        if (cst->kind == KS_ASSIGN &&
                            (cst->rv.kind == KR_CALL || cst->rv.kind == KR_DYN_CALL))
                            c_calls++;
                    }
                }
                if (c_calls != 0 || c_stmts > 16) continue;
            }
            bool *spec_vis = NULL;
            uint32_t *spec_res = NULL;
            if (!callee_inline_eligible(c, kp, caller_xblk, callee, body_xblk[fn_op.inst], call_cnt[fn_op.inst], blk_in_loop, has_concurrency)) {
                if (!callee_const_spec_inline(c, arena, kp, caller, bi, si, &st, callee, has_concurrency, &spec_vis, &spec_res))
                    continue;
            }
            /* Verify exact parameter & return type match. */
            bool types_ok = (st.place.type == callee->locals.items[0].type);
            for (uint32_t p = 1; p <= callee->nparams && types_ok; p++) {
                if (caller->operands.items[st.rv.first_op + p].type != callee->locals.items[p].type)
                    types_ok = false;
            }
            if (!types_ok)
                continue;

            /* --- Splice `callee` into `caller` at (bi, si) --- */
            uint32_t c_nl = callee->locals.len;
            uint32_t c_nb = callee->blocks.len;
            LocalId *lmap = arena_alloc(arena, c_nl * sizeof *lmap);
            bool direct_result = !has_concurrency &&
                inline_result_is_private(c, caller, &caller->blocks.items[bi].stmts.items[si], callee);
            if (direct_result)
                lmap[0] = st.place.base;
            for (uint32_t l = direct_result ? 1 : 0; l < c_nl; l++) {
                KirLocal lo = callee->locals.items[l];
                lo.name = 0;
                lo.is_param = false;
                lo.user = false;
                lo.by_pointer = false;
                lo.by_ref = false;
                lo.move_param = false;
                lo.flag = 0;
                vec_push(KIR_AR(c), &caller->locals, lo);
                lmap[l] = caller->locals.len - 1;
            }
            for (uint32_t l = 0; l < c_nl; l++) {
                LocalId fl = callee->locals.items[l].flag;
                if (fl && fl < c_nl)
                    caller->locals.items[lmap[l]].flag = lmap[fl];
            }

            /* Create continuation block holding caller's post-call statements & term. */
            BlockId cont_bb = kir_block(c, caller);
            if (cont_bb < loop_cap) in_loop[cont_bb] = blk_in_loop;
            /* Re-fetch pointer after vec_push! */
            bool ret_void = (type_kind(c, type_underlying(c, callee->locals.items[0].type)) == TY_VOID);
            if (!ret_void && !direct_result) {
                KirOperand rop = kir_move(kir_place_local(caller, lmap[0]));
                uint32_t rop_i = kir_operands(c, caller, &rop, 1);
                KirStmt ret_mv = {
                    .kind = KS_ASSIGN,
                    .place = st.place,
                    .rv = {
                        .kind = KR_USE,
                        .type = st.place.type,
                        .first_op = rop_i,
                        .nops = 1,
                    },
                    .span = st.span,
                };
                vec_push(KIR_AR(c), &caller->blocks.items[cont_bb].stmts, ret_mv);
            }
            uint32_t tail_n = caller->blocks.items[bi].stmts.len - (si + 1);
            for (uint32_t k = 0; k < tail_n; k++) {
                KirStmt ts = caller->blocks.items[bi].stmts.items[si + 1 + k];
                vec_push(KIR_AR(c), &caller->blocks.items[cont_bb].stmts, ts);
            }
            caller->blocks.items[cont_bb].term = caller->blocks.items[bi].term;
            caller->blocks.items[bi].stmts.len = si;

            /* Emit parameter assignments & reset callee's drop flags to false at end of `bi`. */
            for (uint32_t p = 1; p <= callee->nparams; p++) {
                KirOperand aop = caller->operands.items[st.rv.first_op + p];
                uint32_t aop_i = kir_operands(c, caller, &aop, 1);
                KirStmt pas = {
                    .kind = KS_ASSIGN,
                    .place = kir_place_local(caller, lmap[p]),
                    .rv = {
                        .kind = KR_USE,
                        .type = callee->locals.items[p].type,
                        .first_op = aop_i,
                        .nops = 1,
                    },
                    .span = st.span,
                };
                vec_push(KIR_AR(c), &caller->blocks.items[bi].stmts, pas);
            }
            for (uint32_t l = 1; l < c_nl; l++) {
                if (callee->locals.items[l].is_flag) {
                    KirOperand kf = kir_const(c, caller, callee->locals.items[l].type,
                                              (ConstValue){ .kind = CV_BOOL, .mag = 0 });
                    uint32_t fop = kir_operands(c, caller, &kf, 1);
                    KirStmt fclr = {
                        .kind = KS_ASSIGN,
                        .place = kir_place_local(caller, lmap[l]),
                        .rv = {
                            .kind = KR_USE,
                            .type = callee->locals.items[l].type,
                            .first_op = fop,
                            .nops = 1,
                        },
                        .span = st.span,
                    };
                    vec_push(KIR_AR(c), &caller->blocks.items[bi].stmts, fclr);
                }
            }

            /* Allocate cloned callee blocks (only reachable ones when specialized). */
            BlockId *bmap = arena_alloc(arena, c_nb * sizeof *bmap);
            for (uint32_t cb = 0; cb < c_nb; cb++) {
                if (!spec_vis || spec_vis[cb]) bmap[cb] = kir_block(c, caller);
                else bmap[cb] = UINT32_MAX;
            }

            caller->blocks.items[bi].term = (KirTerm){
                .kind = KT_GOTO,
                .target = bmap[0],
                .span = st.span,
            };

            /* Clone statements and terminators of every reachable callee block. */
            for (uint32_t cb = 0; cb < c_nb; cb++) {
                if (spec_vis && !spec_vis[cb]) continue;
                const KirBlock *sbb = &callee->blocks.items[cb];
                BlockId dbi = bmap[cb];
                for (uint32_t k = 0; k < sbb->stmts.len; k++) {
                    KirStmt cs = sbb->stmts.items[k];
                    switch (cs.kind) {
                    case KS_ASSIGN:
                        cs.place = clone_place(c, caller, callee, cs.place, lmap);
                        if (kir_rvalue_has_place(&cs.rv))
                            cs.rv.place = clone_place(c, caller, callee, cs.rv.place, lmap);
                        cs.rv.first_op = clone_ops(c, caller, callee, cs.rv.first_op, cs.rv.nops, lmap);
                        break;
                    case KS_DROP:
                        cs.place = clone_place(c, caller, callee, cs.place, lmap);
                        if (cs.local && cs.local < c_nl) cs.local = lmap[cs.local];
                        break;
                    case KS_STORAGE_DEAD:
                        if (cs.local && cs.local < c_nl) cs.local = lmap[cs.local];
                        break;
                    case KS_TRACE:
                    case KS_FORMAT:
                        cs.place = clone_place(c, caller, callee, cs.place, lmap);
                        cs.first_op = clone_ops(c, caller, callee, cs.first_op, cs.nops, lmap);
                        break;
                    default:
                        cs.first_op = clone_ops(c, caller, callee, cs.first_op, cs.nops, lmap);
                        break;
                    }
                    vec_push(KIR_AR(c), &caller->blocks.items[dbi].stmts, cs);
                }
                KirTerm ct = sbb->term;
                if (spec_res && spec_res[cb] != UINT32_MAX) {
                    ct.kind = KT_GOTO;
                    ct.target = bmap[spec_res[cb]];
                    ct.other = 0;
                    ct.first_op = 0;
                    ct.nops = 0;
                    ct.implicit = false;
                } else {
                    ct.first_op = clone_ops(c, caller, callee, ct.first_op, ct.nops, lmap);
                    if (ct.kind == KT_RETURN) {
                        ct.kind = KT_GOTO;
                        ct.target = cont_bb;
                        ct.other = 0;
                        ct.nops = 0;
                        ct.implicit = false;
                    } else if (ct.kind == KT_GOTO) {
                        ct.target = bmap[ct.target];
                    } else if (ct.kind == KT_BRANCH) {
                        ct.target = bmap[ct.target];
                        ct.other = bmap[ct.other];
                    } else if (ct.kind == KT_SWITCH) {
                        ct.other = bmap[ct.other];
                        ct.cases.items = NULL;
                        ct.cases.len = 0;
                        ct.cases.cap = 0;
                        for (uint32_t k = 0; k < sbb->term.cases.len; k++) {
                            KirCase kc = sbb->term.cases.items[k];
                            kc.target = bmap[kc.target];
                            vec_push(KIR_AR(c), &ct.cases, kc);
                        }
                    }
                }
                caller->blocks.items[dbi].term = ct;
            }

            any_inlined = true;
            inlines_done++;
            caller_xblk += spec_vis ? 2u : body_xblk[fn_op.inst];
            break; /* `bi` was truncated at `si`; post-call stmts moved to `cont_bb` which will be visited! */
        }
    }
    return any_inlined;
}

void kir_opt_program(Compiler *c, KirProgram *kp)
{
    if (!kp) return;
    uint32_t nbodies = kp->bodies.len;
    uint32_t ninsts = kp->instances.len;
    bool has_concurrency = false;
    for (uint32_t i = 0; i < nbodies && !has_concurrency; i++) {
        const KirBody *kb = kp->bodies.items[i];
        for (uint32_t bi = 0; bi < kb->blocks.len && !has_concurrency; bi++) {
            const KirBlock *bb = &kb->blocks.items[bi];
            for (uint32_t si = 0; si < bb->stmts.len; si++) {
                const KirStmt *st = &bb->stmts.items[si];
                if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && (st->rv.flags & KRF_SPAWN)) {
                    has_concurrency = true;
                    break;
                }
                if (st->kind == KS_RUNTIME) {
                    const char *rn = sym_text(&c->names, st->format);
                    if (!strcmp(rn, "bhop_task_scope_begin") || !strcmp(rn, "bhop_task_select")) {
                        has_concurrency = true;
                        break;
                    }
                }
            }
        }
    }

    KirBody **inst_to_body = NULL;
    bool *body_may_conc = arena_alloc(&c->arena, (nbodies + 1) * sizeof *body_may_conc);
    memset(body_may_conc, 0, (nbodies + 1) * sizeof *body_may_conc);
    if (ninsts > 0) {
        inst_to_body = arena_alloc(&c->arena, ninsts * sizeof *inst_to_body);
        memset(inst_to_body, 0, ninsts * sizeof *inst_to_body);
        for (uint32_t i = 0; i < nbodies; i++) {
            KirBody *kb = kp->bodies.items[i];
            if (kb->inst < ninsts)
                inst_to_body[kb->inst] = kb;
        }
    }

    /* When the program uses structured concurrency, compute a conservative per-body
     * fixed-point summary over the direct call graph: a body is concurrency-free if
     * neither it nor any transitive callee can spawn, suspend, cancel, or call an
     * unknown/external function. Concurrency-free bodies keep full CFG simplification
     * and inlining; concurrent bodies keep conservative drop/CFG rules and only inline
     * pure leaf helpers. */
    if (has_concurrency && nbodies > 0) {
        bool *inst_may_conc = ninsts > 0 ? arena_alloc(&c->arena, ninsts * sizeof *inst_may_conc) : NULL;
        if (inst_may_conc) memset(inst_may_conc, 0, ninsts * sizeof *inst_may_conc);
        for (uint32_t i = 0; i < nbodies; i++) {
            const KirBody *kb = kp->bodies.items[i];
            bool conc = false;
            for (uint32_t bi = 0; bi < kb->blocks.len && !conc; bi++) {
                const KirBlock *bb = &kb->blocks.items[bi];
                for (uint32_t si = 0; si < bb->stmts.len; si++) {
                    const KirStmt *st = &bb->stmts.items[si];
                    if (st->kind == KS_RUNTIME || st->kind == KS_FORMAT) {
                        conc = true;
                        break;
                    }
                    if (st->kind == KS_ASSIGN && st->rv.kind == KR_DYN_CALL) {
                        conc = true;
                        break;
                    }
                    if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL) {
                        if (st->rv.flags & (KRF_SPAWN | KRF_BOUND)) {
                            conc = true;
                            break;
                        }
                        if (st->rv.nops == 0) {
                            conc = true;
                            break;
                        }
                        const KirOperand *op = &kb->operands.items[st->rv.first_op];
                        if (op->kind != KO_FN || op->inst >= ninsts || !inst_to_body || !inst_to_body[op->inst]) {
                            conc = true;
                            break;
                        }
                    }
                }
            }
            body_may_conc[i] = conc;
            if (conc && inst_may_conc && kb->inst < ninsts)
                inst_may_conc[kb->inst] = true;
        }
        bool changed = true;
        while (changed && inst_may_conc) {
            changed = false;
            for (uint32_t i = 0; i < nbodies; i++) {
                if (body_may_conc[i]) continue;
                const KirBody *kb = kp->bodies.items[i];
                bool conc = false;
                for (uint32_t bi = 0; bi < kb->blocks.len && !conc; bi++) {
                    const KirBlock *bb = &kb->blocks.items[bi];
                    for (uint32_t si = 0; si < bb->stmts.len; si++) {
                        const KirStmt *st = &bb->stmts.items[si];
                        if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                            const KirOperand *op = &kb->operands.items[st->rv.first_op];
                            if (op->kind == KO_FN && op->inst < ninsts && inst_may_conc[op->inst]) {
                                conc = true;
                                break;
                            }
                        }
                    }
                }
                if (conc) {
                    body_may_conc[i] = true;
                    if (kb->inst < ninsts && !inst_may_conc[kb->inst])
                        inst_may_conc[kb->inst] = true;
                    changed = true;
                }
            }
        }
    }

    /* Phase 1: Per-body pre-inlining cleanup so callee sizes reflect true post-drop-elab cost. */
    for (uint32_t i = 0; i < nbodies; i++) {
        KirBody *kb = kp->bodies.items[i];
        bool b_conc = body_may_conc[i];
        kir_last_use_retain_to_move_body(c, &c->arena, kp, kb);
        kir_elaborate_drops_body(&c->arena, kb, b_conc);
        kir_elide_retain_drop_body(&c->arena, kp, kb, b_conc);
        kir_dest_prop_body(c, &c->arena, kb, b_conc);
        if (!b_conc)
            kir_simplify_cfg_body(c, &c->arena, kb);
    }

    /* Phase 2: Whole-program KIR Inlining + post-inline Ok/Some folding & full cleanup. */
    if (ninsts > 0) {
        uint32_t *call_cnt = arena_alloc(&c->arena, ninsts * sizeof *call_cnt);
        uint32_t *body_xblk = arena_alloc(&c->arena, ninsts * sizeof *body_xblk);
        memset(call_cnt, 0, ninsts * sizeof *call_cnt);
        memset(body_xblk, 0, ninsts * sizeof *body_xblk);
        for (uint32_t i = 0; i < nbodies; i++) {
            KirBody *kb = kp->bodies.items[i];
            if (kb->inst < ninsts)
                body_xblk[kb->inst] = kir_xblk_scalars(c, &c->arena, kb);
        }
        for (uint32_t i = 0; i < nbodies; i++) {
            const KirBody *kb = kp->bodies.items[i];
            for (uint32_t bi = 0; bi < kb->blocks.len; bi++) {
                const KirBlock *bb = &kb->blocks.items[bi];
                for (uint32_t si = 0; si < bb->stmts.len; si++) {
                    const KirStmt *st = &bb->stmts.items[si];
                    if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                        const KirOperand *op = &kb->operands.items[st->rv.first_op];
                        if (op->kind == KO_FN && op->inst < ninsts)
                            call_cnt[op->inst]++;
                    }
                }
            }
        }
        /* Process bodies in bottom-up (post-order) call-graph order so callees inline
         * their own leaf helpers (e.g. math.min/max) before callers inspect or inline them. */
        uint32_t *inst_to_idx = arena_alloc(&c->arena, ninsts * sizeof *inst_to_idx);
        for (uint32_t k = 0; k < ninsts; k++) inst_to_idx[k] = UINT32_MAX;
        for (uint32_t i = 0; i < nbodies; i++) {
            if (kp->bodies.items[i]->inst < ninsts)
                inst_to_idx[kp->bodies.items[i]->inst] = i;
        }
        uint32_t *order = arena_alloc(&c->arena, (nbodies + 1) * sizeof *order);
        uint32_t norder = 0;
        uint8_t *vis = arena_alloc(&c->arena, (nbodies + 1) * sizeof *vis);
        memset(vis, 0, (nbodies + 1) * sizeof *vis);
        typedef struct { uint32_t idx; uint32_t bi; uint32_t si; } CgFrame;
        CgFrame *stk = arena_alloc(&c->arena, (nbodies + 1) * sizeof *stk);
        for (uint32_t root = 0; root < nbodies; root++) {
            if (vis[root]) continue;
            uint32_t sp = 0;
            vis[root] = 1;
            stk[sp++] = (CgFrame){ root, 0, 0 };
            while (sp > 0) {
                CgFrame *fr = &stk[sp - 1];
                const KirBody *kb = kp->bodies.items[fr->idx];
                bool pushed = false;
                while (fr->bi < kb->blocks.len && !pushed) {
                    const KirBlock *bb = &kb->blocks.items[fr->bi];
                    while (fr->si < bb->stmts.len) {
                        const KirStmt *st = &bb->stmts.items[fr->si++];
                        if (st->kind == KS_ASSIGN && st->rv.kind == KR_CALL && st->rv.nops > 0) {
                            const KirOperand *op = &kb->operands.items[st->rv.first_op];
                            if (op->kind == KO_FN && op->inst < ninsts) {
                                uint32_t ci = inst_to_idx[op->inst];
                                if (ci != UINT32_MAX && !vis[ci]) {
                                    vis[ci] = 1;
                                    stk[sp++] = (CgFrame){ ci, 0, 0 };
                                    pushed = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!pushed) { fr->bi++; fr->si = 0; }
                }
                if (!pushed) {
                    vis[fr->idx] = 2;
                    order[norder++] = fr->idx;
                    sp--;
                }
            }
        }
        for (uint32_t oi = 0; oi < norder; oi++) {
            uint32_t i = order[oi];
            KirBody *kb = kp->bodies.items[i];
            bool b_conc = body_may_conc[i];
            if (kir_inline_body(c, &c->arena, kp, kb, inst_to_body, call_cnt, body_xblk, ninsts, b_conc)) {
                if (!b_conc)
                    kir_simplify_cfg_body(c, &c->arena, kb);
                kir_last_use_retain_to_move_body(c, &c->arena, kp, kb);
                kir_elaborate_drops_body(&c->arena, kb, b_conc);
                kir_elide_retain_drop_body(&c->arena, kp, kb, b_conc);
                kir_dest_prop_body(c, &c->arena, kb, b_conc);
                kir_fold_tagged_unwraps_body(kb);
                if (!b_conc)
                    kir_simplify_cfg_body(c, &c->arena, kb);
                kir_dest_prop_body(c, &c->arena, kb, b_conc);
                if (!b_conc)
                    kir_simplify_cfg_body(c, &c->arena, kb);
                if (kb->inst < ninsts)
                    body_xblk[kb->inst] = kir_xblk_scalars(c, &c->arena, kb);
            }
        }
    }
}
