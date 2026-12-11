/* The type checker: `scope`, `spawn` and `select` (spec 11.2-11.5). See
 * check_internal.h and bootstrap/DESIGN.md section 7.
 *
 * The checker types these constructs and checks their options, their
 * target scopes and the result types of tasks. It rejects writable worker
 * inputs from their parameter contracts before lending is considered.
 * The remaining argument rules (copied, moved or lent read-only until
 * scope exit) are checked by lowering (lower.c, lower_spawn),
 * where the borrow checker also sees them, so that one run reports them
 * beside the borrow errors they come with. Held checker diagnostics preserve
 * independently decidable local-place lending errors if typing errors stop
 * lowering. */
#include "check_internal.h"
#include "lower.h"

#include <string.h>

static TypeId bad(Checker *k, NodeId e)
{
    return set_type(k, e, TY_ERROR);
}

static bool sym_is(Checker *k, Sym s, const char *text)
{
    return s && sym_len(&k->c->names, s) == strlen(text) && !strcmp(sym_text(&k->c->names, s), text);
}

static TypeId decl_type(Checker *k, DeclId d)
{
    return d ? decl_get(k->c, d)->type : 0;
}

/* ---- scope --------------------------------------------------------------------- */

void check_scope(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    TypeId scope_t = decl_type(k, c->prog->scope_decl);
    if (!scope_t || !k->body) {
        not_implemented(c, k->ast, s, "`scope` without the standard library");
        return;
    }
    k->impure_seen = true;
    if (k->pure)
        kerr(k, s, "impure-operation", "pure and hermetic code cannot start tasks");
    Sym name = 0;
    NodeId name_at = s;
    bool fail_fast = false, have_time = false;
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++) {
        NodeId o = ast_list(k->ast, n->a)[i];
        const Node *on = ast_node(k->ast, o);
        if (on->b) {
            bool timeout = sym_is(k, on->a, "timeout"), deadline = sym_is(k, on->a, "deadline");
            if (!timeout && !deadline) {
                kerr(k, o, "unknown-option", "`scope` takes its name, `timeout = d`, `deadline = t` and "
                     "`fail_fast`, not `%s =`", sym_text(&c->names, on->a));
                check_expr(k, on->b, TY_NONE);
                continue;
            }
            if (have_time)
                kerr(k, o, "duplicate-option", "a scope takes one `timeout` or `deadline`");
            have_time = true;
            TypeId want = decl_type(k, timeout ? c->prog->duration_decl : c->prog->instant_decl);
            if (!want) {
                not_implemented(c, k->ast, o, "a scope deadline without std/time");
                continue;
            }
            check_expect(k, on->b, want);
            continue;
        }
        /* In option position `fail_fast` is the flag, whatever is in
         * scope (11.3). */
        if (sym_is(k, on->a, "fail_fast")) {
            if (fail_fast)
                kerr(k, o, "duplicate-option", "`fail_fast` is given twice");
            fail_fast = true;
            continue;
        }
        if (name) {
            kerr(k, o, "duplicate-option", "a scope has one name");
            continue;
        }
        name = on->a;
        name_at = o;
    }
    scope_open(k);
    /* The handle: the name's local, or a hidden one (DESIGN.md 7.3). */
    uint32_t h = add_local(k, name, scope_t, name_at, LK_VALUE, false);
    if (name)
        declare(k, name, h, name_at);
    k->t->res[s] = (Res){ RES_LOCAL, h, 0 };
    vec_push(&c->arena, &k->task_frames, ((TaskFrame){ h, k->lits.len, fail_fast }));
    check_block(k, n->b, true);
    k->task_frames.len--;
    scope_close(k);
}

/* ---- spawn --------------------------------------------------------------------- */

/* A worker receives read access or its own value, never a mutable view
 * or a borrowing callback into its controller (11.2, Worker inputs). */
