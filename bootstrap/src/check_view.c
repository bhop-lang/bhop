/* The type checker: N-dimensional views (spec 3.6, 5.7). See
 * check_internal.h and bootstrap/DESIGN.md section 5.7.
 *
 * A view `[,]T` is made by `reshape`, `reshape_col_major` or `strided` of
 * a slice, an array or a List, or by converting a nested array (3.10). It
 * is indexed with one position per dimension, gives blocks and row or
 * column slices, and has the methods of 3.6 (builtin.c's table, checked
 * by check_table_method). The calls that create views, and their element
 * places, are checked here; lowering turns them into
 * KR_VIEW operations (lower.c). */
#include "check_internal.h"

static TypeId bad(Checker *k, NodeId e)
{
    return set_type(k, e, TY_ERROR);
}

static const char *sym(Checker *k, Sym s)
{
    return sym_text(&k->c->names, s);
}

uint32_t nested_array_rank(Compiler *c, TypeId t, TypeId *elem)
{
    uint32_t r = 0;
    while (type_kind(c, t) == TY_ARRAY && !(type_get(c, t)->flags & TYF_PLEN)) {
        t = type_elem(c, t);
        r++;
    }
    if (elem)
        *elem = t;
    return r;
}

/* The element type of what `reshape` and its kin view: a slice, an array
 * or a List (not a StringBuilder's bytes); 0 for anything else. */
static TypeId view_source_elem(Checker *k, TypeId bt, bool *mut)
{
    Compiler *c = k->c;
    bool sb = false;
    *mut = false;
    switch (type_kind(c, bt)) {
    case TY_SLICE:
        *mut = (type_get(c, bt)->flags & TYF_MUT) != 0;
        return type_elem(c, bt);
    case TY_ARRAY:
        return type_elem(c, bt);
    default: {
        TypeId se = std_seq_elem(c, bt, &sb);
        return se && !sb ? se : 0;
    }
    }
}

bool is_view_maker(Checker *k, NodeId call)
{
    const Node *n = ast_node(k->ast, call);
    if (n->kind != N_CALL || ast_node(k->ast, n->a)->kind != N_MEMBER)
        return false;
    Res r = k->t->res[n->a];
    return r.kind == RES_BUILTIN_METHOD
           && (r.id == BM_RESHAPE || r.id == BM_RESHAPE_COL || r.id == BM_STRIDED);
}

/* The extents or strides argument of `strided`: a tuple of `rank`
 * usizes; rank 0 takes it from the argument. Element errors do not erase
 * a known rank needed for the next operand and the view's result type. */
static uint32_t check_usize_tuple(Checker *k, NodeId a, uint32_t rank)
{
    Compiler *c = k->c;
    const Node *an = ast_node(k->ast, a);
    if (!rank) {
        if (an->kind == N_TUPLE) {
            rank = ast_list_len(k->ast, an->a);
        } else {
            TypeId t = find_type(k, check_expr(k, a, TY_NONE));
            if (t == TY_ERROR) {
                return 0;
            }
            rank = type_kind(c, t) == TY_TUPLE ? type_list_len(c, t) : 0;
            if (rank < 2) {
                kerr(k, a, "type-mismatch", "expected a tuple of at least 2 `usize` values, found `%s`", tname(k, t));
                return 0;
            }
            TypeId *u = arena_alloc(&c->arena, (size_t)rank * sizeof *u);
            for (uint32_t i = 0; i < rank; i++) u[i] = TY_USIZE;
            if (!coerce_to(k, a, t, type_tuple(c, u, rank))) {
                kerr(k, a, "type-mismatch", "expected a tuple of at least 2 `usize` values, found `%s`", tname(k, t));
            }
            return rank;
        }
        if (rank < 2) {
            check_expr(k, a, TY_NONE);
            kerr(k, a, "type-mismatch", "a view has at least 2 dimensions: give at least 2 extents");
            return 0;
        }
    }
    TypeId *u = arena_alloc(&c->arena, (size_t)rank * sizeof *u);
    for (uint32_t i = 0; i < rank; i++) u[i] = TY_USIZE;
    check_expect(k, a, type_tuple(c, u, rank));
    return rank;
}

