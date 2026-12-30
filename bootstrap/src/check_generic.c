/* Generics in the checker (spec 8.2, 8.4): instantiating generic
 * declarations with inference variables, inference through constraints,
 * constraint checks at the end of a body, constants and operators of type
 * parameters, and the moves of values that are not copied implicitly. See
 * bootstrap/DESIGN.md section 4.9. */
#include "check_internal.h"
#include "lower.h"

#include <string.h>

void use_generic(Checker *k, NodeId at, NodeId res, DeclId d, TypeId *args)
{
    vec_push(&k->c->arena, &k->uses, ((GenericUse){ at, res, d, args, false, false }));
}


bool checker_tparam(Checker *k, Sym name, uint32_t *index)
{
    if (!k->generic)
        return false;
    const Decl *g = decl_get(k->c, k->generic);
    for (uint32_t i = 0; i < g->ntparams; i++)
        if (g->tparams[i].name == name) {
            *index = i;
            return true;
        }
    return false;
}

bool param_provides_pred(Checker *k, TypeId t, PredIface pi)
{
    return satisfies(k->c, vis_file(k), t, type_iface(k->c, 0, pi, NULL, 0));
}

bool param_method(Checker *k, TypeId t, Sym name, IfaceMethod *out)
{
    Compiler *c = k->c;
    const Decl *d = decl_get(c, type_get(c, t)->a);
    uint32_t i = (uint32_t)type_get(c, t)->n;
    if (i >= d->ntparams)
        return false;
    for (uint32_t b = 0; b < d->tparams[i].nbounds; b++)
        if (iface_method(c, decl_get(c, type_get(c, t)->a)->tparams[i].bounds[b], t, name, out))
            return true;
    return false;
}

bool param_admits_constant(Checker *k, TypeId t, bool is_float)
{
    if (!param_provides_pred(k, t, PI_NUMBER))
        return false;
    return !is_float || !param_provides_pred(k, t, PI_INTEGER);
}

bool param_constant_fits(Checker *k, Exact v, TypeId t, ConstValue *out)
{
    Compiler *c = k->c;
    if (param_provides_pred(k, t, PI_FLOAT)) {
        /* Under Float: it must fit f16 and bf16. */
        ConstValue a, b;
        if (!exact_to_cv(k, v, TY_F16, &a) || !exact_to_cv(k, v, TY_BF16, &b))
            return false;
        return exact_to_cv(k, v, TY_F64, out);
    }
    if (param_provides_pred(k, t, PI_NUMBER)) {
        /* Under Integer or Number: an integer from 0 to 127. */
        if (v.is_float || !exact_is_integer(v))
            return false;
        if (!exact_to_cv(k, v, TY_I8, out))
            return false;
        return !out->neg;
    }
    (void)c;
    return false;
}

/* ---- At the end of a body ------------------------------------------------------- */