static bool spawn_input_rejected(Checker *k, NodeId at, TypeId pt, ParamMode pm)
{
    Compiler *c = k->c;
    pt = zonk(k, pt, 0);
    if (!pt || pt == TY_ERROR)
        return false;
    TypeId u = type_underlying(c, pt);
    if (pm == PM_MUT || type_is_mut_view(c, u)
        || (type_kind(c, u) == TY_FN && !type_is_block(c, u))) {
        kerr(k, at, "task-input-not-read-only", "a worker cannot receive mutable access or a borrowing "
             "callback from its controller; use read inputs, owned results or a `shared fn` callback");
        return true;
    }
    TypeId actual = zonk(k, k->t->coerce[at] ? k->t->coerce[at] : k->t->type[at], 0);
    if ((!type_mentions_var(c, pt) && !type_sendable(c, pt))
        || (actual && actual != TY_ERROR && !type_mentions_var(c, actual) && !type_sendable(c, actual))) {
        kerr(k, at, "task-input-not-sendable",
             "a worker input must have task-free `Send` data, not controller authority");
        return true;
    }
    return false;
}

/* Generic argument metadata is finalized at the end of the body. During
 * initial checking the existing use record already has the substituted
 * arguments, including inference variables, needed for the call contract. */
static TypeId spawn_decl_signature(Checker *k, NodeId callee, Res cr)
{
    Compiler *c = k->c;
    TypeId sig = decl_get(c, cr.id)->type;
    if (cr.kind == RES_CONSTRAINT_METHOD) {
        NodeId named = callee;
        if (ast_node(k->ast, named)->kind == N_INDEX)
            named = ast_node(k->ast, named)->a;
        if (ast_node(k->ast, named)->kind == N_MEMBER) {
            const Node *member = ast_node(k->ast, named);
            TypeId receiver = find_type(k, k->t->type[member->a]);
            while (type_kind(c, receiver) == TY_BORROW)
                receiver = type_elem(c, receiver);
            IfaceMethod im;
            if (type_kind(c, receiver) == TY_PARAM && param_method(k, receiver, member->b, &im))
                sig = im.type;
        }
    }
    if (cr.aux)
        return type_subst(c, sig, cr.id, type_list(c, cr.aux), type_list_len(c, cr.aux));
    if (decl_get(c, cr.id)->ntparams)
        for (uint32_t i = k->uses.len; i-- > 0;) {
            const GenericUse *u = &k->uses.items[i];
            if (u->res == callee && u->d == cr.id)
                return type_subst(c, sig, cr.id, u->args, decl_get(c, cr.id)->ntparams);
        }
    return sig;
}

/* Resolve just the call's parameter contract, not a concrete implementation.
 * Known interface contracts must not hide a rejected worker input. */
static bool spawn_inputs_rejected(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *call = ast_node(k->ast, e);
    /* Blocks have their own call-form error: they cannot cross a task
     * boundary at all, independently of the worker-input restriction. */
    if (call->c)
        return false;
    for (uint32_t i = 0; i < ast_list_len(k->ast, call->b); i++)
        if (type_is_block(c, find_type(k, k->t->type[ast_list(k->ast, call->b)[i]])))
            return false;
    Res cr = k->t->res[call->a];
    NodeId named = call->a, recv = 0;
    if (ast_node(k->ast, named)->kind == N_INDEX)
        named = ast_node(k->ast, named)->a;
    bool method = cr.kind == RES_METHOD || cr.kind == RES_CONSTRAINT_METHOD || cr.kind == RES_DYN_METHOD;
    if (method && ast_node(k->ast, named)->kind == N_MEMBER)
        recv = ast_node(k->ast, named)->a;
    TypeId sig = TY_NONE;
    if (cr.kind == RES_METHOD || cr.kind == RES_CONSTRAINT_METHOD
        || (cr.kind == RES_DECL && decl_get(c, cr.id)->kind == DK_FN)) {
        sig = spawn_decl_signature(k, call->a, cr);
    } else if (cr.kind == RES_DYN_METHOD && recv) {
        TypeId rt = find_type(k, k->t->type[recv]);
        for (;;) {
            TypeId bt = box_target(c, rt);
            if (bt)
                rt = bt;
            else if (type_kind(c, rt) == TY_SHARED)
                rt = type_elem(c, rt);
            else
                break;
        }
        IfaceMethod im;
        if (type_kind(c, rt) == TY_DYN && iface_method(c, type_elem(c, rt), rt, cr.id, &im))
            sig = im.type;
    } else {
        sig = find_type(k, k->t->type[call->a]);
        if (type_kind(c, sig) == TY_SHARED)
            sig = type_elem(c, sig);
    }
    sig = zonk(k, sig, 0);
    if (type_kind(c, sig) != TY_FN)
        return false;
    uint32_t first = recv ? 1 : 0, np = type_fn_param_count(c, sig);
    bool rejected = false;
    if (recv && np)
        rejected |= spawn_input_rejected(k, recv, type_fn_param(c, sig, 0), type_fn_param_mode(c, sig, 0));
    uint32_t na = ast_list_len(k->ast, call->b);
    for (uint32_t i = 0; i < na && first + i < np; i++) {
        NodeId a = ast_list(k->ast, call->b)[i];
        rejected |= spawn_input_rejected(k, a, type_fn_param(c, sig, first + i),
                                         type_fn_param_mode(c, sig, first + i));
    }
    return rejected;
}