/* Marker recovery checks the operand with the parameter's conversion,
 * without treating the erroneous marker as a place requirement (4.2). */
static NodeId view_operand(Checker *k, NodeId a)
{
    const Node *n = ast_node(k->ast, a);
    return n->kind == N_MUT_ARG ? n->a : a;
}

TypeId check_view_maker(Checker *k, NodeId e, NodeId callee, TypeId bt, TypeId expected, NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *cn = ast_node(k->ast, callee);
    const char *name = sym(k, cn->b);
    BuiltinMethod bm = strcmp(name, "reshape") == 0 ? BM_RESHAPE
                     : strcmp(name, "reshape_col_major") == 0 ? BM_RESHAPE_COL
                     : strcmp(name, "strided") == 0 ? BM_STRIDED : BM_NONE;
    bool mut;
    TypeId et = view_source_elem(k, bt, &mut);
    if (!bm || !et)
        return 0;
    k->t->res[n->a] = (Res){ RES_BUILTIN_METHOD, bm, 0 };
    uint32_t na = ast_list_len(k->ast, n->b);
    const NodeId *args = ast_list(k->ast, n->b);
    if (targs_at)
        kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", name);
    for (uint32_t i = 0; i < na; i++)
        if (ast_node(k->ast, args[i])->kind == N_MUT_ARG) {
            kerr(k, args[i], "unexpected-mut-marker", "`%s` takes no `mut` arguments", name);
        }
    uint32_t rank = 0;
    if (bm == BM_STRIDED) {
        if (na)
            rank = check_usize_tuple(k, view_operand(k, args[0]), 0);
        if (na > 1) {
            if (rank)
                check_usize_tuple(k, view_operand(k, args[1]), rank);
            else
                check_expr(k, view_operand(k, args[1]), TY_NONE);
        }
        for (uint32_t i = 2; i < na; i++)
            check_expr(k, view_operand(k, args[i]), TY_NONE);
        if (na != 2) {
            kerr(k, e, "type-mismatch", "`strided` takes the extents and the strides, two tuples");
            return bad(k, e);
        }
        if (!rank)
            return bad(k, e);
    } else {
        for (uint32_t i = 0; i < na; i++)
            check_expect(k, view_operand(k, args[i]), TY_USIZE);
        if (na < 2) {
            kerr(k, e, "type-mismatch", "a view has at least 2 dimensions: `%s` takes at least 2 extents", name);
            return bad(k, e);
        }
        rank = na;
    }
    /* Read-only whatever its source: `mut` written on it makes it
     * mutable when the source is (3.6, check_arg). */
    (void)expected;
    (void)mut;
    return set_type(k, e, type_view(c, et, rank, false));
}

/* `v[i, j]`, `v[r0, r1]`, `v[i, ..]` (5.7). */
TypeId check_view_index(Checker *k, NodeId e, TypeId bt)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const NodeId *args = ast_list(k->ast, n->b);
    uint32_t ranges = 0;
    for (uint32_t i = 0; i < na; i++) {
        const Node *an = ast_node(k->ast, args[i]);
        if (an->kind == N_RANGE) {
            ranges++;
            if (an->a)
                check_index_expr(k, an->a);
            if (an->b)
                check_index_expr(k, an->b);
        } else {
            check_index_expr(k, args[i]);
        }
    }
    uint32_t rank = (uint32_t)type_get(c, bt)->n;
    if (na != rank || (ranges != 0 && ranges != 1 && ranges != rank)) {
        if (na != rank)
            kerr(k, e, "index-arity", "`%s` takes %u indices, one per dimension", tname(k, bt), rank);
        else
            kerr(k, e, "index-arity", "`%s` takes indices, a range in every position, or one range",
                 tname(k, bt));
        return bad(k, e);
    }
    TypeId et = type_elem(c, bt);
    if (ranges == rank)
        return set_type(k, e, type_view(c, et, rank, false));
    if (ranges == 1)
        return set_type(k, e, type_slice(c, et, false));
    return set_type(k, e, et);
}
