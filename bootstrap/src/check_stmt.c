/* The type checker: statements, blocks, locals and function bodies (spec
 * chapters 4 and 6). See check_internal.h and bootstrap/DESIGN.md section 4. */
#include "check_internal.h"

#include <string.h>

static const char *sym(Checker *k, Sym s)
{
    return sym_text(&k->c->names, s);
}

static bool is_underscore(Checker *k, Sym s)
{
    return s && sym_len(&k->c->names, s) == 1 && sym(k, s)[0] == '_';
}

/* ---- Scopes and locals ------------------------------------------------------------ */

void scope_open(Checker *k)
{
    vec_push(&k->c->arena, &k->scope_marks, k->entries.len);
    vec_push(&k->c->arena, &k->scope_ids, k->next_scope++);
    vec_push(&k->c->arena, &k->scope_has_defer, 0);
}

void scope_close(Checker *k)
{
    uint32_t mark = k->scope_marks.items[--k->scope_marks.len];
    while (k->lexical_loans.len && k->lexical_loans.items[k->lexical_loans.len - 1].depth == k->scope_ids.len)
        k->lexical_loans.len--;
    while (k->integer_facts.len && k->integer_facts.items[k->integer_facts.len - 1].depth == k->scope_ids.len)
        k->integer_facts.len--;
    k->scope_has_defer.len--;
    k->scope_ids.len--;
    while (k->entries.len > mark) {
        ScopeEntry *e = &k->entries.items[--k->entries.len];
        u32map_put(&k->c->arena, &k->names, e->name, e->prev);
    }
}

/* Gives each untyped constant that a local's type is or holds its
 * default type at once (2.7, 8.2): `i64`, or `f64` for a floating-point
 * one. No later use of the local reaches back to the constant. */
static void default_vars(Checker *k, TypeId t, int depth)
{
    t = find_type(k, t);
    if (!t || depth > 64)
        return;
    Compiler *c = k->c;
    switch (type_kind(c, t)) {
    case TY_VAR: {
        uint8_t cls = k->vars.items[type_get(c, t)->a].cls;
        if (cls != VC_ANY)
            unify(k, t, cls == VC_FLOAT ? TY_F64 : TY_I64);
        break;
    }
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t i = 0; i < n; i++)
            default_vars(k, type_list(c, t)[i], depth + 1);
        break;
    }
    case TY_ARRAY: case TY_OPTIONAL: case TY_RANGE:
        default_vars(k, type_elem(c, t), depth + 1);
        break;
    case TY_ERRUNION:
        default_vars(k, type_elem(c, t), depth + 1);
        default_vars(k, type_err(c, t), depth + 1);
        break;
    default:
        break;
    }
}

/* Whether expression e names a constant parameter of the generic in
 * scope inside a computation, rather than standing alone (8.2). */
static bool names_const_param(Checker *k, NodeId e, int depth)
{
    const Node *n = ast_node(k->ast, e);
    uint32_t ti, l;
    if (depth > 64)
        return false;
    switch (n->kind) {
    case N_NAME:
        return !(n->flags & NF_OUTER) && !lookup_local(k, n->a, &l) && checker_tparam(k, n->a, &ti)
               && decl_get(k->c, k->generic)->tparams[ti].const_type;
    case N_PAREN: case N_UNARY: case N_CAST:
        return names_const_param(k, n->a, depth + 1);
    case N_BINARY:
        return names_const_param(k, n->a, depth + 1) || names_const_param(k, n->b, depth + 1);
    default:
        return false;
    }
}

static bool computes_with_const_param(Checker *k, NodeId e)
{
    while (ast_node(k->ast, e)->kind == N_PAREN)
        e = ast_node(k->ast, e)->a;
    return ast_node(k->ast, e)->kind != N_NAME && names_const_param(k, e, 0);
}

uint32_t add_local(Checker *k, Sym name, TypeId type, NodeId node, uint8_t kind, bool mutable_)
{
    default_vars(k, type, 0);
    LocalInfo l = { 0 };
    l.name = name;
    l.type = type;
    l.node = node;
    l.kind = kind;
    l.mutable_ = mutable_;
    uint32_t id = k->body->locals.len;
    vec_push(&k->c->arena, &k->body->locals, l);
    vec_push(&k->c->arena, &k->local_uses, 0);
    vec_push(&k->c->arena, &k->local_init, 0);
    vec_push(&k->c->arena, &k->local_loops, k->loops.len);
    vec_push(&k->c->arena, &k->local_lits, k->lits.len);
    return id;
}

void declare(Checker *k, Sym name, uint32_t local, NodeId at)
{
    if (!name || is_underscore(k, name))
        return;
    uint32_t scope = k->scope_ids.items[k->scope_ids.len - 1];
    uint32_t prev = 0;
    if (u32map_get(&k->names, name, &prev) && prev) {
        if (k->entries.items[prev - 1].scope == scope)
            kerr(k, at, "duplicate-local", "`%s` is already declared in this block", sym(k, name));
    }
    if (file_imports_name(k->c, k->file, name))
        kerr(k, at, "shadows-import", "`%s` is the name of an import", sym(k, name));
    if (is_builtin_name(k->c, name))
        kerr(k, at, "duplicate-declaration", "nothing can be declared with the name `builtin` (4.1)");
    vec_push(&k->c->arena, &k->entries, ((ScopeEntry){ name, local, prev, scope }));
    u32map_put(&k->c->arena, &k->names, name, k->entries.len);
}

bool lookup_local(Checker *k, Sym name, uint32_t *local)
{
    uint32_t v;
    if (!k->body || !u32map_get(&k->names, name, &v) || !v)
        return false;
    *local = k->entries.items[v - 1].local;
    return true;
}

/* ---- Bindings ------------------------------------------------------------------------ */

static void bind_pattern(Checker *k, NodeId b, TypeId t, bool mutable_, int depth)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, b);
    if (n->kind == N_BIND_NAME) {
        if (is_underscore(k, n->a))
            return;
        uint32_t l = add_local(k, n->a, t, b, LK_VALUE, mutable_);
        k->t->res[b] = (Res){ RES_LOCAL, l, 0 };
        set_type(k, b, t);
        declare(k, n->a, l, b);
        return;
    }
    /* BIND_TUPLE */
    uint32_t ne = ast_list_len(k->ast, n->a);
    TypeId f = find_type(k, t);
    bool ok = f == TY_ERROR || (type_kind(c, f) == TY_TUPLE && type_list_len(c, f) == ne);
    if (!ok)
        kerr(k, b, "tuple-pattern-arity", "a pattern of %u names cannot destructure `%s`", ne, tname(k, t));
    set_type(k, b, ok ? t : TY_ERROR);
    if (depth > 100) {
        kerr(k, b, "nesting-too-deep", "the pattern is nested too deeply");
        return;
    }
    for (uint32_t i = 0; i < ne; i++) {
        TypeId et = ok && f != TY_ERROR ? type_list(c, f)[i] : TY_ERROR;
        bind_pattern(k, ast_list(k->ast, n->a)[i], et, mutable_, depth + 1);
    }
}

/* A local is never of a parameter-only type (3.6), also one taken from
 * its initializer. Reported at the written type, or at the initializer
 * whose type it would be. */
static void local_po_check(Checker *k, TypeId t, NodeId at)
{
    Compiler *c = k->c;
    if (t == TY_ERROR || !type_po_bad(c, t, false))
        return;
    t = zonk_for_message(k, t);
    po_report(c, k->ast, at, type_mentions_var(c, t) ? 0 : t, "the type of a local");
}

/* Whether e names a function (or a method as a value). */
static bool named_fn_value(Checker *k, NodeId e)
{
    while (ast_node(k->ast, e)->kind == N_PAREN)
        e = ast_node(k->ast, e)->a;
    Res r = k->t->res[e];
    return (r.kind == RES_DECL && decl_get(k->c, r.id)->kind == DK_FN) || r.kind == RES_METHOD;
}

/* A lexical reference bypasses the ordinary value binding rules. */
static bool lexical_binding(Checker *k, const Node *n, int kind)
{
    const Node *binding = ast_node(k->ast, n->a);
    return n->op == kind && !n->b && !n->flags && binding->kind == N_BIND_NAME
           && !is_underscore(k, binding->a);
}

/* These contexts can already hold aliases beyond the lexical name check. */
static const char *lexical_context(Checker *k, bool is_mut)
{
    if (is_mut && k->collection_loops)
        return "a collection loop";
    if (is_mut) {
        for (uint32_t i = 0; i < k->mframes.len; i++) {
            if (!k->mframes.items[i].scoped_if_let)
                return "a pattern arm";
        }
    }
    if (is_mut && k->lits.len)
        return "a function literal or block argument";
    if (k->task_frames.len)
        return "a task scope";
    if (k->defer_depth)
        return "a deferred statement";
    if (k->scope_has_defer.items[k->scope_has_defer.len - 1])
        return "a block with a deferred statement";
    return NULL;
}

/* Walks projection nodes (fields, tuple indices, element indexing, `!`, `*`, and
 * std's `builtin.buf_slice`/`buf_slice_mut`) down to the owning base node. */
static NodeId unwrap_borrow_base(Checker *k, NodeId e, bool *reborrow)
{
    for (int guard = 0; guard < 128; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (n->kind == N_PAREN || n->kind == N_MEMBER || n->kind == N_TUPLE_INDEX
            || n->kind == N_INDEX || n->kind == N_UNWRAP) {
            e = n->a;
            continue;
        }
        if (n->kind == N_UNARY && n->op == UOP_DEREF) {
            if (reborrow)
                *reborrow = true;
            e = n->a;
            continue;
        }
        if (n->kind == N_CALL && ast_list_len(k->ast, n->b) >= 1) {
            const Node *cn = ast_node(k->ast, n->a);
            if (cn->kind == N_MEMBER) {
                const char *mn = sym(k, cn->b);
                if (strcmp(mn, "buf_slice") == 0 || strcmp(mn, "buf_slice_mut") == 0) {
                    e = ast_list(k->ast, n->b)[0];
                    continue;
                }
            }
        }
        break;
    }
    return e;
}

TypeId check_lexical_loan(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *init = ast_node(k->ast, e);
    if (init->kind != N_UNARY || (init->op != UOP_LEXICAL_MUT && init->op != UOP_LEXICAL_REF)) {
        kerr(k, e, "lexical-reference-use", "expected an explicit `&` or `&mut` borrow");
        return TY_ERROR;
    }
    bool is_mut = init->op == UOP_LEXICAL_MUT;
    const char *context = lexical_context(k, is_mut);
    if (context) {
        kerr(k, e, "lexical-reference-use", "cannot start a lexical borrow inside %s", context);
        return TY_ERROR;
    }
    const Node *operand = ast_node(k->ast, init->a);
    bool reborrow = operand->kind == N_UNARY && operand->op == UOP_DEREF;
    NodeId root_node = reborrow ? operand->a : init->a;
    while (ast_node(k->ast, root_node)->kind == N_PAREN)
        root_node = ast_node(k->ast, root_node)->a;
    NodeId base_node = root_node;
    bool slice_borrow = false;
    {
        const Node *rn = ast_node(k->ast, root_node);
        if (!reborrow && rn->kind == N_INDEX && ast_list_len(k->ast, rn->b) == 1
            && ast_node(k->ast, ast_list(k->ast, rn->b)[0])->kind == N_RANGE) {
            slice_borrow = true;
            base_node = rn->a;
        }
    }
    base_node = unwrap_borrow_base(k, base_node, &reborrow);
    const Node *name = ast_node(k->ast, base_node);
    uint32_t id;
    bool self = name->kind == N_SELF_VALUE && k->self_local;
    if (self)
        id = k->self_local - 1;
    else if (name->kind != N_NAME || name->flags || !lookup_local(k, name->a, &id)) {
        kerr(k, e, "lexical-reference-use", "expected a named local, parameter, or reference reborrow");
        return TY_ERROR;
    }
    LocalInfo owner = k->body->locals.items[id];
    if (reborrow) {
        bool ref_ok = owner.lexical_ref || type_is_scoped(c, owner.type);
        if (!ref_ok) {
            kerr(k, e, "lexical-reference-use", "a reborrow requires a scoped reference");
            return TY_ERROR;
        }
    } else if (is_mut) {
        bool mutable_parameter = owner.kind == LK_MUT_PARAM && owner.is_param
                                 && !type_po_bad(c, owner.type, false)
                                 && !type_is_scoped(c, owner.type);
        bool mutable_slice_param = slice_borrow && type_kind(c, owner.type) == TY_SLICE
                                   && (type_get(c, owner.type)->flags & TYF_MUT);
        bool mutable_owner = owner.mutable_ && owner.kind == LK_VALUE && !owner.is_param
                             && !owner.of_borrowed && !owner.loop_lent;
        if (!mutable_owner && !mutable_parameter && !mutable_slice_param) {
            kerr(k, e, "lexical-reference-use",
                 "a `&mut` referent must be a mutable owning local or a storable `mut` parameter");
            return TY_ERROR;
        }
    }
    bool saved_mut = k->in_mut_arg;
    k->in_mut_arg = is_mut;
    TypeId t = find_type(k, check_expr(k, init->a, TY_NONE));
    note_value_use(k, init->a, MU_BORROW);
    k->in_mut_arg = saved_mut;
    if (t == TY_ERROR)
        return TY_ERROR;
    if (reborrow && is_mut) {
        TypeId rt = find_type(k, k->t->type[operand->a]);
        if (type_kind(c, rt) == TY_BORROW && !(type_get(c, rt)->flags & TYF_MUT)) {
            kerr(k, e, "lexical-reference-use", "cannot take a `&mut` reborrow through a read-only `&` reference");
            return TY_ERROR;
        }
    }
    Sym loan_field = 0;
    {
        NodeId cur = init->a;
        while (cur) {
            const Node *cn = ast_node(k->ast, cur);
            if (cn->kind == N_PAREN) { cur = cn->a; continue; }
            if (cn->kind == N_MEMBER) {
                loan_field = cn->b;
                cur = cn->a;
                continue;
            }
            if (cn->kind == N_INDEX || cn->kind == N_TUPLE_INDEX || (cn->kind == N_UNARY && cn->op == UOP_DEREF)) {
                loan_field = 0;
                cur = cn->a;
                continue;
            }
            break;
        }
    }
    vec_push(&c->arena, &k->lexical_loans, ((LexicalLoan){ .local = id, .depth = k->scope_ids.len, .is_mut = is_mut, .field = loan_field }));
    if (slice_borrow && type_kind(c, t) == TY_SLICE) {
        TypeId st = is_mut ? type_slice(c, type_elem(c, t), true) : t;
        k->t->type[init->a] = st;
        return set_type(k, e, st);
    }
    return set_type(k, e, type_borrow(c, t, is_mut));
}