TypeId check_spawn(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    DeclId task = c->prog->task_decl;
    TypeId scope_t = decl_type(k, c->prog->scope_decl);
    if (!task || !scope_t || !k->body) {
        not_implemented(c, k->ast, e, "`spawn` without the standard library");
        return bad(k, e);
    }
    k->impure_seen = true;
    if (k->pure)
        kerr(k, e, "impure-operation", "pure and hermetic code cannot start tasks");
    uint32_t flags = 0, target = UINT32_MAX;
    NodeId target_at = 0;
    bool pinned = false, stack = false;
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++) {
        NodeId o = ast_list(k->ast, n->a)[i];
        const Node *on = ast_node(k->ast, o);
        if (on->b) {
            if (!sym_is(k, on->a, "stack")) {
                kerr(k, o, "unknown-option", "`spawn` takes a scope's name, `pinned` and "
                     "`stack = n`, not `%s =`", sym_text(&c->names, on->a));
                check_expr(k, on->b, TY_NONE);
                continue;
            }
            if (stack)
                kerr(k, o, "duplicate-option", "`stack` is given twice");
            stack = true;
            check_expect(k, on->b, TY_USIZE);
            continue;
        }
        if (sym_is(k, on->a, "pinned")) {
            if (pinned)
                kerr(k, o, "duplicate-option", "`%s` is given twice", sym_text(&c->names, on->a));
            pinned = true;
            continue;
        }
        uint32_t l;
        if (!lookup_local(k, on->a, &l)) {
            kerr(k, o, "undefined-name", "`%s` is not defined", sym_text(&c->names, on->a));
            continue;
        }
        k->local_uses.items[l]++;
        TypeId lt = find_type(k, k->body->locals.items[l].type);
        if (lt != scope_t) {
            if (lt != TY_ERROR)
                kerr(k, o, "type-mismatch", "a `spawn` option that is a name must name a `Scope`, and "
                     "`%s` is a `%s`", sym_text(&c->names, on->a), tname(k, lt));
            continue;
        }
        if (target != UINT32_MAX) {
            kerr(k, o, "duplicate-option", "a task is spawned into one scope");
            continue;
        }
        target = l;
        target_at = o;
        k->t->res[o] = (Res){ RES_LOCAL, l, 0 };
    }
    if (target != UINT32_MAX) {
        /* A scope of an enclosing body, named in a function literal, is a
         * capture (11.2: Spawning from a function literal). */
        bool lit = k->local_lits.len > target && k->local_lits.items[target] != k->lits.len;
        if (lit)
            note_capture(k, target, target_at);
        flags |= SPF_MOVED;
        for (uint32_t i = k->task_frames.len; i-- > 0;) {
            const TaskFrame *f = &k->task_frames.items[i];
            if (f->handle == target) {
                flags = (flags & ~SPF_MOVED) | SPF_FRAME | (f->fail_fast ? SPF_FAIL_FAST : 0);
                break;
            }
        }
        if (lit) {
            flags |= SPF_LIT;
            /* Each literal between the spawn and the scope's body lists
             * it: the body that forms the outermost holds the loans. */
            if (flags & SPF_FRAME)
                for (uint32_t i = k->lits.len; i-- > 0;) {
                    ClosureInfo *ci = &k->body->closures.items[k->lits.items[i]];
                    if (target >= ci->first_local)
                        break;
                    vec_push(&c->arena, &ci->spawns, e);
                }
        }
    } else {
        for (uint32_t i = k->task_frames.len; i-- > 0;) {
            const TaskFrame *f = &k->task_frames.items[i];
            if (f->lits == k->lits.len) {
                target = f->handle;
                flags |= SPF_FRAME | (f->fail_fast ? SPF_FAIL_FAST : 0);
                break;
            }
        }
        if (target == UINT32_MAX) {
            kerr(k, e, "spawn-outside-scope", "`spawn` must be inside a `scope` block of this function, or "
                 "name a scope: `spawn (s) f()`");
            if (ast_node(k->ast, n->b)->kind == N_CALL)
                check_expr(k, n->b, TY_NONE);
            return bad(k, e);
        }
    }
    if (pinned)
        flags |= SPF_PINNED;
    const Node *op = ast_node(k->ast, n->b);
    if (op->kind != N_CALL) {
        kerr(k, e, "spawn-not-a-call", "`spawn` runs a call: `spawn f(args)`");
        check_expr(k, n->b, TY_NONE);
        return bad(k, e);
    }
    /* In pure code the `spawn` is reported, once (14.1): its call is not
     * reported again. */
    bool saved_pure = k->pure;
    k->pure = false;
    uint32_t errs = c->error_count;
    TypeId r = check_expr(k, n->b, TY_NONE);
    k->pure = saved_pure;
    k->t->res[e] = (Res){ RES_LOCAL, target, flags };
    /* Diagnose the input contract before lending or call-form fallbacks.
     * A rejected input creates no loan and therefore no overlap cascade. */
    if (spawn_inputs_rejected(k, n->b))
        return bad(k, e);
    vec_push(&c->arena, &k->deferred, ((Deferred){ DF_SPAWN, e, n->b }));
    if (find_type(k, r) == TY_ERROR)
        return bad(k, e);
    /* A block runs inside the call that gave it, never in a task (5.15),
     * and a `fn` value only during the call it was given to (11.2). */
    TypeId cft = find_type(k, k->t->type[op->a]);
    if (type_kind(c, cft) == TY_ONCE_FN) {
        kerr(k, e, "spawn-not-a-call", "`spawn` cannot directly invoke a `once fn` (11.2)");
        return bad(k, e);
    }
    if (type_is_block(c, cft)) {
        kerr(k, e, "spawn-not-a-call", "`spawn` runs a call of a function, not of a block (5.15)");
        return bad(k, e);
    }
    Res cres = k->t->res[op->a];
    if (cft && cft != TY_ERROR && type_kind(c, cft) == TY_FN && cres.kind != RES_DECL && cres.kind != RES_METHOD) {
        kerr(k, e, "spawn-not-a-call", "`spawn` runs a call of a named function, a method or a `shared fn`, "
             "not of a `fn` value (11.2)");
        return bad(k, e);
    }
    bool blk = false;
    if (op->c && c->error_count == errs) {
        kerr(k, op->c, "parameter-only-type", "a task cannot run a block: a block argument is not passed to `spawn` (5.15)");
        blk = true;
    }
    for (uint32_t i = 0; i < ast_list_len(k->ast, op->b); i++) {
        NodeId a = ast_list(k->ast, op->b)[i];
        if (type_is_block(c, find_type(k, k->t->type[a]))) {
            kerr(k, a, "parameter-only-type", "a task cannot run a block: a block is not passed to `spawn` (5.15)");
            blk = true;
        }
    }
    if (blk)
        return bad(k, e);
    TypeId result = zonk(k, r, 0);
    if (!type_mentions_var(c, result) && !type_sendable(c, result)) {
        kerr(k, e, "task-result-not-sendable",
             "a worker result must have task-free `Send` data; return owned data instead of live child handles");
        return bad(k, e);
    }
    TypeId *args = arena_alloc(&c->arena, sizeof *args);
    args[0] = r;
    TypeId t = instantiate_type(c, task, args);
    use_generic(k, e, 0, task, args);
    /* A pinned spawn needs a thread of its own, and can fail (11.2). */
    if (pinned) {
        if (!c->prog->spawn_error) {
            not_implemented(c, k->ast, e, "a pinned task without the standard library");
            return bad(k, e);
        }
        t = type_errunion(c, t, decl_type(k, c->prog->spawn_error));
    }
    return set_type(k, e, t);
}