void generic_finish(Checker *k)
{
    Compiler *c = k->c;
    for (uint32_t i = 0; i < k->uses.len; i++) {
        GenericUse *u = &k->uses.items[i];
        const Decl *d = decl_get(c, u->d);
        uint32_t n = d->ntparams;
        bool bad = false;
        for (uint32_t a = 0; a < n; a++) {
            u->args[a] = zonk(k, u->args[a], 0);
            bad |= u->args[a] == TY_ERROR;
        }
        if (bad)
            continue;
        /* Inferred type arguments must be storable (3.6, 8.2), except when
         * the parameter is declared `scoped` (7.10, 8.2). */
        bool recv = d->kind == DK_FN && d->count && decl_param(c, u->d, 0)->is_self;
        for (uint32_t a = 0; a < n && !bad; a++) {
            if (a < d->nprefix && recv)
                continue;
            bool allow_scoped = d->tparams && a < d->ntparams && d->tparams[a].scoped;
            if (type_is_scoped(c, u->args[a])) {
                if (allow_scoped)
                    continue;
                kerr(k, u->at, "lexical-reference-signature",
                     "a scoped type can only instantiate a `scoped` type parameter");
                bad = true;
            } else if (!u->written) {
                bad = po_check(c, k->ast, u->at, u->args[a], false, "a type argument");
            }
        }
        for (uint32_t a = 0; a < n && !bad && !u->written; a++) {
            const TParam *tp = &decl_get(c, u->d)->tparams[a];
            for (uint32_t b = 0; b < tp->nbounds; b++) {
                /* A constraint of the type a method belongs to is checked
                 * where the type is named or inferred, not again here. */
                if (a < d->nprefix && d->owner && decl_get(c, d->owner)->ntparams > a) {
                    const TParam *op = &decl_get(c, d->owner)->tparams[a];
                    bool owners = false;
                    for (uint32_t ob = 0; ob < op->nbounds && !owners; ob++)
                        owners = op->bounds[ob] == tp->bounds[b];
                    if (owners)
                        continue;
                }
                TypeId bound = type_subst(c, tp->bounds[b], u->d, u->args, n);
                if (!satisfies(c, vis_file(k), u->args[a], bound)) {
                    kerr(k, u->at, "constraint-not-satisfied", "`%s` does not satisfy `%s`",
                         type_name(c, u->args[a]), type_name(c, bound));
                    bad = true;
                    break;
                }
            }
            /* A type argument cannot be `never` or `void`... nor an error. */
        }
        if (bad)
            continue;
        if (!u->res)
            continue;
        bool open = false;
        for (uint32_t a = 0; a < n; a++)
            open |= type_is_open(c, u->args[a]);
        /* A kernel function's specialization: its closures follow its
         * type arguments (12.2; kernel_spec_finish). */
        TypeId *all = u->args;
        uint32_t nall = n;
        uint32_t sa;
        if (!open && u32map_get(&k->spec_args, u->res, &sa)) {
            uint32_t ns = type_list_len(c, sa);
            all = arena_alloc(&c->arena, (n + ns + 1) * sizeof *all);
            memcpy(all, u->args, n * sizeof *all);
            memcpy(all + n, type_list(c, sa), ns * sizeof *all);
            nall = n + ns;
        }
        k->t->res[u->res].aux = type_targs(c, all, nall);
        if (!open && d->kind == DK_FN && k->t->res[u->res].kind != RES_CONSTRAINT_METHOD)
            enqueue_instance(k, u->at, u->d, all, nall);
    }
}

/* ---- Moves (7.2, 8.4) ----------------------------------------------------------------- */

void note_move(Checker *k, NodeId e, bool final)
{
    vec_push(&k->c->arena, &k->moves, e);
    vec_push(&k->c->arena, &k->moves, k->loops.len | (final ? 0x80000000u : 0));
    if (final)
        note_value_use(k, e, MU_FINAL);
}

void note_value_use(Checker *k, NodeId e, uint32_t how)
{
    if (!e || ((!k->generic || k->subst) && !k->mframes.len))
        return;
    for (int guard = 0; guard < 1000 && ast_node(k->ast, e)->kind == N_PAREN; guard++)
        e = ast_node(k->ast, e)->a;
    uint32_t old;
    if (how == MU_BORROW && u32map_get(&k->use_kind, e, &old) && old != MU_NONE)
        return;                         /* a more specific context came first */
    u32map_put(&k->c->arena, &k->use_kind, e, how);
}

/* ---- Moving matches and borrowing loops (6.4 to 6.6) ------------------------------- */

void move_frame_open(Checker *k, NodeId node, NodeId operand)
{
    vec_push(&k->c->arena, &k->mframes, ((MoveFrame){ .node = node, .operand = operand, .lits = k->lits.len }));
}

void move_frame_bind(Checker *k, uint32_t local)
{
    if (k->mframes.len)
        u32map_put(&k->c->arena, &k->bind_frame, local + 1, k->mframes.len);
}