static void bind_lexical_handle(Checker *k, NodeId name, TypeId t)
{
    bind_pattern(k, name, t, false, 0);
    Res r = k->t->res[name];
    if (r.kind == RES_LOCAL && t != TY_ERROR)
        k->body->locals.items[r.id].lexical_ref = true;
}

static bool type_contains_tile_rec(Compiler *c, TypeId t, int depth)
{
    if (!t || t == TY_ERROR || depth > 64)
        return false;
    t = type_underlying(c, t);
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_TILE:
        return true;
    case TY_ARRAY: case TY_OPTIONAL:
        return type_contains_tile_rec(c, ty->a, depth + 1);
    case TY_ERRUNION:
        return type_contains_tile_rec(c, ty->a, depth + 1)
            || type_contains_tile_rec(c, (TypeId)ty->n, depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (type_contains_tile_rec(c, type_list(c, t)[i], depth + 1))
                return true;
        return false;
    case TY_STRUCT: case TY_UNION: {
        const Decl *d = decl_get(c, ty->a);
        if (d->recursive)
            return false;
        for (uint32_t i = 0; i < d->count; i++)
            if (type_contains_tile_rec(c, decl_field(c, ty->a, i)->type, depth + 1))
                return true;
        return false;
    }
    case TY_ENUM: {
        const Decl *d = decl_get(c, ty->a);
        if (d->recursive)
            return false;
        for (uint32_t i = 0; i < d->count; i++) {
            const Variant *v = decl_variant(c, ty->a, i);
            for (uint32_t j = 0; j < v->field_count; j++)
                if (type_contains_tile_rec(c, c->prog->fields.items[v->first_field + j].type, depth + 1))
                    return true;
        }
        return false;
    }
    case TY_PAYLOAD: {
        const Decl *d = decl_get(c, ty->a);
        if (d->recursive)
            return false;
        const Variant *v = decl_variant(c, ty->a, (uint32_t)ty->n);
        for (uint32_t j = 0; j < v->field_count; j++)
            if (type_contains_tile_rec(c, c->prog->fields.items[v->first_field + j].type, depth + 1))
                return true;
        return false;
    }
    default:
        return false;
    }
}

static void check_binding(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    const Node *init = n->c ? ast_node(k->ast, n->c) : NULL;
    if (init && init->kind == N_UNARY && (init->op == UOP_LEXICAL_MUT || init->op == UOP_LEXICAL_REF)) {
        if (!lexical_binding(k, n, BK_LET)) {
            kerr(k, n->c, "lexical-reference-use", "an explicit borrow must initialize an unannotated local `let` name");
            return;
        }
        TypeId t = check_lexical_loan(k, n->c);
        if (t != TY_ERROR)
            bind_lexical_handle(k, n->a, t);
        return;
    }
    TypeId declared = n->b ? resolve_local_type(k, n->b) : TY_NONE;
    if (n->flags & (NF_ONCE | NF_TASK_LOCAL)) {
        not_implemented(c, k->ast, s, "this kind of binding");
        return;
    }
    if (n->flags & NF_WORKGROUP) {
        if (!k->fn || !decl_is_kernel(c, k->fn))
            kerr(k, s, "kernel-only-operation", "`@workgroup var` is allowed only inside a `kernel fn`");
        if (ast_node(k->ast, n->a)->kind != N_BIND_NAME)
            kerr(k, n->a, "type-mismatch", "`@workgroup var` binds one name");
        if (n->c)
            kerr(k, n->c, "type-mismatch", "`@workgroup var` cannot have an initializer");
        if (!declared)
            kerr(k, s, "missing-initializer", "`@workgroup var` requires an explicit type");
        else if (find_type(k, declared) != TY_ERROR
                 && !satisfies(c, vis_file(k), find_type(k, declared), type_iface(c, 0, PI_PLAIN, NULL, 0)))
            kerr(k, n->b, "non-kernel-type", "`@workgroup var` requires a `Plain` type");
        else if (find_type(k, declared) != TY_ERROR && type_contains_tile_rec(c, find_type(k, declared), 0))
            kerr(k, n->b, "non-kernel-type", "`@workgroup var` cannot hold a subgroup-owned `tile` type");
    }
    if (n->op == BK_CONST) {
        const Node *bn = ast_node(k->ast, n->a);
        TypeKind dk = declared ? type_kind(c, find_type(k, declared)) : TY_ERROR;
        /* A `const` of a parameter-only type is this error and no other
         * (3.6). */
        if (declared && type_po_bad(c, find_type(k, declared), false)
            && po_report(c, k->ast, n->b, zonk(k, declared, 0), "the type of a `const`"))
            return;
        if (dk == TY_ERRUNION) {
            /* A constant is never an error union (4.1). */
            kerr(k, n->a, "const-error-union", "a `const` cannot have the error union type `%s`",
                 tname(k, declared));
            if (n->c)
                check_expect(k, n->c, declared);
            return;
        }
        uint32_t mark = k->consts.len, errs = c->error_count;
        TypeId t = TY_ERROR;
        if (n->c) {
            if (declared)
                t = check_expect(k, n->c, declared);
            else
                t = check_expr(k, n->c, TY_NONE);
        }
        uint16_t f = n->c ? k->t->flags[n->c] : 0;
        if (n->c && !(f & NFL_CONST) && errs == c->error_count)
            kerr(k, n->c, "non-constant-initializer", "a `const` needs a constant expression");
        else if (n->c && (f & NFL_CONST) && computes_with_const_param(k, n->c)) {
            /* A constant parameter is a constant expression standing
             * alone; a computation with it is run-time (8.2). */
            if (!k->subst)
                kerr(k, n->c, "non-constant-initializer", "a `const` needs a constant expression, and an "
                     "expression that computes with a constant parameter is evaluated at run time (8.2)");
            k->t->flags[n->c] &= (uint16_t)~NFL_CONST;
            f = k->t->flags[n->c];
        }
        TypeId lt;
        if (!(f & NFL_CONST)) {
            if (n->c)
                k->t->flags[n->c] |= NFL_CONST | NFL_BAD;
            lt = declared ? declared : TY_ERROR;
        } else if (!declared && (f & NFL_UNTYPED) && !(f & NFL_BAD)) {
            consume(k, n->c);
            lt = k->t->exact[n->c].is_float ? TY_UNTYPED_FLOAT : TY_UNTYPED_INT;
        } else {
            eval_consts_from(k, mark);
            require_const_value(k, n->c, errs);
            lt = declared ? declared : zonk(k, t, 0);
        }
        if (bn->kind != N_BIND_NAME) {
            kerr(k, n->a, "type-mismatch", "a `const` binds one name");
            return;
        }
        if (is_underscore(k, bn->a))
            return;
        uint32_t l = add_local(k, bn->a, lt, n->a, LK_CONST, false);
        k->local_init.items[l] = n->c;
        k->t->res[n->a] = (Res){ RES_LOCAL, l, 0 };
        declare(k, bn->a, l, n->a);
        return;
    }
    TypeId t = declared;
    bool writer_init = false;
    if (!n->c && declared != TY_NONE && declared != TY_ERROR && type_is_scoped(c, find_type(k, declared))) {
        kerr(k, s, "lexical-reference-use", "a scoped binding must be initialized at declaration");
    }
    if (n->c) {
        NodeId saved = k->lexical_init;
        bool direct = !lexical_context(k, true);
        k->lexical_init = direct ? n->c : 0;
        if (declared) {
            t = check_expect(k, n->c, declared);
            if (t == TY_ERROR)
                t = declared;
        } else {
            t = check_expr(k, n->c, TY_NONE);
        }
        k->lexical_init = saved;
        TypeId ft = find_type(k, t);
        if (ft != TY_ERROR && type_is_scoped_param(c, ft)) {
            kerr(k, n->a, "lexical-reference-use", "a `scoped` type parameter cannot be stored in a local binding");
        }
        if (ft != TY_ERROR && type_kind(c, ft) == TY_BORROW) {
            bind_lexical_handle(k, n->a, ft);
            return;
        }
        writer_init = ft != TY_ERROR && type_is_scoped(c, ft);
        if (!declared) {
            TypeId f = ft;
            if (f == TY_NEVER) {
                /* `let x = panic(..)`: the binding is never reached, and
                 * its type is `never` (3.2). */
                t = TY_NEVER;
            } else if (f != TY_ERROR && type_kind(c, f) == TY_FN && named_fn_value(k, n->c)) {
                /* A named function with no expected type is a `shared fn`
                 * (3.7). */
                TypeId sf = type_shared(c, f);
                if (coerce_to(k, n->c, f, sf))
                    t = sf;
            } else if (type_depth(c, zonk(k, f, 0)) > TYPE_MAX_DEPTH) {
                kerr(k, s, "type-too-deep", "the type of this binding is deeper than %d (3.10)",
                     TYPE_MAX_DEPTH);
                t = TY_ERROR;
            } else if (type_parts(c, zonk(k, f, 0)) > TYPE_MAX_PARTS) {
                kerr(k, s, "type-too-complex", "the type of this binding is larger than 4,096 parts (3.10)");
                t = TY_ERROR;
            }
        }
    } else if (!declared) {
        kerr(k, s, "missing-initializer", "a variable needs a type or an initializer");
        t = TY_ERROR;
    }
    if (n->c)
        note_move(k, n->c, false);
    if (t && t != TY_ERROR && !writer_init)
        local_po_check(k, find_type(k, t), declared ? n->b : n->c);
    bind_pattern(k, n->a, t, n->op == BK_VAR, 0);
    Res r = k->t->res[n->a];
    if (ast_node(k->ast, n->a)->kind == N_BIND_NAME && r.kind == RES_LOCAL
        && r.id < k->body->locals.len) {
        if (declared)
            k->body->locals.items[r.id].type_node = n->b;
        if (n->flags & NF_WORKGROUP)
            k->body->locals.items[r.id].is_workgroup = true;
    }
}

/* ---- Assignment ------------------------------------------------------------------------ */

static const BinaryOp assign_binop[] = {
    [AOP_ADD] = BOP_ADD, [AOP_SUB] = BOP_SUB, [AOP_MUL] = BOP_MUL, [AOP_DIV] = BOP_DIV,
    [AOP_REM] = BOP_REM, [AOP_ADD_WRAP] = BOP_ADD_WRAP, [AOP_SUB_WRAP] = BOP_SUB_WRAP,
    [AOP_MUL_WRAP] = BOP_MUL_WRAP, [AOP_BIT_AND] = BOP_BIT_AND, [AOP_BIT_OR] = BOP_BIT_OR,
    [AOP_BIT_XOR] = BOP_BIT_XOR, [AOP_SHL] = BOP_SHL, [AOP_SHR] = BOP_SHR,
};

/* Marks the places that an assignment to e writes: e itself and the bases of
 * its field, tuple and index projections (not the index expressions). Only a
 * plain `=` sets NFL_PLAIN_WRITE: writing a union field is safe, while reading
 * one — including by a compound assignment — requires `unsafe` (3.9, 13.1). */
static void mark_write_spine(Checker *k, NodeId e, bool plain)
{
    uint16_t f = NFL_WRITE | (plain ? NFL_PLAIN_WRITE : 0);
    for (int guard = 0; guard < 100000 && e; guard++) {
        const Node *n = ast_node(k->ast, e);
        k->t->flags[e] |= f;
        if (n->kind == N_PAREN || n->kind == N_MEMBER || n->kind == N_TUPLE_INDEX || n->kind == N_INDEX)
            e = n->a;
        else
            return;
    }
}

static void check_assign(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    const Node *tn = ast_node(k->ast, n->a);
    if (n->op == AOP_ASSIGN && tn->kind == N_NAME && is_underscore(k, tn->a)) {
        uint32_t l;
        if (!lookup_local(k, tn->a, &l)) {
            /* A `void` value may be discarded too (3.2). */
            check_expr(k, n->b, TY_NONE);
            note_value_use(k, n->b, MU_BORROW);
            return;
        }
    }
    if (chain_target(k, n->a, s)) {
        check_expr(k, n->b, TY_NONE);
        return;
    }
    mark_write_spine(k, n->a, n->op == AOP_ASSIGN);
    TypeId tt = check_expr(k, n->a, TY_NONE);
    note_value_use(k, n->a, MU_BORROW);      /* the target is written, not moved */
    if (n->op != AOP_ASSIGN)
        note_value_use(k, n->b, MU_BORROW);
    /* A reference-typed target is assigned the reference; `*r = x`
     * writes its target (6.2, 7.3). */
    TypeId f = find_type(k, tt);
    if (f != TY_ERROR && type_is_scoped(c, f)) {
        kerr(k, s, "lexical-reference-use", "a scoped value or reference field cannot be reassigned");
        check_expr(k, n->b, TY_NONE);
        return;
    }
    if (n->op == AOP_ASSIGN) {
        check_expect(k, n->b, f == TY_ERROR ? TY_NONE : tt);
        note_move(k, n->b, false);
    } else {
        BinaryOp op = assign_binop[n->op];
        bool shift = op == BOP_SHL || op == BOP_SHR;
        TypeId vt = check_expr(k, n->b, shift ? TY_NONE : tt);
        TypeId vf = find_type(k, vt);
        if (vf == TY_NEVER) {
            /* An operand is not a place where a `never` value is valid
             * (3.2), as for the binary operator. */
            kerr(k, n->b, "invalid-operand-type", "an expression that never completes cannot be an operand");
            return;
        }
        if (f != TY_ERROR && vf != TY_ERROR && (is_simd_operand(k, f) || is_simd_operand(k, vf))) {
            /* Lane-wise, as the binary operator; the result keeps the
             * target's type. */
            TypeId r = simd_binary(k, s, op, n->a, n->b, tt, vt);
            if (r != TY_ERROR && find_type(k, r) != f)
                kerr(k, s, "operand-type-mismatch", "`%s` and `%s` give `%s`, not `%s`", tname(k, tt),
                     tname(k, vt), tname(k, r), tname(k, tt));
        } else if (f != TY_ERROR && vf != TY_ERROR) {
            TypeId u = type_kind(c, f) == TY_VAR ? f : type_op_underlying(c, f);
            bool int_only = op >= BOP_BIT_OR && op <= BOP_SHR ? true
                          : op == BOP_ADD_WRAP || op == BOP_SUB_WRAP || op == BOP_MUL_WRAP;
            bool ok = type_kind(c, u) == TY_VAR || (int_only ? type_is_integer(u) : type_is_numeric(u))
                      || (op == BOP_ADD && u == TY_STR && u == f)
                      || (type_kind(c, u) == TY_PARAM && param_supports(k, op, u));
            if (!ok) {
                kerr(k, s, "invalid-operand-type", "this operator is not defined for `%s`%s", tname(k, f),
                     deref_hint(k, f));
                return;
            } else if (shift) {
                TypeId vu = type_kind(c, vf) == TY_VAR ? vf : type_op_underlying(c, vf);
                if (var_class(k, vf) == VC_FLOAT
                    || (type_kind(c, vu) != TY_VAR && !type_is_integer(vu)
                        && !(type_kind(c, vu) == TY_PARAM && param_provides_pred(k, vu, PI_INTEGER))))
                    kerr(k, n->b, "invalid-operand-type", "a shift amount must be an integer");
            } else if (type_kind(c, vf) != TY_VAR && !param_supports(k, op, vf)) {
                /* Applicability of either operand precedes a type mismatch,
                 * just as for the corresponding binary expression. */
                kerr(k, n->b, "invalid-operand-type", "this operator is not defined for `%s`%s",
                     tname(k, vf), deref_hint(k, vf));
            } else if (!coerce_to(k, n->b, vt, tt)) {
                if (var_class(k, vf) == VC_FLOAT)
                    kerr(k, n->b, "float-constant-to-integer", "a floating-point constant cannot have type `%s`",
                         tname(k, tt));
                else
                    kerr(k, s, "operand-type-mismatch", "`%s` and `%s` differ", tname(k, tt), tname(k, vt));
            }
            if (ok && type_kind(c, find_type(k, tt)) == TY_VAR && int_only)
                vec_push(&c->arena, &k->deferred, ((Deferred){ DF_INTEGER, s, n->a }));
        }
    }
    if (f == TY_ERROR)
        return;
    PlaceStatus ps = place_status(k, n->a, NULL);
    index_assigned(k, n->a);
    if (ps == PS_IMMUTABLE || ps == PS_NOT_PLACE)
        kerr(k, s, immutable_slug(k, n->a, "assign-to-immutable"), "cannot assign to an immutable value");
    else if (ps == PS_CALL_RESULT)
        kerr(k, s, "assign-to-call-result", "cannot assign to a part of a call result");
    else
        pure_capture_write(k, n->a, s);
}