bool spawn_result_droppable(Checker *k, NodeId e)
{
    const Node *n = ast_node(k->ast, e);
    /* `try spawn (pinned) f();` (11.2): the error is handled, and the
     * handle of a `void` task may go as a spawn's does. */
    bool tried = false;
    if (n->kind == N_TRY) {
        e = n->a;
        n = ast_node(k->ast, e);
        tried = true;
    }
    if (n->kind != N_SPAWN)
        return false;
    Res r = k->t->res[e];
    if (r.kind != RES_LOCAL || ((r.aux & SPF_PINNED) != 0) != tried)
        return false;
    TypeId t = find_type(k, k->t->type[n->b]);
    return t == TY_VOID || t == TY_NEVER;
}

/* A spawn in a function literal into a scope of an enclosing body
 * (SPF_LIT) that lends a local declared inside that scope, the
 * literal's own included, by its name (11.2: task-lend-inside-scope).
 * Lowering checks every argument (lower.c, spawn_check_arg); this
 * finds the common case early, so that it is reported beside the
 * checker's errors on the literal's captures. */
static void spawn_lit_locals(Checker *k, NodeId sp, Res sr)
{
    Compiler *c = k->c;
    const Node *call = ast_node(k->ast, ast_node(k->ast, sp)->b);
    if (call->kind != N_CALL)
        return;
    Res cr = k->t->res[call->a];
    uint32_t first;
    if (cr.kind == RES_METHOD)
        first = 1;
    else if (cr.kind == RES_DECL && decl_get(c, cr.id)->kind == DK_FN)
        first = 0;
    else
        return;
    const Decl *fd = decl_get(c, cr.id);
    TypeId scope_t = decl_type(k, c->prog->scope_decl);
    uint32_t na = ast_list_len(k->ast, call->b);
    for (uint32_t i = 0; i < na && first + i < fd->count; i++) {
        NodeId a = ast_list(k->ast, call->b)[i];
        const Param *p = decl_param(c, cr.id, first + i);
        if (p->mode == PM_MOVE)
            continue;
        NodeId x = a;
        while (ast_node(k->ast, x)->kind == N_PAREN || ast_node(k->ast, x)->kind == N_MUT_ARG)
            x = ast_node(k->ast, x)->a;
        Res xr = k->t->res[x];
        if (ast_node(k->ast, x)->kind != N_NAME || xr.kind != RES_LOCAL || xr.id <= sr.id)
            continue;
        TypeId t = zonk(k, k->t->coerce[a] ? k->t->coerce[a] : k->t->type[a], 0);
        if (t == TY_ERROR || type_has_var(k, t) || t == scope_t)
            continue;
        if (p->mode == PM_BORROW && type_class(c, t) != TC_SECOND_CLASS)
            continue;               /* moved or copied into the task */
        kerr(k, a, "task-lend-inside-scope", "a place lent to a task must belong to a variable declared outside "
             "the scope the task is spawned into, so that it lives until the scope exits");
    }
}