/* A use e of a binding (or a part of one) of an open frame: recorded,
 * unless in a guard, an `assert`, or a function literal the
 * frame does not contain, which only borrow (6.6). */
static void move_note(Checker *k, NodeId e, uint32_t local)
{
    uint32_t fr;
    if (!u32map_get(&k->bind_frame, local + 1, &fr) || fr > k->mframes.len)
        return;
    MoveFrame *f = &k->mframes.items[fr - 1];
    if (f->lits != k->lits.len || k->mguard || k->contract)
        return;
    u32map_put(&k->c->arena, &k->mpath, e, local + 1);
    vec_push(&k->c->arena, &f->cands, e);
}

void move_note_name(Checker *k, NodeId e, uint32_t local)
{
    if (k->mframes.len)
        move_note(k, e, local);
}

void move_note_part(Checker *k, NodeId e, NodeId base)
{
    if (!k->mframes.len)
        return;
    for (int guard = 0; guard < 1000 && ast_node(k->ast, base)->kind == N_PAREN; guard++)
        base = ast_node(k->ast, base)->a;
    uint32_t l;
    if (is_auto_deref(k, base) || !u32map_get(&k->mpath, base, &l))
        return;
    move_note(k, e, l - 1);
}

static bool move_only(Checker *k, TypeId t);

/* Whether a use of a value of type t that its context does not borrow
 * moves it: an owned value, or a value of a type parameter that is not
 * `Plain` (7.1, 8.4), decided on the type known here (8.2). */
static bool moves_value(Checker *k, TypeId t)
{
    t = find_type(k, t);
    if (!t || t == TY_ERROR || type_mentions_var(k->c, t))
        return false;
    if (type_kind(k->c, t) == TY_PARAM)
        return move_only(k, t);
    return type_class(k->c, t) == TC_OWNED;
}

/* Whether operand e of a moving match, or of a loop that could consume
 * it (6.5), can be moved (6.6, 7.2): a value that is not a place, a local
 * binding that is not borrowed, or a field or tuple element of one, with
 * no `drop` method on the way; `whole`: the binding that moves is all of
 * e, which a `drop` method of e's own type allows. */
static bool movable_operand(Checker *k, NodeId e, bool whole, bool named)
{
    Compiler *c = k->c;
    TypeId et = find_type(k, k->t->type[e]);
    if (!whole && et && type_drop(c, et))
        return false;
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (is_auto_deref(k, e))
            return false;
        if (k->t->flags[e] & NFL_UNWRAP)
            return true;
        switch (n->kind) {
        case N_PAREN:
            e = n->a;
            continue;
        case N_MEMBER:
            if (k->t->res[e].kind != RES_FIELD)
                return false;
            /* fallthrough */
        case N_TUPLE_INDEX: {
            TypeId bt = find_type(k, k->t->type[n->a]);
            if (bt && type_drop(c, bt))
                return false;
            e = n->a;
            continue;
        }
        case N_INDEX: case N_UNWRAP: case N_CHAIN:
            return false;
        case N_UNARY:
            return n->op != UOP_DEREF;
        case N_NAME: case N_SELF_VALUE: {
            Res r = k->t->res[e];
            if (r.kind != RES_LOCAL)
                return r.kind != RES_DECL;
            /* A match or if-let over a place borrows it: only `move e`
             * makes it owning, never an arm (7.4). */
            if (!named)
                return false;
            const LocalInfo *li = &k->body->locals.items[r.id];
            if (li->kind == LK_CONST || li->kind == LK_MUT_PARAM || loop_elem_local(li) || borrowed_param(k, r.id))
                return false;
            if (k->lits.len && r.id < k->body->closures.items[k->lits.items[k->lits.len - 1]].first_local)
                return false;   /* a capture */
            return true;
        }
        default:
            return true;
        }
    }
    return false;
}