/* ---- Loops ------------------------------------------------------------------------------- */

static void push_loop(Checker *k, NodeId node)
{
    LoopRecord lr = ast_loop_record(k->ast, node);
    /* Every label names one loop: no enclosing loop of the function has
     * it (6.5). A function literal starts with no loops. */
    if (lr.label)
        for (uint32_t i = k->loops.len; i-- > 0;)
            if (k->loops.items[i].label == lr.label) {
                kerr(k, node, "duplicate-label", "an enclosing loop is already labeled `%s`", sym(k, lr.label));
                break;
            }
    vec_push(&k->c->arena, &k->loops, ((LoopCtx){ lr.label, node }));
}

static void bind_for_tuple(Checker *k, NodeId b, TypeId t, int seq, bool view, int depth);

uint32_t check_block_body(Checker *k, NodeId owner, NodeId body, TypeId bt, const uint32_t *pnodes, uint32_t np,
                          bool is_for)
{
    Compiler *c = k->c;
    if (!k->body)
        return UINT32_MAX;
    bool ok = bt && bt != TY_ERROR && type_fn_param_count(c, bt) == np;
    /* As many parameters as the block type has (5.15). */
    if (!is_for && bt && bt != TY_ERROR && !ok)
        kerr(k, owner, "type-mismatch", "this block has %u parameter%s, but `%s` is expected", np,
             np == 1 ? "" : "s", tname(k, bt));
    /* Each parameter is written with the mode the block type gives the
     * one in its position, a read one of a type that grants mutable
     * access with `mut` as its argument would be; with another count,
     * those that both have, paired from the first (5.15). */
    uint32_t nb = !is_for && bt && bt != TY_ERROR ? type_fn_param_count(c, bt) : 0;
    for (uint32_t i = 0; i < np && i < nb; i++) {
        const Node *p = ast_node(k->ast, pnodes[i]);
        ParamMode m = type_fn_param_mode(c, bt, i);
        TypeId t = find_type(k, type_fn_param(c, bt, i));
        if (t == TY_ERROR)
            continue;
        uint32_t want = m == PM_MOVE ? NF_MOVE : m == PM_MUT || type_grants_mut(c, t) ? NF_MUT : 0;
        uint32_t got = p->flags & (NF_MUT | NF_MOVE);
        if (got != want)
            kerr(k, pnodes[i], "block-parameter-mode", "this block parameter is written %s, but `%s` gives it %s",
                 got == NF_MOVE ? "`move`" : got ? "`mut`" : "without a mode", tname(k, bt),
                 want == NF_MOVE ? "`move`" : want ? "`mut`" : "none");
    }
    ClosureInfo ci = { .lit = owner, .first_local = k->body->locals.len, .nparams = np, .block = true };
    uint32_t index = k->body->closures.len;
    vec_push(&c->arena, &k->body->closures, ci);
    vec_push(&c->arena, &k->lits, index);
    /* The operand of an enclosing `try` does not reach into a block
     * (9.3); its jumps and `return` act in the enclosing function. */
    TrySave ts = try_suspend(k);
    uint32_t saved_header = k->header_loops;
    k->header_loops = 0;
    scope_open(k);
    for (uint32_t i = 0; i < np; i++) {
        NodeId pn = pnodes[i];
        const Node *p = ast_node(k->ast, pn);
        bool has_param = ok || i < nb;
        TypeId t = has_param ? type_fn_param(c, bt, i) : TY_ERROR;
        ParamMode m = has_param ? type_fn_param_mode(c, bt, i) : PM_BORROW;
        Sym name;
        bool mut;
        if (is_for) {
            /* A tuple binding takes its parameter apart (6.5): the
             * parameter is a hidden local, its names bound below. */
            name = p->kind == N_FOR_VAR ? p->a : 0;
            mut = (p->flags & NF_MUT) != 0;
            if (mut && ok && m != PM_MUT && m != PM_MOVE)
                kerr(k, pn, "not-iterable", "this loop's `%s` is written `mut`, but the block parameter is not",
                     sym(k, name));
        } else {
            name = p->a ? p->a : ast_node(k->ast, p->b)->a;
            mut = m != PM_BORROW;
        }
        uint8_t kind = m == PM_MUT ? LK_MUT_PARAM : LK_VALUE;
        uint32_t l = add_local(k, name, t, pn, kind, mut && t != TY_ERROR);
        /* A block parameter not declared `move` is the callee's place:
         * nothing moves out of it, a plain one included (5.14). */
        if (m == PM_BORROW)
            k->body->locals.items[l].of_borrowed = true;
        if (is_for && p->kind != N_FOR_VAR)
            continue;
        k->t->res[pn] = (Res){ RES_LOCAL, l, 0 };
        if (is_for)
            set_type(k, pn, t);
        declare(k, name, l, pn);
    }
    for (uint32_t i = 0; is_for && i < np; i++)
        if (ast_node(k->ast, pnodes[i])->kind != N_FOR_VAR)
            bind_for_tuple(k, pnodes[i], ok ? type_fn_param(c, bt, i) : TY_ERROR, 0, false, 0);
    if (is_for)
        push_loop(k, owner);
    else
        vec_push(&c->arena, &k->loops, ((LoopCtx){ 0, owner }));
    check_block(k, body, true);
    k->loops.len--;
    scope_close(k);
    k->header_loops = saved_header;
    try_resume(k, ts);
    k->lits.len--;
    return index;
}

/* Whether a bound of a range may be an integer: reports a bound of type
 * `never` or of a type that is not an integer, and is false then and for
 * a bound already in error. */
static bool range_bound_ok(Checker *k, NodeId x, TypeId t)
{
    Compiler *c = k->c;
    TypeId f = find_type(k, t);
    if (f == TY_ERROR)
        return false;
    if (f == TY_NEVER) {
        kerr(k, x, "invalid-operand-type", "an expression that never completes cannot be a bound of a range");
        return false;
    }
    if (type_is_integer(f) || (type_kind(c, f) == TY_VAR && var_class(k, f) != VC_FLOAT))
        return true;
    kerr(k, x, "type-mismatch", "a range holds integers, found `%s`", tname(k, t));
    return false;
}

/* Checks a range iterable: RANGE, PAREN of one, `.rev()` and `.step(n)`
 * calls on one. Returns the element type, or 0 if `e` is not of that
 * form. */
TypeId check_range_iter(Checker *k, NodeId e, int depth, TypeId expected_element)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (depth > 200) {
        kerr(k, e, "nesting-too-deep", "the expression is nested too deeply");
        return TY_ERROR;
    }
    switch (n->kind) {
    case N_RANGE: {
        TypeId v = new_var(k, VC_INT);
        if (!n->a || !n->b) {
            kerr(k, e, "type-mismatch", "a range needs both bounds");
            return TY_ERROR;
        }
        /* Each bound that is not an integer is an error at that bound
         * (`never` is not a valid operand, 3.2); only two integer bounds
         * of different types are `operand-type-mismatch` (5.13). */
        TypeId a = check_expr(k, n->a, v);
        bool ok_a = range_bound_ok(k, n->a, a) && unify(k, a, v);
        TypeId b = check_expr(k, n->b, ok_a ? v : TY_NONE);
        bool ok_b = range_bound_ok(k, n->b, b);
        if (!ok_a || !ok_b)
            return TY_ERROR;
        if (!unify(k, b, v)) {
            kerr(k, n->b, "operand-type-mismatch", "the bounds of a range have types `%s` and `%s`",
                 tname(k, a), tname(k, b));
            return TY_ERROR;
        }
        TypeId t = find_type(k, v);
        if (type_kind(c, t) != TY_VAR && !type_is_integer(t)) {
            kerr(k, e, "type-mismatch", "a range holds integers, found `%s`", tname(k, t));
            return TY_ERROR;
        }
        if (type_kind(c, t) == TY_VAR && var_class(k, t) == VC_FLOAT) {
            kerr(k, e, "type-mismatch", "a range holds integers");
            return TY_ERROR;
        }
        /* Two untyped bounds take a directly supplied Range[T]'s T;
         * otherwise they default at this expression, before later uses
         * or receiver methods (5.13, 8.2). A typed bound supplies its own
         * type even when the surrounding use expects another range. */
        if (expected_element
            && (k->t->flags[n->a] & (NFL_UNTYPED | NFL_BAD)) == NFL_UNTYPED
            && (k->t->flags[n->b] & (NFL_UNTYPED | NFL_BAD)) == NFL_UNTYPED) {
            if (!unify(k, v, expected_element)) {
                kerr(k, e, "type-mismatch", "the range bounds cannot take type `%s`",
                     tname(k, expected_element));
                return TY_ERROR;
            }
        }
        default_var_of(k, v, 0);
        if (type_kind(c, t) == TY_VAR)
            vec_push(&c->arena, &k->deferred, ((Deferred){ DF_INTEGER, e, n->a }));
        set_type(k, e, type_range(c, v));
        return v;
    }
    case N_PAREN: {
        if (!enter(k, e))
            return TY_ERROR;
        TypeId t = check_range_iter(k, n->a, depth + 1, expected_element);
        leave(k);
        if (t && t != TY_ERROR)
            set_type(k, e, type_range(c, t));
        return t;
    }
    case N_CALL: {
        const Node *cn = ast_node(k->ast, n->a);
        if (cn->kind != N_MEMBER)
            return 0;
        const char *m = sym(k, cn->b);
        bool rev = strcmp(m, "rev") == 0, step = strcmp(m, "step") == 0;
        if (!rev && !step)
            return 0;
        uint16_t bk = ast_node(k->ast, cn->a)->kind;
        if (bk != N_PAREN && bk != N_CALL)
            return 0;
        if (!enter(k, e))
            return TY_ERROR;
        TypeId t = check_range_iter(k, cn->a, depth + 1, TY_NONE);
        leave(k);
        if (!t)
            return 0;
        k->t->res[n->a] = (Res){ RES_BUILTIN_METHOD, rev ? BM_REV : BM_STEP, 0 };
        uint32_t na = ast_list_len(k->ast, n->b);
        if (na != (rev ? 0u : 1u)) {
            kerr(k, e, "type-mismatch", "`%s` takes %s", m, rev ? "no arguments" : "one argument");
            return TY_ERROR;
        }
        if (step)
            check_expect(k, ast_list(k->ast, n->b)[0], TY_I64);
        if (t != TY_ERROR)
            set_type(k, e, type_range(c, t));
        return t;
    }
    default:
        return 0;
    }
}

/* A tuple binding of `for` elements of type t (6.5): like a `let` tuple
 * binding (3.3), each name a read-only copy of its element. In a loop
 * over the elements of a sequence (seq 1 when they may be changed, 2 when
 * not), a name written `mut` is a mutable borrow of its part of the
 * element (LK_ELEM_REF), as `for (mut x in e)` binds the whole one. In a
 * consuming loop (for_owned) each name owns its part. */
static void bind_for_tuple(Checker *k, NodeId b, TypeId t, int seq, bool view, int depth)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, b);
    if (depth > 100) {
        kerr(k, b, "nesting-too-deep", "the pattern is nested too deeply");
        return;
    }
    /* No loop name is a reference: a part that is an `&T`, or an `&(A,
     * B)` destructured, is bound as a borrow of its target, of type T, as
     * are the parts within it (6.5). */
    TypeId rt = find_type(k, t);
    if (type_kind(c, rt) == TY_BORROW && !(type_get(c, rt)->flags & TYF_MUT)) {
        t = type_elem(c, rt);
        view = true;
    }
    set_type(k, b, t);
    if (n->kind == N_FOR_VAR) {
        uint8_t kind = view && !k->for_owned ? LK_ELEM_VIEW : LK_VALUE;
        bool mut = (n->flags & NF_MUT) && t != TY_ERROR;
        if (mut && !k->for_owned) {
            if (seq == 2) {
                kerr(k, b, "mut-of-immutable", "`mut` elements need a mutable sequence");
                mut = false;
            } else if (!seq) {
                not_implemented(c, k->ast, b, "`mut` inside a tuple binding of this `for`");
                return;
            } else {
                kind = LK_ELEM_REF;
            }
        }
        if (is_underscore(k, n->a))
            return;
        uint32_t l = add_local(k, n->a, t, b, kind, mut);
        /* Over a sequence a name is its part of the element (6.5). */
        k->body->locals.items[l].loop_lent = !k->for_owned && (seq || kind != LK_VALUE);
        k->t->res[b] = (Res){ RES_LOCAL, l, 0 };
        declare(k, n->a, l, b);
        return;
    }
    uint32_t ne = ast_list_len(k->ast, n->a);
    TypeId f = find_type(k, t);
    bool ok = f == TY_ERROR || (type_kind(c, f) == TY_TUPLE && type_list_len(c, f) == ne);
    if (!ok)
        kerr(k, b, "tuple-pattern-arity", "a pattern of %u names cannot destructure `%s`", ne, tname(k, t));
    for (uint32_t i = 0; i < ne; i++)
        bind_for_tuple(k, ast_list(k->ast, n->a)[i], ok && f != TY_ERROR ? type_list(c, f)[i] : TY_ERROR, seq,
                       view, depth + 1);
}