/* Preserve lending errors that can be decided from a known parameter and a
 * local-rooted place even when another typing error prevents lowering. As for
 * held move diagnostics, successful programs leave these to the lowering,
 * which also checks temporary borrows and whole-scope loan conflicts. */
static uint32_t spawn_checked_root(Checker *k, NodeId e)
{
    for (;;) {
        const Node *n = ast_node(k->ast, e);
        switch (n->kind) {
        case N_PAREN: case N_MUT_ARG: case N_UNWRAP:
        case N_INDEX: case N_TUPLE_INDEX:
            e = n->a;
            break;
        case N_MEMBER:
            if (k->t->res[e].kind != RES_FIELD)
                return UINT32_MAX;
            e = n->a;
            break;
        case N_NAME: case N_SELF_VALUE:
            return k->t->res[e].kind == RES_LOCAL ? k->t->res[e].id : UINT32_MAX;
        default:
            return UINT32_MAX;
        }
    }
}

static void spawn_hold_place(Checker *k, NodeId a, TypeId pt, ParamMode pm, Res sr)
{
    Compiler *c = k->c;
    pt = zonk(k, pt, 0);
    if (!pt || pt == TY_ERROR || type_has_var(k, pt) || pm == PM_MOVE)
        return;
    TypeKind pk = type_kind(c, type_underlying(c, pt));
    if (pk != TY_SLICE && pk != TY_VIEW)
        return;
    uint32_t root = spawn_checked_root(k, a);
    if (root == UINT32_MAX)
        return;
    const char *slug = NULL;
    if ((sr.aux & SPF_FRAME) && root > sr.id)
        slug = "task-lend-inside-scope";
    else if (!(sr.aux & SPF_FRAME) || (sr.aux & (SPF_MOVED | SPF_LIT)))
        slug = "task-lend-escapes";
    if (!slug)
        return;
    Span sp = ast_span(k->ast, a);
    diag_report(c, SEV_HELD, slug, sp.file, sp.start, node_range_end(c, k->ast, a), sp.line, sp.col,
                "this argument needs a place lent until the task's scope exits, but its place cannot be lent there");
}