bool loop_operand_movable(Checker *k, NodeId e)
{
    return movable_operand(k, e, true, true);
}

bool move_frame_close(Checker *k)
{
    MoveFrame f = k->mframes.items[--k->mframes.len];
    NodeId use = 0;
    uint32_t local = 0, use_how = MU_NONE;
    for (uint32_t i = 0; i < f.cands.len && !use; i++) {
        NodeId e = f.cands.items[i];
        uint32_t how = MU_NONE, l = 0;
        u32map_get(&k->use_kind, e, &how);
        u32map_get(&k->mpath, e, &l);
        if (how == MU_BORROW || how == MU_REPORTED)
            continue;
        /* A `&T` value used where its T is needed, which reads it
         * (3.10), moves it when T is owned. */
        TypeId ct = k->t->coerce[e] ? k->t->coerce[e] : k->t->type[e];
        if (how == MU_MOVE || moves_value(k, ct)) {
            use = e;
            local = l - 1;
            use_how = how;
        }
    }
    if (!use)
        return false;
    /* A loop over a place never moves it (6.5). A binding whose type is
     * the operand's is all of it (a pattern that is a name). */
    const LocalInfo *li = &k->body->locals.items[local];
    bool loop = ast_node(k->ast, f.node)->kind == N_FOR;
    if (loop || !movable_operand(k, f.operand, find_type(k, li->type) == find_type(k, k->t->type[f.operand]), false)) {
        /* The match borrows, and the lowering reports the move out of
         * its binding with the other moves out of places (7.2). When
         * other errors stop the compiler before lowering, this held
         * diagnostic reports it (diag_settle_held). A `move` at the use
         * reports its own operand. */
        if (use_how != MU_MOVE) {
            Span s = ast_span(k->ast, use);
            if (loop)
                diag_report(k->c, SEV_HELD, "move-out-of-place", s.file, s.start,
                            node_range_end(k->c, k->ast, use), s.line, s.col,
                            "a value of type `%s` is not copied implicitly, and cannot be moved out of the "
                            "variable of a loop over a place, which borrows its element%s",
                            tname(k, k->t->type[use]), for_move_hint(k->c, k->ast, li->lent_by));
            else
                diag_report(k->c, SEV_HELD, "move-out-of-place", s.file, s.start,
                            node_range_end(k->c, k->ast, use), s.line, s.col,
                            "a value of type `%s` is not copied implicitly, and can be moved only out of a local "
                            "binding, a temporary or a field of one, not out of an element, a borrowed value or a "
                            "part of a value with a `drop` method",
                            tname(k, k->t->type[use]));
        }
        return false;
    }
    k->t->flags[f.node] |= NFL_MOVING;
    note_value_use(k, f.operand, MU_MOVE);
    return true;
}

/* Whether parameter local l is borrowed: not `move`. */
bool borrowed_param(Checker *k, uint32_t l)
{
    const LocalInfo *li = &k->body->locals.items[l];
    if (li->of_borrowed)
        return true;            /* a pattern binding of such a place (7.2) */
    if (!li->is_param || !k->fn)
        return false;
    if (li->kind == LK_MUT_PARAM)
        return true;
    if (li->param_index >= decl_get(k->c, k->fn)->count)
        return false;
    return decl_param(k->c, k->fn, li->param_index)->mode != PM_MOVE;
}

/* Whether the place a scrutinee e names cannot be moved from (7.2): it is
 * reached through a reference, or rooted at a borrowed parameter or at a
 * pattern binding of such a place. A temporary or an owned local can. */
bool scrutinee_borrowed(Checker *k, NodeId e)
{
    for (int guard = 0; guard < 1000000 && e; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (is_auto_deref(k, e))
            return true;
        switch (n->kind) {
        case N_PAREN: case N_TUPLE_INDEX: case N_UNWRAP: case N_INDEX:
            e = n->a;
            continue;
        case N_MEMBER:
            if (k->t->res[e].kind != RES_FIELD)
                return false;
            e = n->a;
            continue;
        case N_NAME: case N_SELF_VALUE: {
            Res r = k->t->res[e];
            return r.kind == RES_LOCAL && borrowed_param(k, r.id);
        }
        default:
            return false;
        }
    }
    return false;
}