/* A method `name` of nominal type t taking np parameters, its receiver
 * included: its DeclId and signature, and for a method of a generic type,
 * the use of its instantiation recorded at node `res` (generic_finish). */
DeclId method_n(Checker *k, TypeId t, const char *name, uint32_t np, NodeId at, NodeId res, TypeId *sig);
static DeclId method_in(Checker *k, uint32_t file, TypeId t, const char *name, uint32_t np, NodeId at, NodeId res,
                        TypeId *sig);

DeclId method_n(Checker *k, TypeId t, const char *name, uint32_t np, NodeId at, NodeId res, TypeId *sig)
{
    return method_in(k, vis_file(k), t, name, np, at, res, sig);
}

/* method_n of a method as visible from file `file`. */
static DeclId method_in(Checker *k, uint32_t file, TypeId t, const char *name, uint32_t np, NodeId at, NodeId res,
                        TypeId *sig)
{
    Compiler *c = k->c;
    Sym nm = intern(&c->names, name, strlen(name));
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM && tk != TY_UNION && tk != TY_DISTINCT)
        return 0;
    DeclId md = find_method(c, file, t, nm, sig);
    if (!md)
        return 0;
    const Decl *mp = decl_get(c, md);
    if (mp->ntparams > mp->nprefix || !mp->count || !decl_param(c, md, 0)->is_self
        || type_fn_param_count(c, *sig) != np)
        return 0;
    if (res) {
        k->t->res[res] = (Res){ RES_METHOD, md, 0 };
        if (mp->nprefix) {
            TypeId *args = arena_alloc(&c->arena, (mp->nprefix + 1) * sizeof *args);
            if (!owner_args(k, t, mp->nprefix, args))
                return 0;
            use_generic(k, at, res, md, args);
        }
        purity_call(k, at, ast_node(file_ast(c, mp->file), mp->node)->flags & (NF_PURE | NF_HERMETIC));
    }
    return md;
}


static bool has_mut_name(Checker *k, NodeId b, int depth);
static bool has_ref_name(Checker *k, NodeId b, int depth);

static bool for_has_mut(Checker *k, const uint32_t *vars, uint32_t nv)
{
    for (uint32_t i = 0; i < nv; i++)
        if (has_mut_name(k, vars[i], 0))
            return true;
    return false;
}

static bool for_has_ref(Checker *k, const uint32_t *vars, uint32_t nv)
{
    for (uint32_t i = 0; i < nv; i++)
        if (has_ref_name(k, vars[i], 0))
            return true;
    return false;
}

/* Whether a `for` variable or tuple binding has a name written `mut`. */
static bool has_mut_name(Checker *k, NodeId b, int depth)
{
    const Node *n = ast_node(k->ast, b);
    if (n->kind == N_FOR_VAR)
        return (n->flags & NF_MUT) != 0;
    if (n->kind != N_FOR_TUPLE || depth > 100)
        return false;
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
        if (has_mut_name(k, ast_list(k->ast, n->a)[i], depth + 1))
            return true;
    return false;
}

static bool has_ref_name(Checker *k, NodeId b, int depth)
{
    const Node *n = ast_node(k->ast, b);
    if (n->kind == N_FOR_VAR)
        return (n->flags & NF_FOR_REF) != 0;
    if (n->kind != N_FOR_TUPLE || depth > 100)
        return false;
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
        if (has_ref_name(k, ast_list(k->ast, n->a)[i], depth + 1))
            return true;
    return false;
}

static uint64_t align_of(Compiler *c, TypeId t)
{
    uint64_t size, align;
    return type_layout(c, t, &size, &align) ? align : 1;
}

/* The alignment that the address of place expression e is known to have
 * (lower.c's place_align, on the expression): that of its type, unless a
 * field of a `@packed` struct on its path places it lower (at 1, or at
 * the field's `@align(n)`). What a reference, slice or `shared` refers to,
 * and any value that is not a place, is aligned. */
static uint64_t expr_place_align_with(Checker *k, NodeId e, bool packed_only)
{
    Compiler *c = k->c;
    uint64_t g = UINT64_MAX;
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (n->kind == N_PAREN) {
            e = n->a;
            continue;
        }
        TypeId t = find_type(k, k->t->type[e]);
        if (!t || t == TY_ERROR)
            return g;
        uint64_t step = packed_only ? UINT64_MAX : align_of(c, t);
        NodeId base = 0;
        if (n->kind == N_MEMBER && k->t->res[e].kind == RES_FIELD) {
            base = n->a;
            TypeId bt = find_type(k, k->t->type[base]);
            TypeId bu = bt ? type_underlying(c, bt) : 0;
            if (bu && type_kind(c, bu) == TY_STRUCT) {
                const Field *f = decl_field(c, type_decl(c, bu), k->t->res[e].id);
                if (decl_get(c, type_decl(c, bu))->attrs & DA_PACKED)
                    step = f->align ? f->align : 1;
                else if (f->align > step)
                    step = f->align;
            }
        } else if (n->kind == N_TUPLE_INDEX && k->t->res[e].kind == RES_TUPLE_FIELD) {
            base = n->a;
        } else if (n->kind == N_UNWRAP && !(k->t->flags[e] & NFL_UNWRAP)) {
            /* Both asserting unwrap and an optional-chain link reach the
             * optional payload in place (5.5), preserving packed ancestry. */
            base = n->a;
        } else if (n->kind == N_INDEX && ast_list_len(k->ast, n->b) == 1
                   && ast_node(k->ast, ast_list(k->ast, n->b)[0])->kind != N_RANGE) {
            TypeId bt = find_type(k, k->t->type[n->a]);
            if (bt && bt != TY_ERROR && type_kind(c, type_underlying(c, bt)) == TY_ARRAY)
                base = n->a;
        }
        if (step < g)
            g = step;
        if (!base)
            return g;
        TypeId bt = find_type(k, k->t->type[base]);
        TypeKind bk = bt ? type_kind(c, bt) : TY_ERROR;
        if (bk == TY_BORROW || bk == TY_SHARED || bk == TY_PTR || is_auto_deref(k, base))
            return g;               /* through a reference: aligned */
        e = base;
    }
    return g;
}

static uint64_t expr_place_align(Checker *k, NodeId e)
{
    return expr_place_align_with(k, e, false);
}

/* Only bounds established by packed fields justify a packed-reference
 * diagnostic. An unresolved generic's fallback layout is not such evidence. */
uint64_t expr_packed_align(Checker *k, NodeId e)
{
    return expr_place_align_with(k, e, true);
}

/* Whether the operand e of a `for` is a place (5.1): a binding, or a
 * field, element or target of one. Anything else, such as a call result,
 * a literal, `move e` or a field of a temporary, is a value that a loop
 * over a collection consumes (6.5). */
static bool for_operand_place(Checker *k, NodeId e)
{
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (is_auto_deref(k, e))
            return true;
        switch (n->kind) {
        case N_PAREN:
            e = n->a;
            continue;
        case N_MEMBER:
            if (k->t->res[e].kind != RES_FIELD)
                return false;
            e = n->a;
            continue;
        case N_TUPLE_INDEX:
            e = n->a;
            continue;
        case N_NAME: case N_SELF_VALUE:
            return k->t->res[e].kind == RES_LOCAL || k->t->res[e].kind == RES_DECL;
        case N_INDEX: case N_UNWRAP:
            return true;
        case N_UNARY:
            return n->op == UOP_DEREF;
        default:
            return false;
        }
    }
    return true;
}

/* The operand e of a consuming loop that is a part of a temporary, as
 * `tmp().items`, moves that part out of the temporary: 7.2 allows it only
 * when no type on the way, the temporary's own included, has a `drop`
 * method (6.5). A part of a plain or counted type is copied instead. */
static void for_temp_part(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    TypeId t = find_type(k, k->t->type[e]);
    if (!t || t == TY_ERROR || type_class(c, t) != TC_OWNED)
        return;                 /* a plain or counted part is copied (7.1) */
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (n->kind == N_PAREN) {
            e = n->a;
            continue;
        }
        if ((n->kind == N_MEMBER && k->t->res[e].kind == RES_FIELD) || n->kind == N_TUPLE_INDEX) {
            TypeId bt = find_type(k, k->t->type[n->a]);
            if (bt && bt != TY_ERROR && type_drop(c, bt)) {
                kerr(k, e, "move-out-of-place", "this loop moves a part out of a temporary of type `%s`, which "
                     "has a `drop` method that must see the whole value (6.5, 7.2)", tname(k, bt));
                return;
            }
            e = n->a;
            continue;
        }
        return;
    }
}

/* Whether the elements of collection type t, an array or a std
 * collection, are plain (7.1), so that a loop that consumes it can as
 * well read them in place. */
static bool coll_elems_plain(Compiler *c, TypeId t)
{
    if (type_kind(c, t) == TY_ARRAY)
        return type_class(c, type_elem(c, t)) == TC_PLAIN;
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    DeclId g = dp->generic ? dp->generic : d;
    uint32_t np = decl_get(c, g)->ntparams;
    for (uint32_t i = 0; i < np && i < 2; i++)
        if (type_class(c, dp->generic ? dp->targs[i] : type_param(c, g, i)) != TC_PLAIN)
            return false;
    return true;
}

/* The take protocol of a consuming loop (6.5): the collection's private
 * `loop_take(move self)`, recorded at the loop's body, gives an iterator
 * that owns what is left of it, whose `next` (recorded at the loop) hands
 * each element over; an array is first wrapped in the prelude's
 * ArrayLoop. Destroying the iterator destroys the elements not handed
 * over, in the collection's own order (7.4). */
static void for_take(Checker *k, NodeId s, TypeId coll)
{
    Compiler *c = k->c;
    Program *p = c->prog;
    TypeId tt = coll;
    if (type_kind(c, coll) == TY_ARRAY) {
        if (!p->array_loop_decl) {
            not_implemented(c, k->ast, s, "a consuming loop over an array without the prelude");
            return;
        }
        const Type *ty = type_get(c, coll);
        TypeId args[2] = { type_elem(c, coll),
                           (ty->flags & TYF_PLEN) ? (TypeId)ty->n : type_constarg(c, TY_I64, ty->n) };
        tt = instantiate_type(c, p->array_loop_decl, args);
    }
    TypeId lsig, nsig;
    DeclId g = decl_get(c, type_decl(c, tt))->generic ? decl_get(c, type_decl(c, tt))->generic : type_decl(c, tt);
    if (!method_in(k, decl_get(c, g)->file, tt, "loop_take", 1, s, ast_node(k->ast, s)->b, &lsig)) {
        not_implemented(c, k->ast, s, "a consuming loop over this collection");
        return;
    }
    TypeId take = type_fn_ret(c, lsig);
    DeclId tg = decl_get(c, type_decl(c, take))->generic ? decl_get(c, type_decl(c, take))->generic
                                                         : type_decl(c, take);
    if (!method_in(k, decl_get(c, tg)->file, take, "next", 1, s, s, &nsig)) {
        not_implemented(c, k->ast, s, "a consuming loop over this collection");
        return;
    }
}

/* `for (x in e)` over a value of declared type t (6.5 rule 3): the
 * form written chooses `each`, `each_mut` (a name written `mut`) or
 * `each_move` (`move e`), whose last parameter must be a block type with
 * a parameter per name, `mut` where the name is. */
static void check_for_each(Checker *k, NodeId s, NodeId e, TypeId t, const uint32_t *vars, uint32_t nv)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    NodeId x = e;
    while (ast_node(k->ast, x)->kind == N_PAREN)
        x = ast_node(k->ast, x)->a;
    bool moving = ast_node(k->ast, x)->kind == N_UNARY && ast_node(k->ast, x)->op == UOP_MOVE;
    bool want_mut = for_has_mut(k, vars, nv);
    bool want_ref = for_has_ref(k, vars, nv);
    if (moving && want_ref) {
        kerr(k, e, "not-iterable", "`for (&x in move e)` cannot iterate a moved collection by reference");
        uint32_t ci = check_block_body(k, s, n->b, 0, vars, nv, true);
        if (ci != UINT32_MAX)
            k->t->res[n->b] = (Res){ RES_CLOSURE, ci, 0 };
        return;
    }
    const char *name = moving ? "each_move" : want_mut ? "each_mut" : want_ref ? "each_ref" : "each";
    TypeId sig = 0, bt = 0;
    DeclId md = 0;
    bool ok = false;
    if (type_kind(c, t) == TY_DYN) {
        IfaceMethod im;
        Sym nm = intern(&c->names, name, strlen(name));
        if (iface_method(c, type_elem(c, t), t, nm, &im) && im.has_self) {
            sig = im.type;
            k->t->res[s] = (Res){ RES_DYN_METHOD, nm, 0 };
            purity_call(k, s, purity_nf(im.purity));
            ok = true;
        }
    } else {
        md = method_n(k, t, name, 2, s, s, &sig);
        ok = md != 0;
    }
    if (ok) {
        bt = type_fn_param(c, sig, type_fn_param_count(c, sig) - 1);
        ok = type_fn_param_count(c, sig) == 2 && type_is_block(c, bt) && type_fn_param_count(c, bt) == nv;
        for (uint32_t i = 0; ok && i < nv; i++) {
            if (has_mut_name(k, vars[i], 0) && type_fn_param_mode(c, bt, i) == PM_BORROW)
                ok = false;
            if (has_ref_name(k, vars[i], 0)) {
                TypeId pt = type_fn_param(c, bt, i);
                if (type_fn_param_mode(c, bt, i) != PM_BORROW ||
                    type_kind(c, pt) != TY_BORROW || (type_get(c, pt)->flags & TYF_MUT) != 0)
                    ok = false;
            }
        }
    }
    if (!ok) {
        kerr(k, e, "not-iterable", "`%s` cannot be iterated: it has no method `%s` whose last parameter is a "
             "block type of %u parameter%s%s", tname(k, t), name, nv, nv == 1 ? "" : "s",
             want_mut ? ", `mut` where the names are" : "");
        bt = 0;
    } else {
        check_for_result(k, s, type_fn_ret(c, sig));
        ParamMode rm = type_fn_param_mode(c, sig, 0);
        if (rm == PM_MUT) {
            if (k->contract)
                kerr(k, e, "contract-side-effect", "the expression of an `assert` has no side effects: no `for` "
                     "with a `mut` name");
            PlaceStatus ps = place_status(k, e, NULL);
            if (ps == PS_IMMUTABLE)
                kerr(k, e, immutable_slug(k, e, "mut-of-immutable"), "`for` with a `mut` name changes this "
                     "value, which is not a mutable place");
            else if (ps != PS_CALL_RESULT)
                pure_capture_write(k, e, s);
        } else if (rm == PM_MOVE) {
            note_value_use(k, e, MU_MOVE);
        }
        k->t->flags[s] |= NFL_BLOCK_LOOP;
    }
    uint32_t ci = check_block_body(k, s, n->b, bt, vars, nv, true);
    if (ci != UINT32_MAX)
        k->t->res[n->b] = (Res){ RES_CLOSURE, ci, 0 };
}