static void spawn_hold_lending(Checker *k, NodeId e, Res sr)
{
    Compiler *c = k->c;
    const Node *call = ast_node(k->ast, e);
    if (call->kind != N_CALL)
        return;
    Res cr = k->t->res[call->a];
    TypeId sig;
    uint32_t first = 0;
    if (cr.kind == RES_METHOD || (cr.kind == RES_DECL && decl_get(c, cr.id)->kind == DK_FN)) {
        sig = spawn_decl_signature(k, call->a, cr);
        sig = zonk(k, sig, 0);
        if (type_kind(c, sig) != TY_FN)
            return;
        if (cr.kind == RES_METHOD) {
            NodeId callee = call->a;
            if (ast_node(k->ast, callee)->kind == N_INDEX)
                callee = ast_node(k->ast, callee)->a;
            if (ast_node(k->ast, callee)->kind != N_MEMBER || !type_fn_param_count(c, sig))
                return;
            spawn_hold_place(k, ast_node(k->ast, callee)->a, type_fn_param(c, sig, 0),
                             type_fn_param_mode(c, sig, 0), sr);
            first = 1;
        }
    } else {
        sig = zonk(k, k->t->type[call->a], 0);
        if (type_kind(c, sig) != TY_SHARED)
            return;
        sig = type_get(c, sig)->a;
        if (type_kind(c, sig) != TY_FN)
            return;
    }
    uint32_t na = ast_list_len(k->ast, call->b), np = type_fn_param_count(c, sig);
    for (uint32_t i = 0; i < na && first + i < np; i++)
        spawn_hold_place(k, ast_list(k->ast, call->b)[i], type_fn_param(c, sig, first + i),
                         type_fn_param_mode(c, sig, first + i), sr);
}