/* Whether a value of type t is move-only here: a type parameter not
 * constrained by `Plain` (8.4). Other owned values are those of later
 * milestones. */
static bool move_only(Checker *k, TypeId t)
{
    if (k->fn && decl_get(k->c, k->fn)->owner == k->c->prog->map_decl &&
        !strcmp(sym_text(&k->c->names, decl_get(k->c, k->fn)->name), "get"))
        return false;
    return t && type_kind(k->c, t) == TY_PARAM && !param_provides_pred(k, t, PI_PLAIN);
}

void check_moves(Checker *k)
{
    Compiler *c = k->c;
    /* The moves the checker noted: out of a borrowed parameter is an
     * error, out of a field or element not implemented. */
    for (uint32_t i = 0; i + 1 < k->moves.len; i += 2) {
        NodeId e = k->moves.items[i];
        TypeId t = k->t->type[e];
        if (k->t->coerce[e])
            continue;                   /* converted: a new value (below) */
        if (!move_only(k, t))
            continue;
        NodeId x = e;
        while (ast_node(k->ast, x)->kind == N_PAREN)
            x = ast_node(k->ast, x)->a;
        bool place = false;
        NodeId root = x;
        while (1) {
            const Node *rn = ast_node(k->ast, root);
            if (rn->kind == N_MEMBER && k->t->res[root].kind == RES_FIELD) {
                root = rn->a;
                place = true;
            } else if (rn->kind == N_TUPLE_INDEX || rn->kind == N_INDEX) {
                root = rn->a;
                place = true;
            } else if (rn->kind == N_PAREN) {
                root = rn->a;
            } else {
                break;
            }
        }
        Res r = k->t->res[root];
        uint16_t rk = ast_node(k->ast, root)->kind;
        if ((rk != N_NAME && rk != N_SELF_VALUE) || r.kind != RES_LOCAL)
            continue;                   /* a temporary */
        if (borrowed_param(k, r.id)) {
            kerr(k, e, "move-out-of-place", "a value of type `%s` is not copied implicitly, and cannot be "
                 "moved out of a borrowed parameter", type_name(c, t));
            u32map_put(&c->arena, &k->use_kind, x, MU_REPORTED);
            continue;
        }
        /* A move out of a field or tuple element of an owned local is a
         * partial move, and out of an element `move-out-of-place`: the
         * trial lowering decides both, as for concrete types (7.2). */
        (void)place;
    }
    /* Every other use of a move-only value that its context does not
     * borrow may move it. Whether a moved local is used again on some
     * path is decided by the KIR flow check of the body's trial lowering
     * (lower_program, DESIGN.md 5.4), where a type parameter is owned, as
     * for values of concrete types. */
    for (uint32_t i = 0; i + 1 < k->local_refs.len; i += 2) {
        NodeId e = k->local_refs.items[i];
        uint32_t l = k->local_refs.items[i + 1];
        if (!move_only(k, find_type(k, k->t->type[e])))
            continue;
        uint32_t how = MU_NONE;
        u32map_get(&k->use_kind, e, &how);
        if (how == MU_REPORTED || how == MU_BORROW)
            continue;
        if (l == UINT32_MAX) {
            /* A field or element, also one converted (wrapped in an
             * optional): out of a borrowed place it is an error (7.2). A
             * path through `!` or a chain link is left to the trial
             * lowering below. */
            NodeId root = e;
            for (;;) {
                const Node *rn = ast_node(k->ast, root);
                if ((rn->kind == N_MEMBER && k->t->res[root].kind == RES_FIELD)
                    || rn->kind == N_TUPLE_INDEX || rn->kind == N_INDEX || rn->kind == N_PAREN)
                    root = rn->a;
                else
                    break;
            }
            uint16_t rk = ast_node(k->ast, root)->kind;
            if ((rk == N_NAME || rk == N_SELF_VALUE) && k->t->res[root].kind == RES_LOCAL
                && borrowed_param(k, k->t->res[root].id)) {
                kerr(k, e, "move-out-of-place", "a value of type `%s` is not copied implicitly, and cannot be "
                     "moved out of a borrowed place; clone it",
                     type_name(c, find_type(k, k->t->type[e])));
                continue;
            }
            /* Through a chain link or `!`, the payload is reached in place
             * (5.5): moving a part of it out is `move-out-of-place`, which
             * the trial lowering of the body reports (7.2). */
            NodeId b = ast_node(k->ast, e)->a;
            uint16_t bk;
            while ((bk = ast_node(k->ast, b)->kind) == N_MEMBER || bk == N_INDEX || bk == N_TUPLE_INDEX
                   || bk == N_PAREN)
                b = ast_node(k->ast, b)->a;
            continue;
        }
        if (borrowed_param(k, l)) {
            /* A use that neither borrows the parameter nor is converted
             * into a new value moves it: also into a tuple, an array, a
             * struct literal or an optional result (7.2). */
            kerr(k, e, "move-out-of-place", "a value of type `%s` is not copied implicitly, and cannot be "
                 "moved out of a borrowed parameter; take it as a `move` parameter, or clone it",
                 type_name(c, find_type(k, k->t->type[e])));
        }
        /* A move of a capture, which a `fn` literal borrows and a `shared
         * fn` holds for every call, is `move-out-of-place`,
         * which the trial lowering reports as for any other body, also for
         * an `=> e` body (5.11, 7.2). */
    }
}