static void check_for(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    LoopRecord lr = ast_loop_record(k->ast, s);
    if (lr.unroll && (!k->fn || !decl_is_kernel(c, k->fn)))
        kerr(k, s, "kernel-only-operation", "`@unroll` is allowed only inside a `kernel fn`");
    /* The header is outside the loop (6.5). */
    uint32_t saved_header = k->header_loops;
    k->header_loops = k->loops.len + 1;
    uint32_t nv = ast_list_len(k->ast, lr.vars);
    const uint32_t *vars = ast_list(k->ast, lr.vars);
    TypeId elem = check_range_iter(k, n->a, 0, TY_NONE);
    bool range = elem != 0;
    bool err = elem == TY_ERROR;
    bool elem_mut = false, seq = false, packed_copy = false;
    /* A loop over an array or a std collection consumes it when its
     * operand is not a place, such as `move e` or a call result (6.5):
     * its names own their elements (for_owned). A loop over a place
     * borrows it, whatever its body does. view: the names of an
     * iterator's `&T` elements are bound as the elements. */
    bool forced = false, view = false;
    TypeId coll = 0;
    if (!range) {
        /* The loop's `mut` applies to a view expression as `mut e` does
         * (6.5, 3.6). */
        bool any_mut = false;
        for (uint32_t i = 0; i < nv; i++)
            any_mut |= (ast_node(k->ast, vars[i])->flags & NF_MUT) != 0;
        bool saved_for_mut = k->for_mut;
        k->for_mut = any_mut;
        TypeId t = find_type(k, check_expr(k, n->a, TY_NONE));
        k->for_mut = saved_for_mut;
        NodeId vsrc = any_mut && t != TY_ERROR ? view_expr_source(k, n->a) : 0;
        if (vsrc && (type_kind(c, t) == TY_SLICE || type_kind(c, t) == TY_VIEW)
            && view_source_status(k, vsrc, NULL) == PS_MUTABLE) {
            t = type_kind(c, t) == TY_VIEW ? type_view(c, type_elem(c, t), (uint32_t)type_get(c, t)->n, true)
                                           : type_slice(c, type_elem(c, t), true);
            set_type(k, n->a, t);
            if (type_kind(c, find_type(k, k->t->type[vsrc])) != TY_SLICE
                && type_kind(c, find_type(k, k->t->type[vsrc])) != TY_VIEW)
                pure_capture_write(k, vsrc, s);
        }
        note_value_use(k, n->a, MU_BORROW);  /* iterated in place (6.4) */
        if (t != TY_ERROR && (type_kind(c, t) == TY_ARRAY || std_consumable(c, t))) {
            coll = t;
            forced = !for_operand_place(k, n->a);
            k->for_owned = forced;
            if (forced)
                for_temp_part(k, n->a);
        }
        /* How t loops (6.5), as it indexes (seq_caps): a distinct type
         * over a range or an array or a slice loops as that type (3.3). */
        SeqCaps sc = { 0 };
        if (t != TY_ERROR)
            seq_caps(c, vis_file(k), t, &sc);
        if (t == TY_ERROR) {
            err = true;
        } else if (std_seq_elem(c, t, NULL)) {
            /* A List, by its elements (6.5). */
            elem = std_seq_elem(c, t, NULL);
            seq = true;
            elem_mut = place_status(k, n->a, NULL) == PS_MUTABLE;
        } else if (sc.loop == SL_ELEMS && (sc.index == SQ_ARRAY || sc.index == SQ_SLICE)) {
            elem = sc.elem;
            seq = true;
            if (sc.index == SQ_SLICE)
                elem_mut = sc.index_mut;
            else
                elem_mut = sc.index_mut && place_status(k, n->a, NULL) == PS_MUTABLE;
            /* Plain elements of an array inside a `@packed` struct, below
             * their alignment, are copied into the loop variable (6.5,
             * 4.7); binding them by reference is packed-field-reference
             * (lower.c packed_ref). */
            packed_copy = sc.index == SQ_ARRAY && type_class(c, elem) == TC_PLAIN
                          && align_of(c, elem) > 1 && expr_place_align(k, n->a) < align_of(c, elem);
        } else if (type_kind(c, t) == TY_STR) {
            /* Not a sequence and not an iterator (6.5). */
            kerr(k, n->a, "not-iterable", "`str` cannot be iterated: use `.chars()` or `.as_bytes()`");
            err = true;
        } else if (sc.loop == SL_RANGE) {
            /* Any expression of range type, or of a distinct type over
             * one: the loop iterates a copy of the range, which stays as
             * it was (5.13, 6.5 rule 1, 3.3). */
            elem = type_elem(c, type_underlying(c, t));
            range = true;
        } else if (type_kind(c, t) == TY_STRUCT || type_kind(c, t) == TY_ENUM || type_kind(c, t) == TY_UNION
                   || type_kind(c, t) == TY_DISTINCT || type_kind(c, t) == TY_DYN) {
            /* A declared type: a call of `each`, `each_mut` or
             * `each_move` with the body as a block (6.5 rule 3). */
            check_for_each(k, s, n->a, t, vars, nv);
            k->header_loops = saved_header;
            k->for_owned = false;
            return;
        } else {
            /* Any other operand (6.5). */
            kerr(k, n->a, "not-iterable", "`%s` cannot be iterated: a `for` runs over a range, an array, a "
                 "slice, a `List` or a value of a declared type with `each`", tname(k, t));
            err = true;
        }
    }
    if (!err && (n->flags & NF_TRY_FOR))
        check_for_result(k, s, TY_VOID);
    if (nv > 2 || nv == 0) {
        kerr(k, s, "type-mismatch", "this loop takes one or two variables");
        err = true;
    }
    scope_open(k);
    uint32_t first_var = k->body->locals.len;
    for (uint32_t i = 0; i < nv; i++) {
        const Node *v = ast_node(k->ast, vars[i]);
        bool is_index = nv == 2 && i == 0;
        TypeId vt = err ? TY_ERROR : is_index ? TY_I64 : elem;
        if (v->kind == N_FOR_TUPLE) {
            if (is_index)
                kerr(k, vars[i], "type-mismatch", "the count of a `for` loop is one name");
            bind_for_tuple(k, vars[i], is_index ? TY_ERROR : vt, seq ? (elem_mut ? 1 : 2) : 0, view, 0);
            continue;
        }
        bool mut = (v->flags & NF_MUT) != 0;
        bool by_ref = (v->flags & NF_FOR_REF) != 0;
        uint8_t kind = LK_VALUE;
        if (by_ref) {
            if (range || is_index || k->for_owned) {
                kerr(k, vars[i], "not-iterable", "`for (&x in e)` requires a borrowed sequence");
            } else if (!err) {
                vt = type_borrow(c, vt, false);
            }
        } else if (mut) {
            if (range || is_index) {
                kerr(k, vars[i], "mut-of-immutable", "only the elements of a sequence can be `mut`");
                mut = false;
            } else if (k->for_owned) {
                /* An owned, mutable element (6.5). */
            } else if (!err && !elem_mut) {
                kerr(k, vars[i], "mut-of-immutable", "`mut` elements need a mutable array or a `[]mut` slice");
            } else {
                kind = LK_ELEM_REF;
            }
        } else if ((seq || view) && !is_index && !err && !packed_copy && !k->for_owned) {
            /* The element itself, read in place (6.5 rule 2): a borrow
             * of x is a borrow of the sequence (7.5). A consuming loop's
             * names own their elements. */
            kind = LK_ELEM_VIEW;
        }
        uint32_t l = add_local(k, v->a, vt, vars[i], kind, mut);
        k->body->locals.items[l].loop_lent = kind == LK_ELEM_VIEW || kind == LK_ELEM_REF;
        k->t->res[vars[i]] = (Res){ RES_LOCAL, l, 0 };
        set_type(k, vars[i], vt);
        declare(k, v->a, l, vars[i]);
    }
    uint32_t end_var = k->body->locals.len;
    k->for_owned = false;
    /* The names that borrow their elements: a move of one out is
     * `move-out-of-place`, which the lowering reports (7.2), or, when
     * other errors stop the compiler first, the frame (move_frame_close). */
    bool lent = false;
    for (uint32_t l = first_var; l < end_var; l++)
        lent |= loop_elem_local(&k->body->locals.items[l]);
    if (lent) {
        move_frame_open(k, s, n->a);
        NodeId by = coll && loop_operand_movable(k, n->a) ? s : 0;   /* `move` can be written */
        for (uint32_t l = first_var; l < end_var; l++)
            if (loop_elem_local(&k->body->locals.items[l])) {
                move_frame_bind(k, l);
                k->body->locals.items[l].lent_by = by;
            }
    }
    if (forced && !coll_elems_plain(c, coll)) {
        /* A consuming loop (6.5) takes the elements out of its operand,
         * unless they are plain (7.1) and can as well be read in place. */
        k->t->flags[s] |= NFL_MOVING;
        note_value_use(k, n->a, MU_MOVE);
        for_take(k, s, coll);
    }
    k->header_loops = saved_header;
    push_loop(k, s);
    k->collection_loops += !range;
    check_block(k, n->b, true);
    k->collection_loops -= !range;
    k->loops.len--;
    if (lent)
        move_frame_close(k);
    scope_close(k);
}

/* ---- Statements --------------------------------------------------------------------------- */

static void check_jump(Checker *k, NodeId s)
{
    const Node *n = ast_node(k->ast, s);
    /* A reader cannot tell which loop an unlabeled jump in a header leaves
     * (6.5). */
    if (!n->a && k->header_loops && k->loops.len + 1 == k->header_loops) {
        kerr(k, s, "jump-in-loop-header", "`%s` without a label in a loop's header: name the loop it leaves",
             n->kind == N_BREAK ? "break" : "continue");
        return;
    }
    if (k->contract) {
        /* Only to a loop inside the contract expression (14.2). */
        uint32_t t = UINT32_MAX;
        for (uint32_t i = k->loops.len; i-- > k->contract_loops;)
            if (!n->a || k->loops.items[i].label == n->a) {
                t = i;
                break;
            }
        if (t == UINT32_MAX) {
            kerr(k, s, "contract-leaves-clause", "`%s` cannot leave an `assert`",
                 n->kind == N_BREAK ? "break" : "continue");
            return;
        }
    }
    if (k->in_parallel && k->loops.len == 0) {
        kerr(k, s, "parallel-control-flow", "`%s` cannot leave a `parallel` body",
             n->kind == N_BREAK ? "break" : "continue");
        return;
    }
    if (k->loops.len == 0 && !n->a) {
        kerr(k, s, "break-outside-loop", "`%s` outside a loop", n->kind == N_BREAK ? "break" : "continue");
        return;
    }
    uint32_t target = k->loops.len - 1;
    if (n->a) {
        for (target = k->loops.len; target-- > 0;)
            if (k->loops.items[target].label == n->a)
                break;
        if (target == UINT32_MAX) {
            kerr(k, s, "undefined-label", "no enclosing loop is labeled `%s`", sym(k, n->a));
            return;
        }
    }
    k->t->res[s] = (Res){ RES_NONE, k->loops.items[target].node, 0 };
    if (k->defer_depth && target < k->defer_loops)
        kerr(k, s, "exit-from-defer", "`%s` cannot leave a deferred statement",
             n->kind == N_BREAK ? "break" : "continue");
}

/* `defer stmt;` and `errdefer (e) stmt;` (6.8, 9.6). */
static void check_defer(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    NodeId body = n->kind == N_DEFER ? n->a : n->b;
    TypeId r = find_type(k, k->ret);
    bool in_union = type_kind(c, r) == TY_ERRUNION;
    if (n->kind == N_ERRDEFER && !in_union && r != TY_ERROR)
        kerr(k, s, "errdefer-outside-error-union",
             "`errdefer` needs a function that returns an error union: it could never run");
    uint32_t saved_loops = k->defer_loops;
    k->defer_depth++;
    k->defer_loops = k->loops.len;
    scope_open(k);
    uint32_t l = UINT32_MAX;
    Sym bind = n->kind == N_ERRDEFER && n->a ? ast_node(k->ast, n->a)->a : 0;
    if (bind && !is_underscore(k, bind)) {
        l = add_local(k, bind, in_union ? type_err(c, r) : TY_ERROR, s, LK_VALUE, false);
        k->t->res[s] = (Res){ RES_LOCAL, l, 0 };
        declare(k, bind, l, n->a);
    }
    check_block(k, body, true);
    if (l != UINT32_MAX && k->local_uses.items[l] == 0)
        kerr(k, n->a, "unused-binding", "the binding `%s` is never used", sym(k, bind));
    scope_close(k);
    k->defer_depth--;
    k->defer_loops = saved_loops;
}

/* Rule 1 (7.10): every reference in a returned scoped value must derive from
 * a scoped parameter (`&T`, `&mut T`, or a scoped struct/composite) or a
 * `self` / `mut self` method receiver — never from a local, a `move`
 * parameter, or an ordinary non-receiver call-scoped read/`mut` parameter. */
static bool scoped_param_source(Checker *k, uint32_t id)
{
    Compiler *c = k->c;
    const LocalInfo *li = &k->body->locals.items[id];
    if (!li->is_param)
        return false;
    if (type_is_scoped(c, li->type))
        return true;
    if (k->fn && li->param_index == 0 && decl_get(c, k->fn)->count > 0
        && decl_param(c, k->fn, 0)->is_self && decl_param(c, k->fn, 0)->mode != PM_MOVE)
        return true;
    return false;
}