void run_spawn_deferred(Checker *k, const Deferred *d)
{
    Compiler *c = k->c;
    /* Repeat boundary checks after inference. Already rejected calls have
     * an error type and must not acquire deferred loans or cascades. */
    if (k->t->type[d->node] == TY_ERROR || spawn_inputs_rejected(k, d->operand))
        return;
    TypeId result = zonk(k, k->t->type[d->operand], 0);
    if (result != TY_ERROR && !type_mentions_var(c, result) && !type_sendable(c, result)) {
        kerr(k, d->node, "task-result-not-sendable",
             "a worker result must have task-free `Send` data; return owned data instead of live child handles");
        return;
    }
    Res sr0 = k->t->res[d->node];
    spawn_hold_lending(k, d->operand, sr0);
    if (sr0.kind == RES_LOCAL && (sr0.aux & SPF_LIT) && (sr0.aux & SPF_FRAME) && !(sr0.aux & SPF_MOVED))
        spawn_lit_locals(k, d->node, sr0);
    TypeId r = zonk(k, k->t->type[d->operand], 0);
    if (r == TY_ERROR || type_has_var(k, r))
        return;
    if (po_check(c, k->ast, d->node, r, false, "the result of a task"))
        return;
    /* A scope that is not a `scope` block of this body (a `Scope`
     * parameter or value) may be `fail_fast`: its tasks' errors must
     * convert to `Error` (11.3). */
    uint32_t aux = k->t->res[d->node].aux;
    if (((aux & SPF_FAIL_FAST) || !(aux & SPF_FRAME)) && type_kind(c, r) == TY_ERRUNION) {
        TypeId et = type_err(c, r);
        if (et != TY_ERROR && !error_converts(c, et))
            kerr(k, d->node, "fail-fast-error-not-convertible", (aux & SPF_FAIL_FAST)
                 ? "a `fail_fast` scope keeps its tasks' first error as an `Error`, and `%s` does not "
                   "convert to `Error`: it must be sendable and conform to `Format`"
                 : "a task spawned into a `Scope` value may be in a `fail_fast` scope, which keeps its "
                   "tasks' first error as an `Error`, and `%s` does not convert to `Error`: it must be "
                   "sendable and conform to `Format`", tname(k, et));
    }
}

/* ---- select -------------------------------------------------------------------- */

/* T of an `Op[T]`, or 0. */
static TypeId op_result(Checker *k, TypeId t)
{
    Compiler *c = k->c;
    t = find_type(k, t);
    if (!c->prog->op_decl || type_kind(c, t) != TY_STRUCT)
        return 0;
    const Decl *d = decl_get(c, type_decl(c, t));
    if (d->generic != c->prog->op_decl || !d->targs)
        return 0;
    return d->targs[0];
}

/* An `Op[T]` exists only as the operand of a `select` arm (11.5): a
 * call that makes one elsewhere, or a function that makes one named as
 * a value, is `op-outside-select`. Called for every call and every name
 * of a function as a value, after it is checked. */
bool check_op_use(Checker *k, NodeId e, TypeId t)
{
    Compiler *c = k->c;
    if (k->subst)
        return false;
    const Node *n = ast_node(k->ast, e);
    if (!c->prog->op_decl || e == k->select_op)
        return false;
    if (n->kind == N_CALL) {
        if (op_result(k, t)) {
            kerr(k, e, "op-outside-select", "an operation function is called only as the whole head of a "
                 "`select` arm (11.5)");
            return true;
        }
        return false;
    }
    Res r = k->t->res[e];
    if (r.kind != RES_METHOD && r.kind != RES_DECL)
        return false;
    t = find_type(k, t);
    if (type_kind(c, t) == TY_SHARED)
        t = type_elem(c, t);
    if (type_kind(c, t) == TY_FN && op_result(k, type_fn_ret(c, t))) {
        kerr(k, e, "op-outside-select", "an operation function is called only as the whole head of a "
             "`select` arm, never named as a value (11.5)");
        return true;
    }
    return false;
}

/* The slug for naming method `name` of type t through a value, `x.m`
 * without a call: `op-outside-select` for an operation function,
 * else NULL. */
const char *method_value_slug(Checker *k, TypeId t, Sym name)
{
    Compiler *c = k->c;
    TypeKind tk = type_kind(c, t);
    if (tk < TY_STRUCT || tk > TY_DISTINCT)
        return NULL;
    DeclId owner = type_decl(c, t);
    if (decl_get(c, owner)->generic)
        owner = decl_get(c, owner)->generic;
    DeclId md = lookup_method(c, owner, name);
    if (!md || decl_get(c, md)->kind != DK_FN)
        return NULL;
    if (c->prog->op_decl) {
        TypeId ft = decl_get(c, md)->type;
        if (ft && ft != TY_ERROR && type_kind(c, ft) == TY_FN) {
            TypeId rt = type_fn_ret(c, ft);
            if (type_kind(c, rt) == TY_STRUCT && (type_decl(c, rt) == c->prog->op_decl
                                                  || decl_get(c, type_decl(c, rt))->generic == c->prog->op_decl))
                return "op-outside-select";
        }
    }
    return NULL;
}