/* ---- Signatures of generic uses ------------------------------------------------- */

typedef bool (*VarVisit)(Checker *k, TypeId v);
static bool any_var_body(Checker *k, TypeId t, VarVisit visit, int depth);

/* Each distinct type is walked once per outermost call (WalkMemo): one
 * walked without a hit has none when met again, since the visitors are
 * idempotent, and the walk ends at the first hit. */
static bool any_var_rec(Checker *k, TypeId t, VarVisit visit, int depth)
{
    uint32_t m, seen;
    if (!type_mentions_var(k->c, t) || depth > 200 || tmemo_get(&k->vmemo, t, &seen))
        return false;
    TypeId key = t;
    if (!var_enter(k, &t, &m))
        return false;
    tmemo_enter(k, &k->vmemo);
    bool r = any_var_body(k, t, visit, depth);
    if (!r)
        tmemo_put(k, &k->vmemo, key, 1);
    tmemo_leave(&k->vmemo);
    var_leave(k, m);
    return r;
}

static bool any_var_body(Checker *k, TypeId t, VarVisit visit, int depth)
{
    Compiler *c = k->c;
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_VAR:
        return visit(k, t);
    case TY_ARRAY: case TY_VECTOR: case TY_MATRIX:
        if ((ty->flags & TYF_PLEN) && any_var_rec(k, (TypeId)ty->n, visit, depth + 1))
            return true;
        return any_var_rec(k, ty->a, visit, depth + 1);
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_PTR:
    case TY_COMPLEX: case TY_ONCE_FN: case TY_SHARED:
        return any_var_rec(k, ty->a, visit, depth + 1);
    case TY_ERRUNION:
        return any_var_rec(k, ty->a, visit, depth + 1) || any_var_rec(k, (TypeId)ty->n, visit, depth + 1);
    case TY_TUPLE: case TY_IFACE: case TY_TARGS: case TY_FN: case TY_CEXPR: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t i = 0; i < n; i++) {
            if (ty->kind == TY_FN && i > 0 && i % 2 == 0)
                continue;
            if (any_var_rec(k, type_list(c, t)[i], visit, depth + 1))
                return true;
        }
        return false;
    }
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        const Decl *dp = decl_get(c, type_decl(c, t));
        if (!dp->generic)
            return false;
        for (uint32_t i = 0; i < decl_get(c, dp->generic)->ntparams; i++)
            if (any_var_rec(k, dp->targs[i], visit, depth + 1))
                return true;
        return false;
    }
    case TY_PAYLOAD:
        return any_var_rec(k, type_nominal(c, TY_ENUM, ty->a), visit, depth + 1);
    default:
        return false;
    }
}