static bool check_scoped_return_expr(Checker *k, NodeId e)
{
    if (!e)
        return false;
    Compiler *c = k->c;
    while (ast_node(k->ast, e)->kind == N_PAREN)
        e = ast_node(k->ast, e)->a;
    const Node *n = ast_node(k->ast, e);
    TypeId t = find_type(k, k->t->type[e]);
    if (t == TY_ERROR || !type_is_scoped(c, t))
        return true;
    switch (n->kind) {
    case N_NULL_LIT:
        return true;
    case N_NAME: case N_SELF_VALUE: {
        Res r = k->t->res[e];
        if (r.kind == RES_LOCAL && scoped_param_source(k, r.id))
            return true;
        kerr(k, e, "lexical-reference-signature",
             "a returned scoped value may only borrow from scoped/reference parameters");
        return false;
    }
    case N_UNARY:
        if (n->op == UOP_LEXICAL_MUT || n->op == UOP_LEXICAL_REF) {
            NodeId inner = n->a;
            while (ast_node(k->ast, inner)->kind == N_PAREN)
                inner = ast_node(k->ast, inner)->a;
            if (ast_node(k->ast, inner)->kind == N_UNARY && ast_node(k->ast, inner)->op == UOP_DEREF)
                inner = ast_node(k->ast, inner)->a;
            inner = unwrap_borrow_base(k, inner, NULL);
            Res r = k->t->res[inner];
            if (r.kind == RES_LOCAL && scoped_param_source(k, r.id))
                return true;
            if (r.kind == RES_DECL && n->op == UOP_LEXICAL_REF) {
                DeclKind dk = (DeclKind)decl_get(c, r.id)->kind;
                if (dk == DK_LET || dk == DK_CONST || dk == DK_ONCE_LET)
                    return true;
            }
            kerr(k, e, "lexical-reference-signature",
                 "cannot return a reference to a local variable or non-scoped parameter");
            return false;
        }
        break;
    case N_DOT_LIT: case N_COMPOSITE: {
        ListId list = n->kind == N_DOT_LIT ? n->a : n->b;
        const NodeId *inits = ast_list(k->ast, list);
        bool ok = true;
        for (uint32_t i = 0; i < ast_list_len(k->ast, list); i++) {
            const Node *entry = ast_node(k->ast, inits[i]);
            NodeId val = entry->kind == N_NAMED_INIT ? entry->b : inits[i];
            ok &= check_scoped_return_expr(k, val);
        }
        return ok;
    }
    case N_TUPLE: {
        bool ok = true;
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
            ok &= check_scoped_return_expr(k, ast_list(k->ast, n->a)[i]);
        return ok;
    }
    case N_IF_EXPR: {
        bool ok = true;
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++) {
            const Node *arm = ast_node(k->ast, ast_list(k->ast, n->a)[i]);
            ok &= check_scoped_return_expr(k, arm->b);
        }
        if (n->b)
            ok &= check_scoped_return_expr(k, n->b);
        return ok;
    }
    case N_MATCH_EXPR: {
        bool ok = true;
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++) {
            const Node *arm = ast_node(k->ast, ast_list(k->ast, n->b)[i]);
            ok &= check_scoped_return_expr(k, arm->c);
        }
        return ok;
    }
    case N_CALL: {
        bool ok = true;
        NodeId cn = n->a;
        if (ast_node(k->ast, cn)->kind == N_INDEX)
            cn = ast_node(k->ast, cn)->a;
        if (ast_node(k->ast, cn)->kind == N_MEMBER && k->t->res[n->a].kind == RES_METHOD) {
            NodeId recv = ast_node(k->ast, cn)->a;
            while (ast_node(k->ast, recv)->kind == N_PAREN)
                recv = ast_node(k->ast, recv)->a;
            if (ast_node(k->ast, recv)->kind == N_UNARY && ast_node(k->ast, recv)->op == UOP_DEREF)
                recv = ast_node(k->ast, recv)->a;
            recv = unwrap_borrow_base(k, recv, NULL);
            Res r = k->t->res[recv];
            if (!(r.kind == RES_LOCAL && scoped_param_source(k, r.id))) {
                kerr(k, ast_node(k->ast, cn)->a, "lexical-reference-signature",
                     "a returned scoped value may only borrow from scoped/reference parameters or `self`");
                ok = false;
            }
        }
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
            ok &= check_scoped_return_expr(k, ast_list(k->ast, n->b)[i]);
        return ok;
    }
    default:
        break;
    }
    kerr(k, e, "lexical-reference-signature",
         "a returned scoped value may only borrow from scoped/reference parameters");
    return false;
}

static void check_return(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    if (k->in_parallel) {
        kerr(k, s, "parallel-control-flow", "`return` cannot leave a `parallel` body");
        if (n->a)
            check_expr(k, n->a, TY_NONE);
        return;
    }
    if (k->contract) {
        kerr(k, s, "contract-leaves-clause", "`return` cannot leave an `assert`");
        if (n->a)
            check_expr(k, n->a, TY_NONE);
        return;
    }
    if (k->defer_depth)
        kerr(k, s, "exit-from-defer", "`return` cannot leave a deferred statement");
    if (!k->lits.len && k->body && k->body->fn && decl_get(c, k->body->fn)->lexical_sig) {
        if (!n->a) {
            kerr(k, s, "return-mismatch", "`return` needs a value of type `%s`", tname(k, k->ret));
            return;
        }
        bool saved_init = k->in_scoped_init;
        NodeId saved_ret = k->ret_operand;
        k->in_scoped_init = true;
        k->ret_operand = n->a;
        TypeId got = check_expect(k, n->a, k->ret);
        k->in_scoped_init = saved_init;
        k->ret_operand = saved_ret;
        if (got != TY_ERROR) {
            check_scoped_return_expr(k, n->a);
            note_move(k, n->a, true);
        }
        return;
    }
    TypeId r = find_type(k, k->ret);
    if (!n->a && is_var(k, r) && var_class(k, r) == VC_ANY) {
        /* A function literal whose result is being inferred (5.11). */
        unify(k, r, TY_VOID);
        r = TY_VOID;
    }
    if (!n->a) {
        bool void_union = type_kind(c, r) == TY_ERRUNION && find_type(k, type_elem(c, r)) == TY_VOID;
        if (r != TY_VOID && r != TY_ERROR && !void_union)
            kerr(k, s, "return-mismatch", "`return` needs a value of type `%s`", tname(k, k->ret));
        return;
    }
    if (r != TY_VOID) {
        NodeId saved_op = k->ret_operand, op = n->a;
        while (ast_node(k->ast, op)->kind == N_PAREN)
            op = ast_node(k->ast, op)->a;
        if (ast_node(k->ast, op)->kind == N_NULL_LIT && is_var(k, r) && var_class(k, r) == VC_ANY) {
            /* A function literal's result not yet given: `null` gives
             * none, and is checked against it after the body (5.11). */
            vec_push(&c->arena, &k->ret_nulls, op);
            return;
        }
        k->ret_operand = op;
        check_expect(k, n->a, k->ret);
        k->ret_operand = saved_op;
        /* A value converted to `dyn I` is borrowed, not moved (8.6). */
        NodeId x = n->a;
        while (ast_node(k->ast, x)->kind == N_PAREN)
            x = ast_node(k->ast, x)->a;
        TypeId cv = k->t->coerce[x];
        if (!cv || type_kind(c, cv) != TY_DYN)
            note_move(k, n->a, true);
        return;
    }
    TypeId t = check_expr(k, n->a, TY_NONE);
    /* An instance whose declared result is a type parameter made `void`
     * returns a `void` value as its generic declaration returns an R
     * (8.4): `return body();` of `logged[R](body: fn() R) R`. */
    if (find_type(k, t) == TY_VOID && k->subst && !k->lits.len && k->generic
        && decl_get(c, k->generic)->kind == DK_FN && decl_get(c, k->generic)->base
        && type_kind(c, decl_get(c, k->generic)->base) == TY_PARAM)
        return;
    /* Whatever the value, also one in error (diagnostics.md). */
    if (find_type(k, t) != TY_NEVER)
        kerr(k, n->a, "return-mismatch", "this function returns no value");
}

/* Structured disjoint-chunk `parallel` statement (11.6). */
static void check_parallel(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, s);
    k->impure_seen = true;
    if (k->pure)
        kerr(k, s, "impure-operation", "pure and hermetic code cannot use `parallel`");

    Sym chunks_sym = intern(&c->names, "chunks", 6);
    uint32_t nb = ast_list_len(k->ast, n->a);
    const uint32_t *binds = ast_list(k->ast, n->a);

    for (uint32_t i = 0; i < nb; i++) {
        NodeId b = binds[i];
        const Node *bn = ast_node(k->ast, b);
        NodeId src = bn->b;
        while (src && ast_node(k->ast, src)->kind == N_PAREN)
            src = ast_node(k->ast, src)->a;
        const Node *cn = src ? ast_node(k->ast, src) : NULL;
        if (!cn || cn->kind != N_CALL || cn->c || ast_list_len(k->ast, cn->b) != 1
            || ast_node(k->ast, cn->a)->kind != N_MEMBER
            || ast_node(k->ast, cn->a)->b != chunks_sym) {
            kerr(k, b, "parallel-bad-chunk-source",
                 "a `parallel` chunk source must have the form `target.chunks(size)`");
            set_type(k, b, TY_ERROR);
            continue;
        }
        NodeId target = ast_node(k->ast, cn->a)->a;
        NodeId size_expr = ast_list(k->ast, cn->b)[0];
        bool saved_mut = k->in_mut_arg;
        k->in_mut_arg = true;
        TypeId tt = find_type(k, check_expr(k, target, TY_NONE));
        k->in_mut_arg = saved_mut;
        check_expect(k, size_expr, TY_I64);

        if (tt == TY_ERROR) {
            set_type(k, b, TY_ERROR);
            continue;
        }
        TypeId elem_t = TY_NONE;
        bool mut_ok = false;
        TypeId tu = type_underlying(c, tt);
        if (type_kind(c, tu) == TY_SLICE) {
            elem_t = type_get(c, tu)->a;
            mut_ok = (type_get(c, tu)->flags & TYF_MUT) != 0
                     || place_status(k, target, NULL) == PS_MUTABLE;
        } else if (type_kind(c, tu) == TY_ARRAY) {
            elem_t = type_get(c, tu)->a;
            mut_ok = place_status(k, target, NULL) == PS_MUTABLE;
        } else {
            elem_t = std_seq_elem(c, tu, NULL);
            if (elem_t)
                mut_ok = place_status(k, target, NULL) == PS_MUTABLE;
        }
        if (!elem_t || !mut_ok) {
            kerr(k, target, "parallel-bad-chunk-source",
                 "a `parallel` chunk target must be a mutable slice, `List[T]` or array");
            set_type(k, b, TY_ERROR);
            continue;
        }
        TypeId eu = zonk(k, elem_t, 0);
        if (eu != TY_ERROR && !type_mentions_var(c, eu) && !type_sendable(c, eu)) {
            kerr(k, target, "parallel-bad-chunk-source",
                 "a `parallel` chunk element type `%s` must be `Send`", tname(k, eu));
            set_type(k, b, TY_ERROR);
            continue;
        }
        set_type(k, b, type_slice(c, elem_t, true));
    }

    ClosureInfo ci = { .lit = s, .first_local = k->body->locals.len, .nparams = 1, .parallel = true };
    uint32_t index = k->body->closures.len;
    vec_push(&c->arena, &k->body->closures, ci);
    vec_push(&c->arena, &k->lits, index);
    k->t->res[s] = (Res){ RES_CLOSURE, index, 0 };

    TypeId saved_ret = k->ret;
    char saved_loops[sizeof k->loops];
    memcpy(saved_loops, &k->loops, sizeof k->loops);
    uint32_t saved_defer = k->defer_depth, saved_defer_loops = k->defer_loops;
    uint32_t saved_header = k->header_loops;
    bool saved_par = k->in_parallel;
    memset(&k->loops, 0, sizeof k->loops);
    k->header_loops = 0;
    k->defer_depth = 0;
    k->defer_loops = 0;
    k->ret = TY_VOID;
    k->in_parallel = true;

    scope_open(k);
    uint32_t idx_l = add_local(k, n->c, TY_I64, s, LK_VALUE, false);
    if (n->c)
        declare(k, n->c, idx_l, s);
    for (uint32_t i = 0; i < nb; i++) {
        NodeId b = binds[i];
        const Node *bn = ast_node(k->ast, b);
        TypeId bt = k->t->type[b] ? k->t->type[b] : TY_ERROR;
        uint32_t bl = add_local(k, bn->a, bt, b, LK_VALUE, false);
        k->t->res[b] = (Res){ RES_LOCAL, bl, 0 };
        declare(k, bn->a, bl, b);
    }
    check_block(k, n->b, false);
    scope_close(k);

    k->in_parallel = saved_par;
    k->ret = saved_ret;
    memcpy(&k->loops, saved_loops, sizeof k->loops);
    k->defer_depth = saved_defer;
    k->defer_loops = saved_defer_loops;
    k->header_loops = saved_header;
    k->lits.len--;

    /* Every captured outer variable must be Send (read slices/views qualify when their elements are Send). */
    const ClosureInfo *cp = &k->body->closures.items[index];
    for (uint32_t i = 0; i < cp->captures.len; i++) {
        uint32_t cl = cp->captures.items[i];
        TypeId ct = zonk(k, k->body->locals.items[cl].type, 0);
        if (!ct || ct == TY_ERROR || type_mentions_var(c, ct))
            continue;
        TypeId u = type_underlying(c, ct);
        bool ok = (type_kind(c, u) == TY_SLICE || type_kind(c, u) == TY_VIEW)
                  ? type_sendable(c, type_get(c, u)->a)
                  : type_sendable(c, ct);
        if (!ok) {
            kerr(k, cp->capture_at.items[i], "parallel-capture-not-sendable",
                 "a `parallel` body can only capture `Send` data, not `%s`", tname(k, ct));
        }
    }
}

static bool end_unreachable(Checker *k, NodeId s);

IntegerInterval known_bounds(Checker *k, uint32_t local, IntegerInterval declared)
{
    for (uint32_t i = k->integer_facts.len; i > 0; i--) {
        IntegerFact f = k->integer_facts.items[i - 1];
        if (!f.is_length && f.local == local && f.bounds.base == declared.base)
            return f.bounds;
    }
    return declared;
}

IntegerInterval known_length(Checker *k, uint32_t local, IntegerInterval declared)
{
    for (uint32_t i = k->integer_facts.len; i > 0; i--) {
        IntegerFact f = k->integer_facts.items[i - 1];
        if (f.is_length && f.local == local)
            return f.bounds;
    }
    return declared;
}