void check_select(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    if (!k->body || !c->prog->op_decl) {
        not_implemented(c, k->ast, s, "`select` without the standard library");
        return;
    }
    k->impure_seen = true;
    if (k->pure)
        kerr(k, s, "impure-operation", "pure and hermetic code cannot wait in a `select`");
    bool has_cancelled = false, has_default = false;
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++) {
        NodeId arm = ast_list(k->ast, n->a)[i];
        const Node *an = ast_node(k->ast, arm);
        const Node *on = ast_node(k->ast, an->b);
        uint32_t kind = SEL_OP;
        if (on->kind == N_NAME) {
            if (sym_is(k, on->a, "_"))
                kind = SEL_DEFAULT;
            else if (sym_is(k, on->a, "cancelled"))
                kind = SEL_CANCELLED;
        }
        if (kind != SEL_OP) {
            bool *seen = kind == SEL_DEFAULT ? &has_default : &has_cancelled;
            if (an->a)
                kerr(k, arm, "invalid-select-arm", "the `%s` arm of a `select` binds nothing",
                     kind == SEL_DEFAULT ? "_" : "cancelled");
            else if (*seen)
                kerr(k, arm, "invalid-select-arm", "a `select` has at most one `%s` arm",
                     kind == SEL_DEFAULT ? "_" : "cancelled");
            *seen = true;
            k->t->res[arm] = (Res){ RES_NONE, 0, kind };
            check_block(k, an->c, true);
            continue;
        }
        NodeId saved_op = k->select_op, opn = an->b;
        while (ast_node(k->ast, opn)->kind == N_PAREN)
            opn = ast_node(k->ast, opn)->a;
        k->select_op = opn;
        TypeId ot = check_expr(k, an->b, TY_NONE);
        k->select_op = saved_op;
        TypeId rt = op_result(k, ot);
        if (!rt) {
            if (find_type(k, ot) != TY_ERROR)
                kerr(k, an->b, "type-mismatch", "a `select` arm needs an operation, an `Op[T]`, and this "
                     "is a `%s`", tname(k, ot));
            rt = TY_ERROR;
        }
        scope_open(k);
        uint32_t bind = 0;
        if (an->a && !sym_is(k, an->a, "_")) {
            uint32_t l = add_local(k, an->a, rt, arm, LK_VALUE, false);
            declare(k, an->a, l, arm);
            bind = l + 1;
        }
        k->t->res[arm] = (Res){ RES_NONE, bind, SEL_OP };
        check_block(k, an->c, true);
        scope_close(k);
    }
    if (has_cancelled)
        return;
    /* It fails the function with E.cancelled() (11.5); a function
     * literal is a function of its own, with its own result type. */
    TypeId rt = find_type(k, k->ret);
    if (rt == TY_ERROR)
        return;
    if (is_var(k, rt)) {
        kerr(k, s, "select-needs-cancel", "a `select` without a `cancelled` arm fails its function with "
             "`E.cancelled()` when cancelled, and this function literal's result type is not known here: "
             "write it, `fn() T ! E { ... }`");
        return;
    }
    if (type_kind(c, rt) == TY_ERRUNION) {
        TypeId et = type_err(c, rt);
        if (et == TY_ERROR || satisfies(c, vis_file(k), et, type_iface(c, 0, PI_CANCEL, NULL, 0)))
            return;
    }
    kerr(k, s, "select-needs-cancel", "a `select` without a `cancelled` arm fails its function with "
         "`E.cancelled()` when cancelled, and this function's result `%s` has no error type that "
         "conforms to `Cancel`", tname(k, rt));
}