static bool any(Checker *k, TypeId v)
{
    (void)k, (void)v;
    return true;
}

bool type_has_var(Checker *k, TypeId t)
{
    return any_var_rec(k, t, any, 0);
}


static bool default_call_literal(Checker *k, TypeId t)
{
    uint8_t cls = var_class(k, t);
    if (cls == VC_INT || cls == VC_FLOAT)
        unify(k, t, cls == VC_FLOAT ? TY_F64 : TY_I64);
    return false;
}

TypeId finish_call_type(Checker *k, TypeId t)
{
    any_var_rec(k, t, default_call_literal, 0);
    return zonk(k, t, 0);
}


bool owner_args(Checker *k, TypeId owner, uint32_t n, TypeId *out)
{
    Compiler *c = k->c;
    if (!n)
        return true;            /* also a built-in type's (builtin_owner) */
    owner = find_type(k, owner);
    TypeKind tk = type_kind(c, owner);
    if (tk != TY_STRUCT && tk != TY_ENUM && tk != TY_UNION && tk != TY_DISTINCT)
        return false;
    DeclId d = type_decl(c, owner);
    const Decl *dp = decl_get(c, d);
    DeclId g = dp->generic ? dp->generic : d;
    if (decl_get(c, g)->ntparams < n)
        return false;
    for (uint32_t i = 0; i < n; i++)
        out[i] = dp->generic ? dp->targs[i] : type_param(c, g, i);
    return true;
}

bool infer_specialization_key(Compiler *c, DeclId primary, TypeId signature, TypeId *args)
{
    Checker k = { .c = c };
    uint32_t n = decl_get(c, primary)->ntparams;
    for (uint32_t i = 0; i < n; i++)
        args[i] = new_var(&k, VC_ANY);
    TypeId pattern = type_subst(c, decl_get(c, primary)->type, primary, args, n);
    if (!unify(&k, pattern, signature))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        args[i] = find_type(&k, args[i]);
        if (type_has_var(&k, args[i]) || type_is_open(c, args[i]))
            return false;
        args[i] = zonk(&k, args[i], 0);
    }
    return true;
}

TypeId generic_sig(Checker *k, DeclId d, TypeId owner, NodeId at, TypeId **args_out)
{
    Compiler *c = k->c;
    const Decl *dp = decl_get(c, d);
    *args_out = NULL;
    uint32_t n = dp->ntparams;
    if (!n || dp->type == TY_ERROR)
        return dp->type;
    /* Function values need the written arguments of the function itself.
     * Calls with inferred own arguments use call_signature (8.2). */
    TypeId *deco = n > dp->nprefix ? decorator_targs(c, k->file, at) : NULL;
    if (deco) {
        *args_out = deco;
        return type_subst(c, dp->type, d, deco, n);
    }
    if (n > dp->nprefix) {
        kerr(k, at, "type-argument-count", "`%s` takes %u type argument%s, written after its name (8.2)",
             sym_text(&c->names, dp->name), n - dp->nprefix, n - dp->nprefix == 1 ? "" : "s");
        return TY_ERROR;
    }
    TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
    if (!owner_args(k, owner, dp->nprefix, args))
        return TY_ERROR;
    *args_out = args;
    return type_subst(c, decl_get(c, d)->type, d, args, n);
}