void assume_condition(Checker *k, NodeId id, bool truth, uint32_t depth)
{
    Compiler *c = k->c;
    if (!c->prog->has_refinements || !id || depth > 32)
        return;
    id = ast_unparen(k->ast, id);
    const Node *e = ast_node(k->ast, id);
    if (e->kind == N_UNARY && e->op == UOP_NOT) {
        assume_condition(k, e->a, !truth, depth + 1);
        return;
    }
    if (e->kind != N_BINARY)
        return;
    if ((truth && e->op == BOP_AND) || (!truth && e->op == BOP_OR)) {
        assume_condition(k, e->a, truth, depth + 1);
        assume_condition(k, e->b, truth, depth + 1);
        return;
    }
    NodeId left = ast_unparen(k->ast, e->a);
    NodeId right = e->b;
    uint16_t op = e->op;
    __int128 tmp;
    if (flow_literal(c, k->ast, left, &tmp) && !flow_literal(c, k->ast, right, &tmp)) {
        left = ast_unparen(k->ast, e->b);
        right = e->a;
        op = swap_comparison(op);
    }
    __int128 n = 0;
    if (!flow_literal(c, k->ast, right, &n))
        return;
    if (!truth)
        op = negate_comparison(op);
    Sym len_recv = contract_method_len(c, k->ast, left, "len");
    bool is_byte_len = false;
    if (!len_recv) {
        len_recv = contract_method_len(c, k->ast, left, "byte_len");
        is_byte_len = len_recv != 0;
    }
    if (len_recv) {
        uint32_t li = 0;
        if (!lookup_local(k, len_recv, &li))
            return;
        LocalInfo loc = k->body->locals.items[li];
        if (loc.mutable_ || loc.kind == LK_MUT_PARAM || loc.is_out_param)
            return;
        bool ok_slice = !is_byte_len && type_kind(c, loc.type) == TY_SLICE && !(type_get(c, loc.type)->flags & TYF_MUT);
        bool ok_str = is_byte_len && type_underlying(c, loc.type) == TY_STR;
        if (!ok_slice && !ok_str)
            return;
        IntegerInterval declared = ii_domain(c, TY_I64);
        declared.lo = 0;
        if (ok_slice && type_get(c, loc.type)->n > 0)
            declared.lo = (__int128)type_get(c, loc.type)->n;
        if (ok_str && type_refinement(c, loc.type).base == TY_STR) {
            declared = type_refinement(c, loc.type);
            declared.base = TY_I64;
        }
        IntegerInterval prev = known_length(k, li, declared);
        IntegerInterval b = prev;
        if (!ii_constrain(prev, op, n, &b)) {
            if (op == BOP_NE && n == b.lo) b.lo += 1;
            else if (op == BOP_NE && n == b.hi) b.hi -= 1;
            else return;
        }
        b = ii_intersect(prev, b);
        if (b.lo <= b.hi)
            vec_push(&c->arena, &k->integer_facts,
                     ((IntegerFact){ .local = li, .depth = k->scope_ids.len, .bounds = b, .is_length = true }));
        return;
    }
    const Node *subj = ast_node(k->ast, left);
    bool modulo = (subj->kind == N_BINARY && subj->op == BOP_REM);
    if (modulo)
        left = ast_unparen(k->ast, subj->a);
    const Node *nm = ast_node(k->ast, left);
    if (nm->kind != N_NAME)
        return;
    uint32_t li = 0;
    if (!lookup_local(k, nm->a, &li))
        return;
    LocalInfo loc = k->body->locals.items[li];
    if (loc.mutable_ || loc.kind == LK_MUT_PARAM || loc.is_out_param)
        return;
    IntegerInterval declared = type_is_transparent_refinement(c, loc.type)
        ? type_refinement(c, loc.type)
        : ii_domain(c, loc.type);
    if (declared.base == TY_NONE || declared.base == TY_STR)
        return;
    IntegerInterval prev = known_bounds(k, li, declared);
    IntegerInterval b = prev;
    if (modulo) {
        if (op != BOP_EQ || n != 0) return;
        int64_t mask = 0;
        if (!alignment_mask(c, k->ast, subj->b, &mask)) return;
        b.mask = mask;
    } else if (!ii_constrain(prev, op, n, &b)) {
        if (op == BOP_NE && n == b.lo) b.lo += 1;
        else if (op == BOP_NE && n == b.hi) b.hi -= 1;
        else return;
    }
    b = ii_intersect(prev, b);
    if (b.lo <= b.hi)
        vec_push(&c->arena, &k->integer_facts,
                 ((IntegerFact){ .local = li, .depth = k->scope_ids.len, .bounds = b, .is_length = false }));
}

void check_stmt(Checker *k, NodeId s)
{
    Compiler *c = k->c;
    if (!enter(k, s))
        return;
    const Node *n = ast_node(k->ast, s);
    switch (n->kind) {
    case N_BINDING:
        check_binding(k, s);
        break;
    case N_ASSIGN:
        check_assign(k, s);
        break;
    case N_EXPR_STMT: {
        TypeId t = find_type(k, check_expr(k, n->a, TY_NONE));
        if (t != TY_VOID && t != TY_NEVER && t != TY_ERROR && !spawn_result_droppable(k, n->a))
            kerr(k, n->a, "unused-result", "the result of type `%s` is not used; discard it with `_ =`",
                 tname(k, t));
        break;
    }
    case N_BLOCK:
        check_block(k, s, true);
        break;
    case N_UNSAFE_STMT:
        if (k->pure)
            kerr(k, s, "impure-operation", "pure and hermetic code cannot use `unsafe`");
        k->impure_seen = true;
        k->unsafe_depth++;
        check_block(k, n->a, true);
        k->unsafe_depth--;
        break;
    case N_IF_STMT: {
        uint32_t n_arms = ast_list_len(k->ast, n->a);
        for (uint32_t i = 0; i < n_arms; i++) {
            NodeId arm = ast_list(k->ast, n->a)[i];
            const Node *an = ast_node(k->ast, arm);
            if (an->flags & NF_LET) {
                NodeId else_kw = i < ast_list_len(k->ast, n->c) ? ast_list(k->ast, n->c)[i] : 0;
                struct ArmBinds *ab = if_let_open(k, arm, else_kw, !lexical_context(k, true));
                check_block(k, an->b, true);
                if_let_close(k, ab);
                continue;
            }
            check_condition(k, an->a);
            uint32_t fmark = k->integer_facts.len;
            assume_condition(k, an->a, true, 0);
            check_block(k, an->b, true);
            k->integer_facts.len = fmark;
            if (n_arms == 1 && !n->b && end_unreachable(k, an->b))
                assume_condition(k, an->a, false, 0);
        }
        if (n->b) {
            uint32_t fmark = k->integer_facts.len;
            if (n_arms == 1 && !(ast_node(k->ast, ast_list(k->ast, n->a)[0])->flags & NF_LET))
                assume_condition(k, ast_node(k->ast, ast_list(k->ast, n->a)[0])->a, false, 0);
            check_block(k, n->b, true);
            k->integer_facts.len = fmark;
        }
        break;
    }
    case N_WHILE: {
        LoopRecord lr = ast_loop_record(k->ast, s);
        if (lr.unroll && (!k->fn || !decl_is_kernel(k->c, k->fn)))
            kerr(k, s, "kernel-only-operation", "`@unroll` is allowed only inside a `kernel fn`");
        uint32_t saved_header = k->header_loops;
        k->header_loops = k->loops.len + 1;
        check_condition(k, n->a);
        k->header_loops = saved_header;
        push_loop(k, s);
        check_block(k, n->b, true);
        k->loops.len--;
        break;
    }
    case N_FOR:
        check_for(k, s);
        break;
    case N_MATCH_STMT:
        check_match(k, s, TY_NONE, false);
        break;
    case N_RETURN:
        check_return(k, s);
        break;
    case N_BREAK: case N_CONTINUE:
        check_jump(k, s);
        break;
    case N_FAIL:
        check_fail(k, s);
        break;
    case N_DEFER: case N_ERRDEFER:
        k->scope_has_defer.items[k->scope_has_defer.len - 1] = 1;
        if (k->lexical_loans.len) {
            kerr(k, s, "lexical-reference-use", "a deferred statement cannot be introduced during a lexical loan");
            break;
        }
        check_defer(k, s);
        break;
    case N_SELECT:
        check_select(k, s);
        break;
    case N_SCOPE:
        if (k->lexical_loans.len) {
            kerr(k, s, "lexical-reference-use", "a task scope cannot begin during a lexical loan");
            break;
        }
        check_scope(k, s);
        break;
    case N_PARALLEL:
        if (k->lexical_loans.len) {
            kerr(k, s, "lexical-reference-use", "a `parallel` statement cannot begin during a lexical loan");
            break;
        }
        check_parallel(k, s);
        break;
    case N_ASM: {
        if (k->in_kernel_callback || (k->fn && decl_is_kernel(c, k->fn))) {
            kerr(k, s, "asm-in-kernel", "inline assembly is not allowed in a `kernel fn`");
            break;
        } else if (k->pure)
            kerr(k, s, "impure-operation", "inline assembly is not allowed in a `pure` or `hermetic` function");
        else if (k->unsafe_depth == 0)
            kerr(k, s, "unsafe-required", "inline assembly requires `unsafe`");
        if (n->c)
            kerr(k, s, "asm-constraint", "unknown inline assembly modifier `%s`", sym(k, n->c));
        const Node *tn = ast_node(k->ast, n->a);
        const char *tmpl_s = "";
        size_t tmpl_l = 0;
        if (tn->kind == N_STRING_LIT && tn->op == SK_PLAIN) {
            check_expr(k, n->a, TY_STR);
            tmpl_s = sym_text(&c->names, tn->a);
            tmpl_l = sym_len(&c->names, tn->a);
            if (tmpl_l >= 2 && tmpl_s[0] == '"') { tmpl_s++; tmpl_l -= 2; }
        } else {
            check_expr(k, n->a, TY_STR);
            kerr(k, n->a, "asm-constraint", "inline assembly template must be a string literal");
        }
        uint32_t nops = ast_list_len(k->ast, n->b);
        const uint32_t *olist = ast_list(k->ast, n->b);
        Sym op_names[64];
        uint32_t n_names = 0;
        for (uint32_t i = 0; i < nops; i++) {
            NodeId oid = olist[i];
            const Node *on = ast_node(k->ast, oid);
            const uint32_t *orec = &k->ast->extra.items[on->c];
            Sym bname = orec[0], reg_sym = orec[1];
            uint32_t cls_flags = orec[2];
            uint8_t dir = on->op;
            if (dir > 5) {
                kerr(k, oid, "asm-constraint", "unknown inline assembly operand direction");
                if (on->a) check_expr(k, on->a, TY_NONE);
                if (on->b && on->b != on->a) check_expr(k, on->b, TY_NONE);
                continue;
            }
            if (bname && n_names < 64)
                op_names[n_names++] = bname;
            if (dir == 5) { /* clobber */
                const Node *cn = ast_node(k->ast, on->a);
                check_expr(k, on->a, TY_STR);
                if (cn->kind != N_STRING_LIT) {
                    kerr(k, on->a, "asm-clobber", "clobber must be a register or `memory`/`cc` string literal");
                } else {
                    const char *cs = sym_text(&c->names, cn->a);
                    size_t cl = sym_len(&c->names, cn->a);
                    if (cl >= 2 && cs[0] == '"') { cs++; cl -= 2; }
                    bool ok_cl = (cl == 2 && !strncmp(cs, "cc", 2))
                        || (cl == 6 && !strncmp(cs, "memory", 6))
                        || (cl >= 2 && cl <= 4 && (cs[0] == 'x' || cs[0] == 'w' || cs[0] == 'r' || cs[0] == 'e' || cs[0] == 'v' || cs[0] == 'd' || cs[0] == 's' || cs[0] == 'q'));
                    if (!ok_cl)
                        kerr(k, on->a, "asm-clobber", "invalid clobber `%.*s`", (int)cl, cs);
                }
                continue;
            }
            if (dir == 4) { /* const */
                uint32_t cfrom = k->consts.len;
                TypeId ct = find_type(k, check_expr(k, on->a, TY_NONE));
                bool is_c = (k->t->flags[on->a] & (NFL_CONST | NFL_UNTYPED)) != 0 && !(k->t->flags[on->a] & NFL_BAD);
                bool is_int = type_is_integer(type_underlying(c, ct))
                    || (is_var(k, ct) && var_class(k, ct) == VC_INT);
                if (is_var(k, ct) && var_class(k, ct) == VC_INT) {
                    unify(k, ct, TY_I64);
                    ct = TY_I64;
                }
                eval_consts_from(k, cfrom);
                if (ct != TY_ERROR && (!is_c || !is_int))
                    kerr(k, on->a, "asm-operand-type", "`const` asm operand must be an integer constant");
                continue;
            }
            if (cls_flags == 2)
                kerr(k, oid, "asm-constraint", "unknown inline assembly register class");
            bool is_freg = cls_flags == 1;
            if (reg_sym) {
                const char *rs = sym_text(&c->names, reg_sym);
                size_t rl = sym_len(&c->names, reg_sym);
                if (rl >= 2 && rs[0] == '"') { rs++; rl -= 2; }
                if (rl >= 2 && (rs[0] == 'd' || rs[0] == 's' || rs[0] == 'v' || rs[0] == 'q' || (rl >= 4 && !strncmp(rs, "xmm", 3))))
                    is_freg = true;
            }
            if (dir == 1 || dir == 2 || dir == 3) {
                if (!(on->flags & NF_MUT))
                    kerr(k, oid, "asm-constraint", "asm output operand requires `mut`");
            }
            TypeId in_t = TY_NONE, out_t = TY_NONE;
            if (on->a)
                in_t = find_type(k, check_expr(k, on->a, TY_NONE));
            if (on->b) {
                out_t = (on->b == on->a) ? in_t : find_type(k, check_expr(k, on->b, TY_NONE));
                if ((on->flags & NF_MUT) && out_t != TY_ERROR && place_status(k, on->b, NULL) != PS_MUTABLE)
                    kerr(k, on->b, "assign-to-immutable", "cannot write asm output to an immutable place");
                if (out_t != TY_ERROR && type_kind(c, out_t) == TY_DISTINCT
                    && decl_get(c, type_decl(c, out_t))->is_refinement)
                    kerr(k, oid, "invalid-refinement", "cannot write inline assembly output directly into refined type `%s`", tname(k, out_t));
            }
            TypeId chk_t = out_t != TY_NONE ? out_t : in_t;
            if (chk_t != TY_NONE && chk_t != TY_ERROR) {
                TypeId u = type_underlying(c, chk_t);
                bool ok_t = is_freg ? (u == TY_F32 || u == TY_F64)
                    : ((type_is_integer(u) && u != TY_I128 && u != TY_U128) || u == TY_BOOL || u == TY_CHAR || type_kind(c, u) == TY_PTR);
                if (!ok_t)
                    kerr(k, oid, "asm-operand-type", "invalid type `%s` for asm `%s` operand",
                         tname(k, chk_t), is_freg ? "freg" : "reg");
            }
        }
        /* Validate `{name}` references in template string. */
        for (size_t pi = 0; pi < tmpl_l; pi++) {
            if (tmpl_s[pi] == '{') {
                if (pi + 1 < tmpl_l && tmpl_s[pi + 1] == '{') { pi++; continue; }
                size_t st_i = pi + 1;
                size_t en_i = st_i;
                while (en_i < tmpl_l && tmpl_s[en_i] != '}' && tmpl_s[en_i] != '{')
                    en_i++;
                if (en_i >= tmpl_l || tmpl_s[en_i] != '}') {
                    kerr(k, n->a, "asm-operand-reference", "unclosed `{` in inline assembly template");
                    break;
                }
                size_t nlen = en_i - st_i;
                bool found = false;
                for (uint32_t ni = 0; ni < n_names; ni++) {
                    const char *ns = sym_text(&c->names, op_names[ni]);
                    if (strlen(ns) == nlen && !strncmp(ns, tmpl_s + st_i, nlen)) { found = true; break; }
                }
                if (!found)
                    kerr(k, n->a, "asm-operand-reference", "unknown asm operand `{%.*s}`", (int)nlen, tmpl_s + st_i);
                pi = en_i;
            } else if (tmpl_s[pi] == '}') {
                if (pi + 1 < tmpl_l && tmpl_s[pi + 1] == '}') { pi++; continue; }
                kerr(k, n->a, "asm-operand-reference", "unmatched `}` in inline assembly template");
                break;
            }
        }
        break;
    }
    case N_STATIC_ASSERT: {
        uint32_t cfrom = k->consts.len;
        check_expect(k, n->a, TY_BOOL);
        if (n->b)
            check_expect(k, n->b, TY_STR);
        eval_consts_from(k, cfrom);
        if ((k->t->flags[n->a] & NFL_CONST) && !(k->t->flags[n->a] & NFL_BAD)) {
            ConstValue cv = coerced_const(k, n->a);
            if (cv.kind == CV_BOOL && !cv.mag)
                kerr(k, s, "static-assert-failed", "static_assert condition evaluated to false");
        }
        break;
    }
    case N_ASSERT: {
        /* Checked at run time in debug builds (14.2). */
        ContractSave sv;
        enter_contract(k, CC_ASSERT, &sv);
        check_contract_expr(k, n->a);
        leave_contract(k, &sv);
        break;
    }
    default:
        not_implemented(c, k->ast, s, "this statement");
        break;
    }
    leave(k);
}

void check_block(Checker *k, NodeId block, bool new_scope)
{
    const Node *n = ast_node(k->ast, block);
    if (n->kind != N_BLOCK) {
        check_stmt(k, block);
        return;
    }
    TrySave ts = try_suspend(k);
    if (new_scope)
        scope_open(k);
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
        check_stmt(k, ast_list(k->ast, n->a)[i]);
    if (n->b) {
        TypeId t = find_type(k, check_expr(k, n->b, TY_NONE));
        if (t != TY_VOID && t != TY_NEVER && t != TY_ERROR)
            kerr(k, n->b, "unused-result", "the result is not used");
    }
    if (new_scope)
        scope_close(k);
    try_resume(k, ts);
}

/* ---- Unreachable ends (6.7) ------------------------------------------------------------- */

/* Whether the end of a checked statement, block or expression is
 * unreachable by the rules of 6.7, which are rules of the written
 * program: a jump, a call of a `never` function that is always
 * evaluated, a `while (true)` with no `break` out of it, and the blocks,
 * `if`s and `match`es whose every path ends so. It gives the type of a
 * `match` arm's block body that ends in no expression (5.12). */
static bool end_unreachable(Checker *k, NodeId s);

typedef struct EndWalk {
    Checker *k;
    NodeId loop;        /* find_break: the loop looked for */
    bool found;
} EndWalk;

static void never_child(void *ctx, NodeId child)
{
    EndWalk *w = ctx;
    if (!w->found && child && end_unreachable(w->k, child))
        w->found = true;
}

static void break_child(void *ctx, NodeId child)
{
    EndWalk *w = ctx;
    if (w->found || !child)
        return;
    const Node *n = ast_node(w->k->ast, child);
    if (n->kind == N_FN_LIT)
        return;
    if (n->kind == N_BREAK && w->k->t->res[child].id == w->loop) {
        w->found = true;
        return;
    }
    ast_children(w->k->ast, child, break_child, w);
}

static bool end_unreachable(Checker *k, NodeId s)
{
    if (!s || stack_deep())
        return false;
    const Node *n = ast_node(k->ast, s);
    switch (n->kind) {
    case N_RETURN: case N_FAIL: case N_BREAK: case N_CONTINUE:
        return true;
    case N_BLOCK:
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
            if (end_unreachable(k, ast_list(k->ast, n->a)[i]))
                return true;
        return end_unreachable(k, n->b);
    case N_UNSAFE_STMT: case N_UNSAFE_EXPR: case N_EXPR_STMT: case N_PAREN:
        return end_unreachable(k, n->a);
    case N_BINDING:
        return end_unreachable(k, n->c);
    case N_ASSIGN:
        return end_unreachable(k, n->a) || end_unreachable(k, n->b);
    case N_IF_STMT:
        if (!n->b || !end_unreachable(k, n->b))
            return false;
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
            if (!end_unreachable(k, ast_node(k->ast, ast_list(k->ast, n->a)[i])->b))
                return false;
        return true;
    case N_MATCH_STMT:
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
            if (!end_unreachable(k, ast_node(k->ast, ast_list(k->ast, n->b)[i])->c))
                return false;
        return true;
    case N_WHILE: {
        const Node *cn = ast_node(k->ast, n->a);
        while (cn->kind == N_PAREN)
            cn = ast_node(k->ast, cn->a);
        if (cn->kind != N_BOOL_LIT || !cn->op)
            return false;
        EndWalk w = { .k = k, .loop = s };
        ast_children(k->ast, s, break_child, &w);
        return !w.found;
    }
    /* Statements after which the end is reachable, and expressions whose
     * parts are not always evaluated. */
    case N_FOR: case N_SELECT: case N_SCOPE: case N_PARALLEL: case N_DEFER: case N_ERRDEFER: case N_ASSERT: case N_STATIC_ASSERT: case N_ASM:
    case N_FN_LIT: case N_BLOCK_ARG: case N_CHAIN:
        return false;
    case N_COALESCE: case N_CATCH: case N_MATCH_EXPR:
        return end_unreachable(k, n->a);
    case N_IF_EXPR: {
        const Node *an = ast_node(k->ast, ast_list(k->ast, n->a)[0]);
        return end_unreachable(k, an->flags & NF_LET ? an->c : an->a);
    }
    case N_BINARY:
        if (n->op == BOP_AND || n->op == BOP_OR)
            return end_unreachable(k, n->a);
        break;
    case N_CALL:
        if (find_type(k, k->t->type[s]) == TY_NEVER)
            return true;
        break;
    default:
        break;
    }
    EndWalk w = { .k = k };
    ast_children(k->ast, s, never_child, &w);
    return w.found;
}

/* A block with a value: the block of an `unsafe` expression (6.10), or
 * the block body of an arm of a `match` expression (`arm`), which without
 * a final expression has type `never` when its end is unreachable and
 * `void` otherwise (5.12). */
TypeId check_value_block(Checker *k, NodeId block, TypeId expected, bool arm)
{
    const Node *n = ast_node(k->ast, block);
    if (n->kind != N_BLOCK)
        return check_expr(k, block, expected);
    TrySave ts = try_suspend(k);
    scope_open(k);
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->a); i++)
        check_stmt(k, ast_list(k->ast, n->a)[i]);
    TypeId t = TY_VOID;
    if (n->b)
        t = check_expr(k, n->b, expected);
    else if (arm && end_unreachable(k, block))
        t = TY_NEVER;
    scope_close(k);
    try_resume(k, ts);
    set_type(k, block, t);
    return t;
}

/* ---- Function bodies ------------------------------------------------------------------------ */

/* A `once let` (4.6): its type, which must be storable in a module and
 * reachable from every task, and its initializer, checked as a body of
 * its own that computes the value on first read. Whether the initializer
 * is pure, which decides whether pure code may read the variable (14.1),
 * is noted in decl_bad. Each is checked once: a read from pure code checks
 * it early, and a read in its own initializer, directly or through other
 * `once let`s, finds it running and adds nothing. */
void check_once_let(Compiler *c, DeclId d)
{
    struct CheckState *cs = c->check;
    if (cs->decl_eval[d] != DE_TODO)
        return;
    if (cs->eval_depth >= MAX_EVAL_DEPTH) {
        /* Not decided: pure readers see an impure initializer. */
        cs->decl_bad[d] = true;
        return;
    }
    cs->decl_eval[d] = DE_RUNNING;
    cs->eval_depth++;
    program_resolve_decl(c, d);
    Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    NodeId init = ast_node(ast, dp->node)->c;
    TypeId t = dp->type;
    if (t != TY_ERROR && type_po_bad(c, t, false)) {
        storage_error(c, ast, dp->node, dp->name, t);
        t = TY_ERROR;
    } else if (t != TY_ERROR && type_class(c, t) == TC_OWNED) {
        diag_at(c, ast, dp->node, "once-let-type",
                "the type of a `once let` must not be owned: `%s` is", type_name(c, t));
        t = TY_ERROR;
    }
    if (!init) {
        not_implemented(c, ast, dp->node, "a `once let` without an initializer");
        t = TY_ERROR;
    }
    if (t != TY_ERROR && dp->whole)
        not_implemented(c, ast, dp->node, "a tuple `once let`");
    else if (t != TY_ERROR) {
        Checker k;
        checker_init(&k, c, dp->file, d);
        CheckedBody *b = arena_alloc(&c->arena, sizeof *b);
        b->fn = d;
        b->file = dp->file;
        b->node_type = k.t->type;
        b->node_coerce = k.t->coerce;
        b->node_res = k.t->res;
        b->node_const = k.t->konst;
        b->node_flags = k.t->flags;
        b->ret = t;
        k.body = b;
        k.ret = t;
        scope_open(&k);
        check_expect(&k, init, t);
        scope_close(&k);
        checker_finish(&k);
        cs->decl_bad[d] = k.impure_seen;
        c->check->result->bodies[d] = b;
    } else {
        cs->decl_bad[d] = true;
    }
    cs->eval_depth--;
    cs->decl_eval[d] = DE_DONE;
}

static CheckedBody *check_body_(Compiler *c, DeclId fn, const TypeId *args, TypeId targs);

/* The instances a body that is no instance makes are those of its uses,
 * not of an instance being checked (8.4). */
CheckedBody *check_body(Compiler *c, DeclId fn, const TypeId *args, TypeId targs)
{
    uint32_t cur = c->prog->igraph.cur;
    if (!args)
        c->prog->igraph.cur = 0;
    CheckedBody *b = check_body_(c, fn, args, targs);
    c->prog->igraph.cur = cur;
    return b;
}

static CheckedBody *check_body_(Compiler *c, DeclId fn, const TypeId *args, TypeId targs)
{
    Decl *dp = decl_get(c, fn);
    const Ast *ast = file_ast(c, dp->file);
    const Node *fnode = ast_node(ast, dp->node);
    uint32_t nt = dp->ntparams;
    Checker k;
    checker_init(&k, c, dp->file, fn);
    /* An instance: of a generic function, or a kernel function's
     * specialization, whose arguments end with its closures (12.2). */
    uint32_t nall = args ? type_list_len(c, targs) : 0;
    if (nt || args) {
        k.generic = fn;
        k.subst = args;
        if (args)
            k.t = instance_tables(c, fn);
    }
    if (args) {
        k.inst_args = args;
        k.ninst_args = nall;
        k.closargs = args + (nall > nt ? nt : nall);
        k.nclosargs = nall > nt ? nall - nt : 0;
    }
    /* The standard library is trusted to be what it declares (B, std
     * 3): a body in std is not checked as hermetic code, so a `pure`
     * `seq.from` may build its list with any method of `List`. */
    k.pure = nf_purity(fnode->flags) != PUR_NONE && !file_in_std(c, dp->file);
    CheckedBody *b = arena_alloc(&c->arena, sizeof *b);
    b->fn = fn;
    b->file = dp->file;
    b->node_type = k.t->type;
    b->node_coerce = k.t->coerce;
    b->node_res = k.t->res;
    b->node_const = k.t->konst;
    b->node_flags = k.t->flags;
    k.body = b;
    k.ret = args ? type_subst(c, dp->base, fn, args, nt) : dp->base;
    if (args) {
        b->targs = targs;
        b->args = args;
        b->ntargs = nall;
    }
    b->ret = k.ret;
    /* The body of an `unsafe fn` is an unsafe context (13.1). */
    if (fnode->flags & NF_UNSAFE)
        k.unsafe_depth = 1;
    scope_open(&k);
    for (uint32_t i = 0; i < dp->count; i++) {
        Param *p = decl_param(c, fn, i);
        bool mut = p->mode == PM_MUT || p->mode == PM_OUT;
        TypeId pt = args ? type_subst(c, p->type, fn, args, nt) : p->type;
        /* A `mut` parameter of a `pure fn` is reported once, at
         * resolution (program.c); `move` parameters, and a hermetic
         * function's `mut` ones, may be of any type (14.1). */
        /* A `move` parameter and a `move self` receiver are owned by the
         * callee, so they are mutable bindings (4.2, 4.3). */
        uint32_t l = add_local(&k, p->name, pt, p->node, mut ? LK_MUT_PARAM : LK_VALUE,
                               mut || p->mode == PM_MOVE);
        b->locals.items[l].is_param = true;
        b->locals.items[l].is_out_param = p->mode == PM_OUT;
        b->locals.items[l].lexical_ref = type_kind(c, pt) == TY_BORROW;
        b->locals.items[l].param_index = i;
        k.t->res[p->node] = (Res){ RES_LOCAL, l, 0 };
        if (p->is_self)
            k.self_local = l + 1;
        else
            declare(&k, p->name, l, p->node);
    }
    check_block(&k, fnode->b, false);
    /* An error that `main` returns is printed by its type's `format`
     * (9.11), which a generic type instantiates. */
    if (fn == c->prog->main && type_kind(c, k.ret) == TY_ERRUNION && !nt)
        need_format(&k, dp->node, type_err(c, k.ret), 0);
    scope_close(&k);
    checker_finish(&k);
    if (c->dump && !c->check->gen_quiet)
        type_dump_body(&k);
    if (args)
        instance_tables_done(&k, b);
    /* A generic function is lowered only in its instantiations. */
    if (!args)
        c->check->result->bodies[fn] = nt ? NULL : b;
    if (!args && nt && b) {
        struct CheckState *cs = c->check;
        vec_push(&c->arena, &cs->gen_bodies, b);
        u32map_put(&c->arena, &cs->gen_at, fn, cs->gen_bodies.len);
        if (!cs->gen_quiet)
            vec_push(&c->arena, &c->check->result->generics, b);
    }
    return b;
}
