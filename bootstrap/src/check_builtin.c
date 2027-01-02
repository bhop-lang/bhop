/* Type checking of builtin calls, intrinsics, builtin methods, and GPU tile builtins. */
#include "check_internal.h"

#include <limits.h>

static const char *sym(Checker *k, Sym s)
{
    return sym_text(&k->c->names, s);
}

static TypeId bad(Checker *k, NodeId e)
{
    return set_type(k, e, TY_ERROR);
}

/* The element type of `builtin.Buf[T]` argument a (std only), or TY_ERROR. */
static TypeId buf_arg(Checker *k, NodeId a)
{
    TypeId t = find_type(k, check_expr(k, a, TY_NONE));
    note_value_use(k, a, MU_BORROW);
    if (t == TY_ERROR)
        return TY_ERROR;
    if (type_kind(k->c, t) != TY_BUF) {
        kerr(k, a, "type-mismatch", "expected a `builtin.Buf[T]`, found `%s`", tname(k, t));
        return TY_ERROR;
    }
    return type_elem(k->c, t);
}


/* The std-only builtins of DESIGN.md 5.6: raw buffers for the prelude's
 * containers, and the strings they need. */
static TypeId check_std_builtin(Checker *k, NodeId e, Builtin b, const uint32_t *args, uint32_t na)
{
    Compiler *c = k->c;
    static const uint8_t arity[] = {
        [BI_BUF_REALLOC] = 3, [BI_BUF_FREE] = 1, [BI_BUF_READ] = 2, [BI_BUF_WRITE] = 3,
        [BI_BUF_MOVE] = 4, [BI_BUF_DROP] = 2, [BI_BUF_NEEDS_DROP] = 1, [BI_BUF_IS_NULL] = 1, [BI_BUF_ADDR] = 1, [BI_BUF_SLICE] = 2, [BI_BUF_SLICE_MUT] = 2,
        [BI_STR_BYTES] = 1, [BI_STR_TAKE_BYTES] = 1, [BI_FMT_STR] = 2, [BI_FMT_APPEND] = 3,
        [BI_BUF_WRITE_ARRAY] = 3, [BI_BUF_CLONE_FROM] = 3, [BI_CASE_MAP] = 2,
    };
    if (b == BI_FMT_STR && na >= 1) {
        /* `fmt_str(fmt, args...)`: the arguments of a `..dyn Format`
         * pack, or one spread passing a pack on (4.2). */
        TypeId dt = type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false);
        check_expect(k, args[0], TY_STR);
        note_value_use(k, args[0], MU_BORROW);
        for (uint32_t i = 1; i < na; i++) {
            const Node *an = ast_node(k->ast, args[i]);
            if (is_spread(k, args[i]) && na == 2) {
                check_expect(k, an->b, type_slice(c, dt, false));
                set_type(k, args[i], type_slice(c, dt, false));
            } else {
                check_expect(k, args[i], dt);
            }
            note_value_use(k, args[i], MU_BORROW);
        }
        return set_type(k, e, TY_STR);
    }
    if (na != arity[b]) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, args[i], TY_NONE);
        kerr(k, e, "type-mismatch", "this builtin takes %u arguments", arity[b]);
        return bad(k, e);
    }
    switch (b) {
    case BI_STR_BYTES:
        check_expect(k, args[0], TY_STR);
        note_value_use(k, args[0], MU_BORROW);
        return set_type(k, e, type_slice(c, TY_U8, false));
    case BI_FMT_STR:
        check_expect(k, args[0], TY_STR);
        check_expect(k, args[1], type_slice(c, type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false), false));
        note_value_use(k, args[0], MU_BORROW);
        note_value_use(k, args[1], MU_BORROW);
        return set_type(k, e, TY_STR);
    case BI_STR_TAKE_BYTES: case BI_FMT_APPEND: {
        bool take = b == BI_STR_TAKE_BYTES;
        if (take && k->unsafe_depth == 0)
            kerr(k, e, "unsafe-required", "`str_take_bytes` requires `unsafe`, including in std");
        /* Both operations modify a List[u8] through its fields. */
        if (ast_node(k->ast, args[0])->kind != N_MUT_ARG) {
            check_expr(k, args[0], TY_NONE);
            kerr(k, args[0], "missing-mut-marker", "this builtin takes a place marked `mut`");
            return bad(k, e);
        }
        NodeId inner = ast_node(k->ast, args[0])->a;
        note_value_use(k, inner, MU_BORROW);
        TypeId t = find_type(k, check_expr(k, inner, TY_NONE));
        set_type(k, args[0], t);
        bool sb = false;
        if (t != TY_ERROR && (std_seq_elem(c, t, &sb) != TY_U8 || sb))
            kerr(k, inner, "type-mismatch", "expected a `List[u8]`, found `%s`", tname(k, t));
        else if (t != TY_ERROR && place_status(k, inner, NULL) != PS_MUTABLE)
            kerr(k, args[0], "mut-of-immutable", "cannot borrow an immutable value as mutable");
        if (take)
            return set_type(k, e, TY_STR);
        check_expect(k, args[1], TY_STR);
        check_expect(k, args[2], type_slice(c, type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false), false));
        note_value_use(k, args[1], MU_BORROW);
        note_value_use(k, args[2], MU_BORROW);
        return set_type(k, e, TY_VOID);
    }
    case BI_CASE_MAP:
        check_expect(k, args[0], TY_CHAR);
        check_expect(k, args[1], TY_BOOL);
        return set_type(k, e, TY_U64);
    default:
        break;
    }
    TypeId et = buf_arg(k, args[0]);
    TypeId rt = TY_VOID;
    switch (b) {
    case BI_BUF_REALLOC:
        check_expect(k, args[1], TY_I64);
        check_expect(k, args[2], TY_I64);
        rt = et == TY_ERROR ? TY_ERROR : type_buf(c, et);
        break;
    case BI_BUF_READ:
        check_expect(k, args[1], TY_I64);
        rt = et;
        break;
    case BI_BUF_WRITE:
        check_expect(k, args[1], TY_I64);
        if (et != TY_ERROR)
            check_expect(k, args[2], et);
        else
            check_expr(k, args[2], TY_NONE);
        note_move(k, args[2], false);
        break;
    case BI_BUF_MOVE:
        for (uint32_t i = 1; i < 4; i++)
            check_expect(k, args[i], TY_I64);
        break;
    case BI_BUF_WRITE_ARRAY: {
        check_expect(k, args[1], TY_I64);
        TypeId at = find_type(k, check_expr(k, args[2], TY_NONE));
        note_move(k, args[2], false);
        if (at != TY_ERROR && et != TY_ERROR
            && (type_kind(c, at) != TY_ARRAY || !unify(k, type_elem(c, at), et)))
            kerr(k, args[2], "type-mismatch", "expected an array of `%s`, found `%s`", tname(k, et), tname(k, at));
        break;
    }
    case BI_BUF_CLONE_FROM:
        /* Lowering clones each element as `x.clone()` would, so the
         * methods it calls are needed (need_clone). */
        check_expect(k, args[1], TY_I64);
        if (et != TY_ERROR) {
            check_expect(k, args[2], type_slice(c, et, false));
            TypeId z = zonk(k, et, 0);
            TypeKind zk = type_kind(c, z);
            if (zk == TY_STRUCT || zk == TY_ENUM || zk == TY_UNION || zk == TY_DISTINCT) {
                need_method(k, e, z, intern(&c->names, "clone", 5));
            } else {
                U32Map seen = { 0 };
                need_clone(k, e, z, 0, &seen);
            }
        } else {
            check_expr(k, args[2], TY_NONE);
        }
        note_value_use(k, args[2], MU_BORROW);
        break;
    case BI_BUF_DROP:
        check_expect(k, args[1], TY_I64);
        break;
    case BI_BUF_NEEDS_DROP: case BI_BUF_IS_NULL:
        rt = TY_BOOL;
        break;
    case BI_BUF_ADDR:
        rt = TY_USIZE;
        break;
    case BI_BUF_SLICE: case BI_BUF_SLICE_MUT:
        check_expect(k, args[1], TY_I64);
        rt = et == TY_ERROR ? TY_ERROR : type_slice(c, et, b == BI_BUF_SLICE_MUT);
        break;
    default:
        break;
    }
    if (rt == TY_ERROR)
        return bad(k, e);
    return set_type(k, e, rt);
}

/* `share(v)` (7.7): v moves in as the `move` argument of a
 * `[T: Send + Storable]` parameter. An expected `shared T` (through `?`
 * and `!`) gives v the expected type T; an expected `shared dyn I` gives
 * none, and the result converts after. */
static TypeId check_share(Checker *k, NodeId e, const uint32_t *args, uint32_t na, TypeId expected)
{
    Compiler *c = k->c;
    if (na != 1 || ast_node(k->ast, args[0])->kind == N_MUT_ARG) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                       TY_NONE);
        kerr(k, e, "type-mismatch", "`share` takes one value");
        return bad(k, e);
    }
    TypeId want = expected ? find_type(k, expected) : TY_NONE;
    for (int i = 0; i < 8 && want && (type_kind(c, want) == TY_OPTIONAL || type_kind(c, want) == TY_ERRUNION); i++)
        want = find_type(k, type_elem(c, want));
    TypeId target = 0;
    if (want && type_kind(c, want) == TY_SHARED && type_kind(c, find_type(k, type_elem(c, want))) != TY_DYN)
        target = find_type(k, type_elem(c, want));
    TypeId t = target ? check_expect(k, args[0], target) : check_expr(k, args[0], TY_NONE);
    t = find_type(k, t);
    if (t == TY_ERROR)
        return bad(k, e);
    if (t == TY_NEVER) {
        kerr(k, args[0], "type-mismatch", "`share` takes a value");
        return bad(k, e);
    }
    default_var_of(k, t, 0);
    t = find_type(k, t);
    if (!type_has_var(k, t)) {
        TypeId z = zonk(k, t, 0);
        if (!satisfies(c, vis_file(k), z, type_iface(c, 0, PI_STORABLE, NULL, 0))
            || type_kind(c, z) == TY_FORMATTER) {
            kerr(k, args[0], "constraint-not-satisfied",
                 "`share` takes a value that may be stored in an object, and `%s` is not `Storable`",
                 tname(k, t));
            return bad(k, e);
        }
    }
    if (type_has_var(k, t))
        vec_push(&c->arena, &k->deferred, ((Deferred){ DF_SHARE_SEND, args[0], t }));
    if (!type_has_var(k, t) && !type_sendable(c, zonk(k, t, 0))) {
        kerr(k, args[0], "shared-value-not-sendable",
             "`share` requires task-free `Send` data; `%s` may contain controller authority", tname(k, t));
        return bad(k, e);
    }
    note_move(k, args[0], false);
    return set_type(k, e, type_shared(c, t));
}

/* The raw pointer builtins of 13.1: `ptr_of(&x)`, `ptr_to_int(p)`, and,
 * with targ their type argument, `int_to_ptr[T](n)`, `ptr_cast[U](p)`
 * and `bitcast[T](x)`. All need `unsafe`. */
TypeId check_ptr_builtin(Checker *k, NodeId e, Builtin b, TypeId targ)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const uint32_t *args = ast_list(k->ast, n->b);
    static const char *const names[] = { "ptr_of", "ptr_to_int", "int_to_ptr", "ptr_cast", "bitcast" };
    const char *name = names[b - BI_PTR_OF];
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, targ };
    bool typed = b == BI_INT_TO_PTR || b == BI_PTR_CAST || b == BI_BITCAST;
    if (typed && !targ) {
        /* The target is written at every call; the source is the
         * argument's type (13.1, 8.2). */
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                       TY_NONE);
        kerr(k, n->a, "type-argument-count", "`%s` takes one type argument, its target: `%s[T](x)`", name, name);
        return bad(k, e);
    }
    if (na != 1 || (!typed && targ)) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                       TY_NONE);
        kerr(k, e, "type-mismatch", typed ? "`%s` takes one type argument and one argument"
                                          : "`%s` takes one argument", name);
        return bad(k, e);
    }
    if (k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "`%s` requires `unsafe`", name);
    if (targ == TY_ERROR) {
        check_expr(k, args[0], TY_NONE);
        return bad(k, e);
    }
    NodeId a = args[0];
    switch (b) {
    case BI_PTR_OF: {
        /* `ptr_of(x)` is a `*const T`, `ptr_of(mut x)` of a mutable place
         * a `*T` (13.1). */
        bool mut = ast_node(k->ast, a)->kind == N_MUT_ARG;
        NodeId x = mut ? ast_node(k->ast, a)->a : a;
        TypeId t = find_type(k, check_expr(k, x, TY_NONE));
        if (t == TY_ERROR)
            return bad(k, e);
        if (mut) {
            set_type(k, a, t);
            if (place_status(k, x, NULL) != PS_MUTABLE)
                kerr(k, a, immutable_slug(k, x, "mut-of-immutable"), "`ptr_of(mut x)` needs a mutable place");
        }
        note_value_use(k, x, MU_BORROW);
        if (type_has_var(k, t)) {
            kerr(k, a, "cannot-infer-type", "the type of this value is not known here");
            return bad(k, e);
        }
        return set_type(k, e, type_ptr(c, zonk(k, t, 0), !mut));
    }
    case BI_PTR_TO_INT: case BI_PTR_CAST: {
        TypeId t = find_type(k, check_expr(k, a, TY_NONE));
        if (t == TY_ERROR)
            return bad(k, e);
        if (type_kind(c, t) != TY_PTR) {
            kerr(k, a, "type-mismatch", "`%s` takes a raw pointer, found `%s`", name, tname(k, t));
            return bad(k, e);
        }
        if (b == BI_PTR_TO_INT)
            return set_type(k, e, TY_USIZE);
        return set_type(k, e, type_ptr(c, targ, (type_get(c, t)->flags & TYF_CONST) != 0));
    }
    case BI_INT_TO_PTR:
        check_expect(k, a, TY_USIZE);
        return set_type(k, e, type_ptr(c, targ, false));
    default: {
        /* `bitcast[T](x)`: the bits of a plain value as another plain
         * type of the same size. */
        TypeId t = find_type(k, check_expr(k, a, TY_NONE));
        if (t == TY_ERROR)
            return bad(k, e);
        if (type_has_var(k, t)) {
            unify(k, t, type_is_float(targ) ? TY_F64 : TY_I64);
            t = find_type(k, t);
        }
        t = zonk(k, t, 0);      /* an inferred array length, as in `[N]u8` */
        uint64_t fs, fa, ts, ta;
        if (type_class(c, t) != TC_PLAIN || type_class(c, targ) != TC_PLAIN
            || (type_kind(c, targ) == TY_DISTINCT && decl_get(c, type_decl(c, targ))->is_refinement)
            || !type_layout(c, t, &fs, &fa) || !type_layout(c, targ, &ts, &ta)) {
            kerr(k, e, "type-mismatch", "`bitcast` converts between plain types, not `%s` and `%s`",
                 tname(k, t), tname(k, targ));
            return bad(k, e);
        }
        if (fs != ts) {
            kerr(k, e, "type-mismatch", "`bitcast` needs types of one size: `%s` has %llu bytes and `%s` %llu",
                 tname(k, t), (unsigned long long)fs, tname(k, targ), (unsigned long long)ts);
            return bad(k, e);
        }
        return set_type(k, e, targ);
    }
    }
}

/* `raw_slice(p, n)` and `raw_slice_mut(p, n)` (13.1): the n values of T
 * at p, a `*const T`, `*T` or optional one, as a `[]T` or `[]mut T`, view
 * expressions (3.6). Both need `unsafe`. */
static TypeId check_raw_slice(Checker *k, NodeId e, Builtin b)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const uint32_t *args = ast_list(k->ast, n->b);
    bool mut = b == BI_RAW_SLICE_MUT;
    const char *name = mut ? "raw_slice_mut" : "raw_slice";
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, 0 };
    if (na != 2) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                       TY_NONE);
        kerr(k, e, "type-mismatch", "`%s` takes a pointer and a length", name);
        return bad(k, e);
    }
    if (k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "`%s` requires `unsafe`", name);
    TypeId pt = find_type(k, check_expr(k, args[0], TY_NONE));
    check_expect(k, args[1], TY_I64);
    if (pt == TY_ERROR)
        return bad(k, e);
    TypeId raw = type_kind(c, pt) == TY_OPTIONAL ? type_elem(c, pt) : pt;
    if (type_kind(c, raw) != TY_PTR) {
        kerr(k, args[0], "type-mismatch", "`%s` takes a raw pointer, found `%s`", name, tname(k, pt));
        return bad(k, e);
    }
    if (mut && (type_get(c, raw)->flags & TYF_CONST)) {
        kerr(k, args[0], "type-mismatch", "`raw_slice_mut` writes through its pointer: `%s` is read-only",
             tname(k, pt));
        return bad(k, e);
    }
    TypeId et = type_elem(c, raw);
    if (et == TY_CVOID) {
        kerr(k, args[0], "invalid-operand-type", "a `c_void` has no size: cast the pointer to the element type");
        return bad(k, e);
    }
    return set_type(k, e, type_slice(c, et, mut));
}

/* The conversions between `shared` handles and raw pointers of 13.6,
 * with targ the type argument of `shared_from_raw[T]` and
 * `shared_peek_raw[T]` (0 when it is left out: T is the pointer's
 * target). All need `unsafe`; none is pure, since each changes counts
 * that C holds. */
TypeId check_raw_ref_builtin(Checker *k, NodeId e, Builtin b, TypeId targ)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const uint32_t *args = ast_list(k->ast, n->b);
    const char *name = b == BI_SHARED_INTO_RAW ? "shared_into_raw"
                       : b == BI_SHARED_FROM_RAW ? "shared_from_raw" : "shared_peek_raw";
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, targ };
    bool typed = true;
    if (na != 1) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                       TY_NONE);
        kerr(k, e, "type-mismatch", "`%s` takes one argument%s", name, typed ? " and at most one type argument" : "");
        return bad(k, e);
    }
    if (k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "`%s` requires `unsafe`", name);
    purity_call(k, e, 0);
    NodeId a = args[0];
    if (targ == TY_ERROR) {
        check_expr(k, a, TY_NONE);
        return bad(k, e);
    }
    if (targ && b == BI_SHARED_INTO_RAW) {
        /* `shared_into_raw[T](s: move shared T) *const T`. */
        if (type_shared_indirect(c, type_shared(c, targ))) {
            check_expr(k, a, TY_NONE);
            kerr(k, e, "type-mismatch", "`%s` takes a `shared T` of a value type", name);
            return bad(k, e);
        }
        check_expect(k, a, type_shared(c, targ));
        return set_type(k, e, type_ptr(c, targ, true));
    }
    if (targ) {
        /* `shared_from_raw[T](p: *const T)`. */
        check_expect(k, a, type_ptr(c, targ, true));
        return set_type(k, e, type_shared(c, targ));
    }
    TypeId t = find_type(k, check_expr(k, a, TY_NONE));
    if (t == TY_ERROR)
        return bad(k, e);
    const Type *ty = type_get(c, t);
    if (b == BI_SHARED_INTO_RAW) {
        TypeId target = ty->kind == TY_SHARED ? find_type(k, ty->a) : 0;
        if (!target || type_shared_indirect(c, t)) {
            kerr(k, a, "type-mismatch", "`%s` takes a `shared T`, found `%s`", name, tname(k, t));
            return bad(k, e);
        }
        return set_type(k, e, type_ptr(c, target, true));
    }
    /* `shared_peek_raw(p)` and `shared_from_raw(p)` without a type
     * argument: T is p's target. */
    if (ty->kind != TY_PTR || ty->a == TY_CVOID) {
        kerr(k, a, "type-mismatch", "`%s` takes a `*const T`, found `%s`", name, tname(k, t));
        return bad(k, e);
    }
    return set_type(k, e, type_shared(c, ty->a));
}

TypeId check_builtin_call(Checker *k, NodeId e, Builtin b, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const uint32_t *args = ast_list(k->ast, n->b);
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, 0 };
    switch (b) {
    case BI_FROM_UTF8_UNCHECKED:
        if (na != 1) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`from_utf8_unchecked` takes one argument");
            return bad(k, e);
        }
        check_expect(k, args[0], type_slice(c, TY_U8, false));
        note_value_use(k, args[0], MU_BORROW);
        purity_call(k, e, NF_PURE);
        if (k->unsafe_depth == 0)
            kerr(k, e, "unsafe-required", "`from_utf8_unchecked` requires `unsafe`");
        return set_type(k, e, TY_STR);
    case BI_KPRINT: {
        purity_call(k, e, 0);           /* I/O (14.1) */
        if (na == 0 || ast_node(k->ast, args[0])->kind != N_STRING_LIT
            || ast_node(k->ast, args[0])->op != SK_PLAIN) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`kprint` takes a string literal format");
            return bad(k, e);
        }
        check_expr(k, args[0], TY_STR);
        for (uint32_t i = 1; i < na; i++) {
            NodeId a = args[i];
            if (ast_node(k->ast, a)->kind == N_MUT_ARG) {
                kerr(k, a, "unexpected-mut-marker", "`kprint` takes no `mut` arguments");
                check_expr(k, ast_node(k->ast, a)->a, TY_NONE);
                continue;
            }
            TypeId t = auto_deref(k, a, check_expr(k, a, TY_NONE));
            TypeId f = find_type(k, t);
            note_value_use(k, a, MU_BORROW);
            if (f == TY_VOID || f == TY_NEVER)
                kerr(k, a, "kprint-argument-not-format", "this argument has no value");
            else if (f != TY_ERROR)
                defer(k, DF_KPRINT, e, a);
        }
        uint32_t ph = check_format_args(k, e, args[0], args + 1, na - 1);
        if (ph != UINT32_MAX && ph != na - 1)
            kerr(k, e, "kprint-argument-count", "the format has %u placeholders but %u arguments are given",
                 ph, na - 1);
        return set_type(k, e, TY_VOID);
    }
    case BI_YIELD: case BI_SET_PINNED_LIMIT: {
        uint32_t want = b == BI_SET_PINNED_LIMIT;
        if (na != want) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "this builtin takes %u arguments", want);
            return bad(k, e);
        }
        if (want)
            check_expect(k, args[0], TY_I64);
        purity_call(k, e, 0);
        return set_type(k, e, TY_VOID);
    }
    case BI_ATOMIC_LOAD: case BI_ATOMIC_STORE: case BI_ATOMIC_SWAP:
    case BI_ATOMIC_FETCH_ADD: case BI_ATOMIC_CAS: case BI_ATOMIC_FENCE: {
        uint32_t want = b == BI_ATOMIC_CAS ? 5 : b == BI_ATOMIC_LOAD || b == BI_ATOMIC_FENCE ? 2 : 3;
        if (na != want) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "argument-count", "wrong argument count for atomic intrinsic");
            return bad(k, e);
        }
        if (!k->unsafe_depth)
            kerr(k, e, "unsafe-required", "raw atomic access requires `unsafe`");
        purity_call(k, e, 0);
        TypeId elem = TY_VOID;
        if (b == BI_ATOMIC_FENCE) {
            check_expect(k, args[0], TY_BOOL);
        } else {
            TypeId pt = find_type(k, check_expr(k, args[0], TY_NONE));
            if (type_kind(c, pt) != TY_PTR || (type_get(c, pt)->flags & TYF_CONST)) {
                kerr(k, args[0], "type-mismatch", "expected a writable raw pointer");
                return bad(k, e);
            }
            elem = type_elem(c, pt);
            if (type_kind(c, elem) != TY_PARAM && (!type_is_integer(elem) || elem == TY_I128 || elem == TY_U128)) {
                kerr(k, args[0], "type-mismatch", "expected an integer of at most 64 bits");
                return bad(k, e);
            }
        }
        uint32_t orders = b == BI_ATOMIC_CAS ? 2 : 1;
        for (uint32_t i = 1; i < na; i++)
            check_expect(k, args[i], i < na - orders ? elem : TY_U8);
        return set_type(k, e, b == BI_ATOMIC_STORE ? TY_VOID : elem);
    }
    case BI_EXPECT_BOOL_RAW: {
        if (na != 2) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`expect_bool_raw` takes 2 arguments");
            return bad(k, e);
        }
        check_expect(k, args[0], TY_BOOL);
        check_expect(k, args[1], TY_BOOL);
        return set_type(k, e, TY_BOOL);
    }
    case BI_SELECT_UNPREDICTABLE_RAW: {
        if (na != 3) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`select_unpredictable_raw` takes 3 arguments");
            return bad(k, e);
        }
        check_expect(k, args[0], TY_BOOL);
        TypeId t = check_expr(k, args[1], expected);
        if (t != TY_ERROR)
            check_expect(k, args[2], t);
        else
            check_expr(k, args[2], TY_NONE);
        return set_type(k, e, t);
    }
    case BI_PENDING: case BI_CLOCK_NS: case BI_SLEEP_NS: case BI_IS_CANCELLED: {
        /* The task runtime's entry points (std/time, std/runtime and the
         * prelude's synchronizing types). */
        uint32_t want = b == BI_SLEEP_NS ? 1 : 0;
        if (na != want) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "this builtin takes %u arguments", want);
            return bad(k, e);
        }
        if (b == BI_SLEEP_NS)
            check_expect(k, args[0], TY_I64);
        if (b != BI_PENDING)
            purity_call(k, e, 0);
        return set_type(k, e, b == BI_PENDING ? TY_NEVER : b == BI_CLOCK_NS ? TY_I64
                                  : TY_BOOL);
    }
    case BI_IO_PRINT: case BI_IO_EPRINT: {
        /* `builtin.io_print(fmt, args)`: what `io.print` calls (std/io);
         * `io_eprint` for `io.eprint`. */
        if (na != 2) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`io_print` takes a format and a `[]dyn Format`");
            return bad(k, e);
        }
        purity_call(k, e, 0);
        check_expect(k, args[0], TY_STR);
        check_expect(k, args[1], type_slice(c, type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false), false));
        return set_type(k, e, TY_VOID);
    }
    case BI_FMT_SPEC_PART: {
        /* `builtin.fmt_spec_part(f, i)`: a part of the specification of
         * Formatter f, as a u32 (std/fmt's formatter_spec). */
        if (na != 2) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`fmt_spec_part` takes a `Formatter` and a part");
            return bad(k, e);
        }
        check_expect(k, args[0], TY_FORMATTER);
        check_expect(k, args[1], TY_U32);
        return set_type(k, e, TY_U32);
    }
    case BI_CALLER_PANIC: {
        /* `builtin.caller_panic("kind", msg)` (std only): the kind is a
         * string literal. */
        if (na != 2 || ast_node(k->ast, args[0])->kind != N_STRING_LIT) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`caller_panic` takes a string literal, the kind, and a `str`");
            return bad(k, e);
        }
        check_expect(k, args[0], TY_STR);
        check_expect(k, args[1], TY_STR);
        return set_type(k, e, TY_NEVER);
    }
    case BI_PANIC: {
        /* `fn panic(msg: str) never` (9.10); kernel code passes a
         * literal (12.2). */
        if (na != 1) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`panic` takes one `str`, its message");
            return bad(k, e);
        }
        check_expect(k, args[0], TY_STR);
        return set_type(k, e, TY_NEVER);
    }
    case BI_ALL: case BI_ANY: case BI_BITMASK: case BI_BLEND:
        return simd_builtin(k, e, b);
    case BI_WORKGROUP_ID_X: case BI_WORKGROUP_ID_Y: case BI_WORKGROUP_ID_Z:
    case BI_WORKGROUP_LOCAL_ID_X: case BI_WORKGROUP_LOCAL_ID_Y: case BI_WORKGROUP_LOCAL_ID_Z:
    case BI_WORKGROUP_LOCAL_INDEX:
    case BI_WORKGROUP_SIZE_X: case BI_WORKGROUP_SIZE_Y: case BI_WORKGROUP_SIZE_Z:
    case BI_SUBGROUP_LANE: case BI_SUBGROUP_INDEX: case BI_SUBGROUP_SIZE: case BI_WORKGROUP_SUBGROUP_COUNT: {
        if (!k->fn || !decl_is_kernel(c, k->fn))
            kerr(k, e, "kernel-only-operation", "subgroup and workgroup operations are allowed only inside a `kernel fn`");
        if (na != 0) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "this kernel operation takes 0 arguments");
            return bad(k, e);
        }
        bool is_u32 = b == BI_SUBGROUP_LANE || b == BI_SUBGROUP_INDEX || b == BI_SUBGROUP_SIZE || b == BI_WORKGROUP_SUBGROUP_COUNT;
        return set_type(k, e, is_u32 ? TY_U32 : TY_I64);
    }
    case BI_WORKGROUP_BARRIER:
    case BI_SUBGROUP_BARRIER:
    case BI_WORKGROUP_SUM: case BI_WORKGROUP_MAX: case BI_WORKGROUP_MIN:
    case BI_SUBGROUP_SUM: case BI_SUBGROUP_MAX: case BI_SUBGROUP_MIN:
    case BI_SUBGROUP_BROADCAST: case BI_SUBGROUP_COUNT: case BI_SUBGROUP_PREFIX_COUNT: {
        if (!k->fn || !decl_is_kernel(c, k->fn))
            kerr(k, e, "kernel-only-operation", "subgroup and workgroup operations are allowed only inside a `kernel fn`");
        purity_call(k, e, 0);
        uint32_t want = (b == BI_WORKGROUP_BARRIER || b == BI_SUBGROUP_BARRIER) ? 0u : (b == BI_SUBGROUP_BROADCAST ? 2u : 1u);
        if (na != want) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "this kernel operation takes %u argument%s", want, want == 1 ? "" : "s");
            return bad(k, e);
        }
        if (b == BI_WORKGROUP_BARRIER || b == BI_SUBGROUP_BARRIER)
            return set_type(k, e, TY_VOID);
        for (uint32_t i = 0; i < na; i++) {
            if (ast_node(k->ast, args[i])->kind == N_MUT_ARG) {
                kerr(k, args[i], "unexpected-mut-marker", "this kernel operation takes no `mut` arguments");
                return bad(k, e);
            }
        }
        if (b == BI_SUBGROUP_COUNT || b == BI_SUBGROUP_PREFIX_COUNT) {
            check_expect(k, args[0], TY_BOOL);
            note_value_use(k, args[0], MU_BORROW);
            return set_type(k, e, TY_U32);
        }
        TypeId exp0 = expected ? find_type(k, expected) : TY_NONE;
        if (exp0 != TY_F32 && exp0 != TY_U32 && exp0 != TY_I32
            && !(b == BI_SUBGROUP_SUM && exp0 && type_kind(c, exp0) == TY_VECTOR
                 && type_elem(c, exp0) == TY_F32 && type_get(c, exp0)->n == 4))
            exp0 = TY_NONE;
        TypeId t0 = find_type(k, auto_deref(k, args[0], check_expr(k, args[0], exp0)));
        note_value_use(k, args[0], MU_BORROW);
        if (b == BI_SUBGROUP_BROADCAST) {
            check_expect(k, args[1], TY_U32);
            note_value_use(k, args[1], MU_BORROW);
        }
        bool ok_t = t0 == TY_F32 || t0 == TY_U32 || t0 == TY_I32
                    || (b == BI_SUBGROUP_SUM && t0 && type_kind(c, t0) == TY_VECTOR
                        && type_elem(c, t0) == TY_F32 && type_get(c, t0)->n == 4);
        if (t0 == TY_ERROR)
            return bad(k, e);
        if (!ok_t) {
            kerr(k, args[0], "type-mismatch", "unsupported type `%s` for this kernel collective operation", tname(k, t0));
            return bad(k, e);
        }
        return set_type(k, e, t0);
    }
    case BI_SUBGROUP_MMA: {
        if (!k->fn || !decl_is_kernel(c, k->fn))
            kerr(k, e, "kernel-only-operation", "subgroup and workgroup operations are allowed only inside a `kernel fn`");
        purity_call(k, e, 0);
        if (na != 3) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`subgroup.mma` takes 3 arguments: `(a, b, acc)`");
            return bad(k, e);
        }
        for (uint32_t i = 0; i < 3; i++) {
            if (ast_node(k->ast, args[i])->kind == N_MUT_ARG) {
                kerr(k, args[i], "unexpected-mut-marker", "`subgroup.mma` takes no `mut` arguments");
                return bad(k, e);
            }
        }
        TypeId ta = find_type(k, auto_deref(k, args[0], check_expr(k, args[0], TY_NONE)));
        TypeId tb = find_type(k, auto_deref(k, args[1], check_expr(k, args[1], TY_NONE)));
        TypeId tc = find_type(k, auto_deref(k, args[2], check_expr(k, args[2], expected)));
        note_value_use(k, args[0], MU_BORROW);
        note_value_use(k, args[1], MU_BORROW);
        note_value_use(k, args[2], MU_BORROW);
        if (ta == TY_ERROR || tb == TY_ERROR || tc == TY_ERROR)
            return bad(k, e);
        if (type_kind(c, ta) != TY_TILE || type_kind(c, tb) != TY_TILE || type_kind(c, tc) != TY_TILE) {
            kerr(k, e, "type-mismatch", "`subgroup.mma` arguments must be `tile[T, M, N]` values");
            return bad(k, e);
        }
        uint32_t m = type_tile_rows(c, ta), ka = type_tile_cols(c, ta);
        uint32_t kb = type_tile_rows(c, tb), n_cols = type_tile_cols(c, tb);
        uint32_t mc = type_tile_rows(c, tc), nc = type_tile_cols(c, tc);
        if (ka != kb || m != mc || n_cols != nc) {
            kerr(k, e, "type-mismatch", "incompatible tile shapes for `subgroup.mma`: `%s` * `%s` + `%s`",
                 tname(k, ta), tname(k, tb), tname(k, tc));
            return bad(k, e);
        }
        TypeId ea = type_elem(c, ta), eb = type_elem(c, tb), ec = type_elem(c, tc);
        bool ok_types = (ea == eb) && (((ea == TY_F16 || ea == TY_F32) && ec == TY_F32) || (ea == TY_I8 && ec == TY_I32));
        if (!ok_types) {
            kerr(k, e, "type-mismatch", "unsupported tile element types for `subgroup.mma`: `%s` * `%s` + `%s` (expected `f16*f16->f32`, `f32*f32->f32`, or `i8*i8->i32`)",
                 tname(k, ta), tname(k, tb), tname(k, tc));
            return bad(k, e);
        }
        return set_type(k, e, tc);
    }
    case BI_BUF_REALLOC: case BI_BUF_FREE: case BI_BUF_READ: case BI_BUF_WRITE: case BI_BUF_MOVE:
    case BI_BUF_DROP: case BI_BUF_NEEDS_DROP: case BI_BUF_IS_NULL: case BI_BUF_ADDR: case BI_BUF_SLICE: case BI_BUF_SLICE_MUT: case BI_STR_BYTES:
    case BI_FMT_STR: case BI_FMT_APPEND: case BI_STR_TAKE_BYTES: case BI_BUF_WRITE_ARRAY: case BI_BUF_CLONE_FROM:
    case BI_CASE_MAP:
        return check_std_builtin(k, e, b, args, na);
    case BI_BUF_NULL: {
        /* `builtin.buf_null()`: the null buffer of the expected type. */
        TypeId t = expected ? find_type(k, expected) : TY_NONE;
        if (na != 0 || !t || type_kind(c, t) != TY_BUF) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`buf_null` takes no arguments and needs an expected buffer type");
            return bad(k, e);
        }
        return set_type(k, e, t);
    }
    case BI_TAKE: case BI_REPLACE: {
        /* `take(mut p)` and `replace(mut p, v)` (7.2): move the value out
         * of a mutable place, leaving the zero value or v in it. */
        const char *bn = b == BI_TAKE ? "take" : "replace";
        uint32_t want = b == BI_TAKE ? 1 : 2;
        if (na != want || ast_node(k->ast, args[0])->kind != N_MUT_ARG) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG
                           ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            if (na == want)
                kerr(k, args[0], "missing-mut-marker", "`%s` takes a place marked `mut`", bn);
            else
                kerr(k, e, "type-mismatch", "`%s` takes %u argument%s", bn, want, want == 1 ? "" : "s");
            return bad(k, e);
        }
        NodeId inner = ast_node(k->ast, args[0])->a;
        if (k->contract)
            kerr(k, args[0], "contract-side-effect", "the expression of an `assert` has no side effects: no `mut` arguments");
        note_value_use(k, inner, MU_BORROW);
        TypeId t = check_expr(k, inner, TY_NONE);
        TypeId f = find_type(k, t);
        /* A `&mut T` is passed as its target, which `T` is then (7.3,
         * 8.2 rule 2); a `shared T` or `&T` as itself. */
        if (type_kind(c, f) == TY_BORROW && (type_get(c, f)->flags & TYF_MUT))
            f = t = find_type(k, auto_deref(k, inner, f));
        set_type(k, args[0], t);
        if (f == TY_ERROR) {
            if (na == 2)
                check_expr(k, args[1], TY_NONE);
            return bad(k, e);
        }
        if (type_is_scoped(c, f)) {
            kerr(k, e, "lexical-reference-use", "`%s` cannot be used on a scoped type", bn);
            if (na == 2)
                check_expr(k, args[1], TY_NONE);
            return bad(k, e);
        }
        PlaceStatus ps = place_status(k, inner, NULL);
        if (ps == PS_IMMUTABLE)
            kerr(k, args[0], immutable_slug(k, inner, "mut-of-immutable"), "cannot borrow an immutable value as mutable");
        else if (ps == PS_CALL_RESULT)
            kerr(k, args[0], "assign-to-call-result", "cannot borrow a part of a call result as mutable");
        else if (ps == PS_NOT_PLACE)
            kerr(k, args[0], immutable_slug(k, inner, "mut-of-immutable"), "only a variable can be borrowed as mutable");
        else
            pure_capture_write(k, inner, args[0]);
        /* No zero value is known for a type parameter (7.2), so in a
         * generic definition `take` of T, [2]T or a struct with a field of
         * type T is an error; ?T and List[T] have one whatever T is. */
        if (b == BI_TAKE && type_kind(c, f) != TY_VAR && !has_zero_value(c, f, 0))
            kerr(k, e, "no-zero-value", "`take` leaves the zero value, and `%s` has none%s", tname(k, f),
                 type_is_open(c, f) ? " that is known for every type argument: use `replace`" : "");
        if (b == BI_REPLACE)
            check_expect(k, args[1], t);
        return set_type(k, e, t);
    }
    case BI_SIZEOF: case BI_ALIGNOF: {
        if (na != 1) {
            kerr(k, e, "type-mismatch", "`%s` takes one type", b == BI_SIZEOF ? "sizeof" : "alignof");
            return bad(k, e);
        }
        TypeId t = resolve_local_type(k, args[0]);
        if (t == TY_ERROR)
            return bad(k, e);
        if (type_is_open(c, t)) {
            /* In a generic declaration: known per instantiation (8.4),
             * and not a constant expression (8.2: count_value). */
            set_type(k, e, TY_I64);
            k->t->flags[e] |= NFL_CONST | NFL_BAD | NFL_TYPED;
            return TY_I64;
        }
        uint64_t size, align;
        if (type_too_large(c, t)) {
            /* Reported where the type is written (5.9), unless it is
             * inferred: an instance written nowhere. */
            if (!c->prog->too_large_any)
                report_too_large(c, k->ast, e, t);
            return bad(k, e);
        }
        if (!type_layout(c, t, &size, &align)) {
            kerr(k, e, "type-mismatch", "`%s` has no layout", type_name(c, t));
            return bad(k, e);
        }
        set_type(k, e, TY_I64);
        const_done(k, e, cv_int(false, b == BI_SIZEOF ? size : align));
        return TY_I64;
    }
    case BI_OFFSETOF: {
        if (na != 2) {
            kerr(k, e, "argument-count", "`offsetof` takes a type and a field name");
            return bad(k, e);
        }
        TypeId t = resolve_local_type(k, args[0]);
        const Node *fn = ast_node(k->ast, args[1]);
        if (t == TY_ERROR)
            return bad(k, e);
        if (fn->kind != N_NAME || fn->flags) {
            kerr(k, args[1], "type-mismatch", "`offsetof` second argument must be a field name");
            return bad(k, e);
        }
        TypeId u = type_underlying(c, t);
        TypeKind uk = type_kind(c, u);
        if (uk != TY_STRUCT && uk != TY_UNION) {
            kerr(k, args[0], "type-mismatch", "`offsetof` requires a struct or union type");
            return bad(k, e);
        }
        if (type_is_open(c, u)) {
            set_type(k, e, TY_I64);
            k->t->flags[e] |= NFL_CONST | NFL_BAD | NFL_TYPED;
            return TY_I64;
        }
        DeclId d = type_decl(c, u);
        const Decl *dp = decl_get(c, d);
        uint32_t fi = UINT32_MAX;
        for (uint32_t i = 0; i < dp->count; i++) {
            if (decl_field(c, d, i)->name == fn->a) { fi = i; break; }
        }
        if (fi == UINT32_MAX) {
            kerr(k, args[1], "unknown-member", "`%s` has no field `%s`", tname(k, t), sym(k, fn->a));
            return bad(k, e);
        }
        uint64_t off = 0;
        if (uk == TY_STRUCT && !type_struct_field_offset(c, u, fi, &off, NULL)) {
            kerr(k, e, "type-mismatch", "`%s` has no layout", tname(k, t));
            return bad(k, e);
        }
        set_type(k, e, TY_I64);
        const_done(k, e, cv_int(false, off));
        return TY_I64;
    }
    case BI_DISPATCH: {
        k->t->res[n->a] = (Res){ RES_BUILTIN, BI_DISPATCH, 0 };
        if (na < 4) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`dispatch` requires encoder, kernel, groups, and workgroup arguments");
            return bad(k, e);
        }
        /* 1. Encoder argument (mut enc) with `encode_dispatch` method. */
        const Node *en = ast_node(k->ast, args[0]);
        bool enc_mut = en->kind == N_MUT_ARG && !(en->flags & NF_OUT);
        NodeId enc_inner = enc_mut ? en->a : args[0];
        if (!enc_mut)
            kerr(k, args[0], "missing-mut-marker", "`dispatch` encoder must be passed with `mut`");
        TypeId enc_t = find_type(k, check_expr(k, enc_inner, TY_NONE));
        TypeId enc_sig = 0;
        DeclId enc_m = 0;
        TypeId bind_ty = TY_ERROR;
        if (enc_t != TY_ERROR) {
            enc_m = method_n(k, enc_t, "encode_dispatch", 6, args[0], args[0], &enc_sig);
            if (!enc_m) {
                kerr(k, args[0], "unknown-member", "`%s` has no method `encode_dispatch`", tname(k, enc_t));
            } else {
                TypeId bufs_sl = type_fn_param(c, enc_sig, 2);
                if (type_kind(c, bufs_sl) == TY_SLICE)
                    bind_ty = type_elem(c, bufs_sl);
            }
        }
        /* 2. Target kernel function. */
        TypeId kt = find_type(k, check_expr(k, args[1], TY_NONE));
        Res kr = k->t->res[args[1]];
        DeclId kd = (kr.kind == RES_DECL && decl_get(c, kr.id)->kind == DK_FN) ? kr.id : 0;
        const Decl *kdp = kd ? decl_get(c, kd) : NULL;
        bool is_kern = kdp && (ast_node(file_ast(c, kdp->file), kdp->node)->flags & NF_KERNEL) != 0;
        if (kt != TY_ERROR && !is_kern)
            kerr(k, args[1], "type-mismatch", "`dispatch` target must be a `kernel fn`");
        /* 3. Groups and workgroup (`[3]u32`). */
        TypeId u32x3 = type_array(c, TY_U32, 3);
        check_expect(k, args[2], u32x3);
        check_expect(k, args[3], u32x3);
        if (!is_kern) {
            for (uint32_t i = 4; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            return set_type(k, e, TY_VOID);
        }
        uint32_t kargs = na - 4;
        if (kargs != kdp->count) {
            kerr(k, e, "type-mismatch", "`dispatch` expected %u kernel argument%s, got %u",
                 kdp->count, kdp->count == 1 ? "" : "s", kargs);
            for (uint32_t i = 4; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            return set_type(k, e, TY_VOID);
        }
        uint32_t mut_locals[64];
        uint32_t n_mut_locals = 0;
        for (uint32_t pi = 0; pi < kdp->count; pi++) {
            const Param *kp_p = decl_param(c, kd, pi);
            NodeId an = args[4 + pi];
            const Node *anode = ast_node(k->ast, an);
            bool has_mut = anode->kind == N_MUT_ARG && !(anode->flags & NF_OUT);
            NodeId inner = has_mut ? anode->a : an;
            TypeId pty = kp_p->type;
            if (type_kind(c, pty) == TY_SLICE) {
                bool want_mut = (type_get(c, pty)->flags & TYF_MUT) != 0;
                if (want_mut && !has_mut)
                    kerr(k, an, "missing-mut-marker", "mutable kernel buffer parameter requires `mut`");
                else if (!want_mut && has_mut)
                    kerr(k, an, "unexpected-mut-marker", "read-only kernel buffer parameter does not take `mut`");
                TypeId at = find_type(k, check_expr(k, inner, TY_NONE));
                if (at != TY_ERROR) {
                    if (want_mut && has_mut) {
                        if (place_status(k, inner, NULL) != PS_MUTABLE)
                            kerr(k, an, immutable_slug(k, inner, "mut-of-immutable"), "mutable kernel buffer requires a mutable place");
                        Res ar = k->t->res[inner];
                        if (ar.kind == RES_LOCAL) {
                            for (uint32_t mi = 0; mi < n_mut_locals; mi++) {
                                if (mut_locals[mi] == ar.id) {
                                    kerr(k, an, "overlapping-arguments", "mutable kernel buffer passed more than once");
                                    break;
                                }
                            }
                            if (n_mut_locals < 64) mut_locals[n_mut_locals++] = ar.id;
                        }
                    }
                    TypeId expected_elem = type_elem(c, pty);
                    bool elem_ok = (bind_ty != TY_ERROR && type_underlying(c, at) == type_underlying(c, bind_ty));
                    if (!elem_ok && type_kind(c, at) == TY_STRUCT) {
                        const Decl *adp = decl_get(c, type_decl(c, at));
                        if (adp->generic && decl_get(c, adp->generic)->ntparams >= 1 && adp->targs[0] == expected_elem)
                            elem_ok = true;
                        TypeId bsig = 0;
                        Res saved_r = k->t->res[an];
                        if (!method_n(k, at, "bind", 1, an, an, &bsig))
                            kerr(k, an, "unknown-member", "`%s` has no method `bind`", tname(k, at));
                        k->t->res[an] = saved_r;
                    }
                    if (!elem_ok)
                        kerr(k, an, "type-mismatch", "buffer element type does not match `%s`", tname(k, pty));
                }
            } else {
                if (has_mut)
                    kerr(k, an, "unexpected-mut-marker", "scalar kernel parameter does not take `mut`");
                check_expect(k, inner, pty);
            }
        }
        return set_type(k, e, TY_VOID);
    }
    case BI_VOLATILE_LOAD: case BI_VOLATILE_STORE: {
        bool is_store = b == BI_VOLATILE_STORE;
        const char *vname = is_store ? "volatile_store" : "volatile_load";
        uint32_t want_n = is_store ? 2 : 1;
        k->t->res[n->a] = (Res){ RES_BUILTIN, b, 0 };
        if (na != want_n) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "argument-count", "`%s` takes %u argument%s", vname, want_n, want_n == 1 ? "" : "s");
            return bad(k, e);
        }
        if (k->unsafe_depth == 0)
            kerr(k, e, "unsafe-required", "`%s` requires `unsafe`", vname);
        TypeId pt = find_type(k, check_expr(k, args[0], TY_NONE));
        if (pt == TY_ERROR) {
            if (is_store) check_expr(k, args[1], TY_NONE);
            return bad(k, e);
        }
        if (type_kind(c, pt) != TY_PTR) {
            kerr(k, args[0], "type-mismatch", "`%s` requires a raw pointer, found `%s`", vname, tname(k, pt));
            if (is_store) check_expr(k, args[1], TY_NONE);
            return bad(k, e);
        }
        if (is_store && (type_get(c, pt)->flags & TYF_CONST)) {
            kerr(k, args[0], "type-mismatch", "`volatile_store` requires a mutable raw pointer `*T`");
            check_expr(k, args[1], TY_NONE);
            return bad(k, e);
        }
        TypeId et = type_elem(c, pt);
        TypeId eu = type_underlying(c, et);
        bool ok_scalar = (type_is_integer(eu) && eu != TY_I128 && eu != TY_U128)
                         || eu == TY_BOOL || eu == TY_CHAR || eu == TY_F32 || eu == TY_F64
                         || type_kind(c, eu) == TY_PTR;
        if (!ok_scalar || (!is_store && type_kind(c, et) == TY_DISTINCT && decl_get(c, type_decl(c, et))->is_refinement)) {
            kerr(k, args[0], "type-mismatch", "`%s` only supports scalar types up to 64 bits, found `%s`", vname, tname(k, et));
            if (is_store) check_expr(k, args[1], TY_NONE);
            return bad(k, e);
        }
        if (is_store) {
            check_expect(k, args[1], et);
            return set_type(k, e, TY_VOID);
        }
        return set_type(k, e, et);
    }
    case BI_ARRAY_FROM_OPTIONAL: {
        if (na != 1) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "the internal array constructor takes one fixed array");
            return bad(k, e);
        }
        TypeId t = find_type(k, check_expr(k, args[0], TY_NONE));
        note_value_use(k, args[0], MU_MOVE);
        if (t == TY_ERROR)
            return bad(k, e);
        if (type_kind(c, t) != TY_ARRAY || (type_get(c, t)->flags & TYF_PLEN)
            || type_kind(c, type_elem(c, t)) != TY_OPTIONAL) {
            kerr(k, args[0], "type-mismatch", "the internal array constructor requires a fixed array of optionals");
            return bad(k, e);
        }
        return set_type(k, e, type_array(c, type_elem(c, type_elem(c, t)), type_get(c, t)->n));
    }
    case BI_SHARE:
        return check_share(k, e, args, na, expected);
    case BI_SWAP: {
        /* `swap(mut a, mut b)` (5.10): two mutable places of one type. */
        if (na != 2 || ast_node(k->ast, args[0])->kind != N_MUT_ARG
            || ast_node(k->ast, args[1])->kind != N_MUT_ARG) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG
                           ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            if (na == 2)
                kerr(k, ast_node(k->ast, args[0])->kind != N_MUT_ARG ? args[0] : args[1], "missing-mut-marker",
                     "`swap` takes two places marked `mut`");
            else
                kerr(k, e, "type-mismatch", "`swap` takes 2 arguments");
            return bad(k, e);
        }
        TypeId t = TY_ERROR;
        for (uint32_t i = 0; i < 2; i++) {
            NodeId inner = ast_node(k->ast, args[i])->a;
            note_value_use(k, inner, MU_BORROW);
            TypeId at = find_type(k, i ? check_expect(k, inner, t) : check_expr(k, inner, TY_NONE));
            set_type(k, args[i], at);
            if (at == TY_ERROR)
                return bad(k, e);
            if (type_is_scoped(c, at)) {
                kerr(k, e, "lexical-reference-use", "`swap` cannot be used on a scoped type");
                return bad(k, e);
            }
            if (!i)
                t = at;
            else if (!unify(k, at, t)) {
                report_mismatch(k, inner, at, t, "type-mismatch");
                return bad(k, e);
            }
            PlaceStatus ps = place_status(k, inner, NULL);
            if (ps == PS_IMMUTABLE || ps == PS_NOT_PLACE)
                kerr(k, args[i], immutable_slug(k, inner, "mut-of-immutable"), "`swap` changes a mutable place");
            else if (ps == PS_CALL_RESULT)
                kerr(k, args[i], "assign-to-call-result", "`swap` cannot change a part of a call result");
            else
                pure_capture_write(k, inner, args[i]);
        }
        return set_type(k, e, TY_VOID);
    }
    case BI_UNSHARE: {
        /* `unshare(s)` (7.7): the object's value, moved out when s is the
         * last handle and cloned otherwise, so T must be Clone. */
        if (na != 1 || ast_node(k->ast, args[0])->kind == N_MUT_ARG) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG
                           ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`unshare` takes one `shared T`");
            return bad(k, e);
        }
        TypeId t = find_type(k, check_expr(k, args[0], TY_NONE));
        if (t == TY_ERROR)
            return bad(k, e);
        if (type_kind(c, t) != TY_SHARED || type_kind(c, type_elem(c, t)) == TY_DYN) {
            kerr(k, args[0], "type-mismatch", "`unshare` takes a `shared T`, not `%s`", tname(k, t));
            return bad(k, e);
        }
        TypeId v = type_elem(c, t);
        if (!satisfies(c, vis_file(k), v, type_iface(c, 0, PI_CLONE, NULL, 0))) {
            kerr(k, args[0], "constraint-not-satisfied",
                 "`unshare` clones the object when other handles hold it, and `%s` is not `Clone`", tname(k, v));
            return bad(k, e);
        }
        note_move(k, args[0], false);
        return set_type(k, e, v);
    }
    case BI_PTR_OF: case BI_PTR_TO_INT: case BI_INT_TO_PTR: case BI_PTR_CAST: case BI_BITCAST:
        return check_ptr_builtin(k, e, b, 0);
    case BI_SHARED_INTO_RAW: case BI_SHARED_FROM_RAW: case BI_SHARED_PEEK_RAW:
        return check_raw_ref_builtin(k, e, b, 0);
    case BI_RAW_SLICE: case BI_RAW_SLICE_MUT:
        return check_raw_slice(k, e, b);
    case BI_CSTR_FROM_PTR: {
        /* `cstr.from_ptr(p)` (13.1): the bytes at a `*const i8` or
         * `*const u8` (a `*T` converts), unchecked; needs `unsafe`. */
        if (na != 1) {
            for (uint32_t i = 0; i < na; i++)
                check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                           TY_NONE);
            kerr(k, e, "type-mismatch", "`cstr.from_ptr` takes one pointer");
            return bad(k, e);
        }
        if (k->unsafe_depth == 0)
            kerr(k, e, "unsafe-required", "`cstr.from_ptr` requires `unsafe`");
        TypeId t = find_type(k, check_expr(k, args[0], TY_NONE));
        if (t == TY_ERROR)
            return bad(k, e);
        TypeId et = type_kind(c, t) == TY_PTR ? type_underlying(c, type_elem(c, t)) : TY_NONE;
        if (et != TY_I8 && et != TY_U8) {
            kerr(k, args[0], "type-mismatch", "`cstr.from_ptr` takes a `*const i8` or a `*const u8`, found `%s`",
                 tname(k, t));
            return bad(k, e);
        }
        return set_type(k, e, TY_CSTR);
    }
    default:
        kerr(k, e, "type-mismatch", "this is not a function");
        return bad(k, e);
    }
}


/* `x.eq(y)`, `x.cmp(y)` and `x.clone()` built in (8.5): on numbers,
 * `bool`, `char` and `str`, on unit enums (`eq`), on distinct types (by
 * their underlying type) and on plain types (`clone` copies). 0 when
 * `name` is none of them or bt does not satisfy its interface. */
TypeId builtin_pred_method(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *cn = ast_node(k->ast, callee);
    const char *m = sym(k, cn->b);
    BuiltinMethod bm = strcmp(m, "eq") == 0 ? BM_EQ : strcmp(m, "cmp") == 0 ? BM_CMP
                     : strcmp(m, "clone") == 0 ? BM_CLONE : BM_NONE;
    PredIface pi = bm == BM_EQ ? PI_EQ : bm == BM_CMP ? PI_ORD : PI_CLONE;
    if (bm == BM_NONE || !satisfies(c, vis_file(k), bt, type_iface(c, 0, pi, NULL, 0)))
        return 0;
    if (targs_at) {
        kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", m);
        return bad_call(k, e);
    }
    k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, bm, 0 };
    uint32_t want = bm == BM_CLONE ? 0 : 1;
    if (ast_list_len(k->ast, n->b) != want) {
        bad_call(k, e);
        kerr(k, e, "type-mismatch", "`%s` takes %s", m, want ? "one argument" : "no arguments");
        return bad(k, e);
    }
    purity_call(k, e, NF_PURE);
    if (want) {
        NodeId a = ast_list(k->ast, n->b)[0];
        check_arg(k, a, bt, PM_BORROW, false, 0);
    }
    TypeId ord = c->prog->ordering ? decl_get(c, c->prog->ordering)->type : TY_ERROR;
    return set_type(k, e, bm == BM_EQ ? TY_BOOL : bm == BM_CMP ? ord : bt);
}

/* `T.clone(x)`, `T.eq(a, b)` or `T.cmp(a, b)`, built in for t (8.5):
 * as the method calls, with the receiver the first argument (Res.aux 1). */
TypeId check_pred_path_call(Checker *k, NodeId e, TypeId t, Sym name)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const char *m = sym(k, name);
    BuiltinMethod bm = strcmp(m, "eq") == 0 ? BM_EQ : strcmp(m, "cmp") == 0 ? BM_CMP : BM_CLONE;
    uint32_t want = bm == BM_CLONE ? 1 : 2;
    uint32_t na = ast_list_len(k->ast, n->b);
    if (na != want) {
        for (uint32_t i = 0; i < na; i++) {
            NodeId a = ast_list(k->ast, n->b)[i];
            check_expr(k, ast_node(k->ast, a)->kind == N_MUT_ARG ? ast_node(k->ast, a)->a : a, TY_NONE);
        }
        kerr(k, e, "type-mismatch", "`%s.%s` takes %s", tname(k, t), m, want == 1 ? "one argument" : "two arguments");
        return bad(k, e);
    }
    k->t->res[n->a] = (Res){ RES_BUILTIN_METHOD, bm, 1 };
    purity_call(k, e, NF_PURE);
    for (uint32_t i = 0; i < na; i++)
        check_arg(k, ast_list(k->ast, n->b)[i], t, PM_BORROW, false, 0);
    TypeId ord = c->prog->ordering ? decl_get(c, c->prog->ordering)->type : TY_ERROR;
    return set_type(k, e, bm == BM_EQ ? TY_BOOL : bm == BM_CMP ? ord : t);
}

/* Whether `x.format(mut f)` is built in for type t (std.md 5.1): a
 * primitive, an array, tuple, optional, vector, matrix or complex number,
 * or a distinct type without its own `format`. */
bool builtin_format(Checker *k, TypeId t)
{
    Compiler *c = k->c;
    switch (type_kind(c, t)) {
    case TY_ARRAY: case TY_TUPLE: case TY_OPTIONAL: case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX:
        return true;
    case TY_DISTINCT: {
        DeclId d = type_decl(c, t);
        DeclId g = decl_get(c, d)->generic ? decl_get(c, d)->generic : d;
        return !lookup_method(c, g, intern(&c->names, "format", 6));
    }
    default:
        return type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR || t == TY_ANYERROR;
    }
}

TypeId check_builtin_format(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *cn = ast_node(k->ast, callee);
    if (!satisfies(c, vis_file(k), bt, type_iface(c, 0, PI_FORMAT, NULL, 0))) {
        kerr(k, callee, "unknown-member", "`%s` has no method `format`: it does not conform to `Format`",
             tname(k, bt));
        return bad_call(k, e);
    }
    if (targs_at) {
        kerr(k, targs_at, "type-argument-count", "`format` has no type parameters");
        return bad_call(k, e);
    }
    k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, BM_FORMAT, 0 };
    need_format(k, e, bt, 0);
    TypeId ps[2] = { bt, TY_FORMATTER };
    uint8_t ms[2] = { PM_BORROW, PM_MUT };
    CallTo ct = { .name = cn->b, .sig = type_fn(c, TY_VOID, ps, ms, 2), .recv = cn->a };
    return check_call_to(k, e, &ct);
}

/* The methods of `Formatter` (std.md 5.3): `f.write(s)` and
 * `f.print(fmt, ..args)`. Both change f, which must be mutable. */
TypeId check_formatter_method(Checker *k, NodeId e, NodeId callee, NodeId targs_at, TypeId expected)
{
    (void)expected;
    Compiler *c = k->c;
    const Node *cn = ast_node(k->ast, callee);
    const char *m = sym(k, cn->b);
    bool write = strcmp(m, "write") == 0, print = strcmp(m, "print") == 0;
    if (strcmp(m, "spec") == 0) {
        /* `f.spec()`: the placeholder's specification, a `fmt.Spec`, made
         * by std/fmt's formatter_spec, which every program loads. */
        uint32_t spec = 0, fn = 0;
        if (c->prog->std_fmt) {
            Module *fm = c->prog->modules.items[c->prog->std_fmt - 1];
            u32map_get(&fm->names, intern(&c->names, "Spec", 4), &spec);
            u32map_get(&fm->names, intern(&c->names, "formatter_spec", 14), &fn);
        }
        if (!spec || !fn) {
            not_implemented(c, k->ast, e, "`Formatter.spec` without std/fmt");
            return bad_call(k, e);
        }
        if (targs_at) {
            kerr(k, targs_at, "type-argument-count", "`spec` has no type parameters");
            return bad_call(k, e);
        }
        if (ast_list_len(k->ast, ast_node(k->ast, e)->b) != 0) {
            kerr(k, e, "type-mismatch", "`spec` takes no arguments");
            return bad_call(k, e);
        }
        program_resolve_decl(c, spec);
        k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, BM_FMT_SPEC, fn };
        return set_type(k, e, decl_get(c, spec)->type);
    }
    if (!write && !print) {
        kerr(k, callee, "unknown-member", "`Formatter` has no method `%s`", m);
        return bad_call(k, e);
    }
    if (targs_at) {
        kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", m);
        return bad_call(k, e);
    }
    k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, write ? BM_FMT_WRITE : BM_FMT_PRINT, 0 };
    TypeId ps[3] = { TY_FORMATTER, TY_STR,
                     type_slice(c, type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false), false) };
    uint8_t ms[3] = { PM_MUT, PM_BORROW, PM_BORROW };
    CallTo ct = { .name = cn->b, .sig = type_fn(c, TY_VOID, ps, ms, write ? 2 : 3), .recv = cn->a,
                  .pack = print, .fmt = print };
    return check_call_to(k, e, &ct);
}

/* `recv.m(args)` (callee: MEMBER node `callee`), or `recv.m[T](args)`
 * with the method's own type arguments at INDEX node `targs_at`. */
/* The type of field `name` of struct bt when it holds a closure (`fn`,
 * `shared fn`, or a borrow of one), else 0. */
TypeId closure_field(Checker *k, TypeId bt, Sym name)
{
    Compiler *c = k->c;
    if (type_kind(c, bt) != TY_STRUCT)
        return 0;
    const Decl *dp = decl_get(c, type_decl(c, bt));
    uint32_t i = program_field_find(c, dp->first, dp->count, name);
    if (i < dp->count) {
        const Field *f = &c->prog->fields.items[dp->first + i];
        TypeId t = f->type;
        if (type_kind(c, t) == TY_BORROW)
            t = type_elem(c, t);
        if (type_kind(c, t) == TY_ONCE_FN || type_shared_indirect(c, t))
            t = type_elem(c, t);
        return type_kind(c, t) == TY_FN ? f->type : 0;
    }
    return 0;
}

/* The methods of a handle itself, found before its target's (8.5):
 * `s.clone()` of a `shared T` retains. 0 when `callee` names none. */
TypeId check_reference_method(Checker *k, NodeId e, NodeId callee, TypeId raw, NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *cn = ast_node(k->ast, callee);
    const char *m = sym(k, cn->b);
    if (type_kind(c, raw) != TY_SHARED || strcmp(m, "clone") != 0)
        return 0;
    if (targs_at) {
        kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", m);
        return bad_call(k, e);
    }
    k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, BM_CLONE, 0 };
    if (ast_list_len(k->ast, n->b) != 0) {
        bad_call(k, e);
        kerr(k, e, "type-mismatch", "`%s` takes no arguments", m);
        return bad(k, e);
    }
    purity_call(k, e, NF_PURE);
    return set_type(k, e, raw);
}

/* `xs.ptr()` of a slice, an array or a List, and `s.ptr()` of a `cstr`
 * (13.1): a `*const T`. `xs.ptr_mut()`: a `*T`, of a `[]mut T` or of an
 * array or List that is a mutable place, else `mut-of-immutable`; a
 * `cstr` has none. 0 when bt has no such method. */
TypeId check_ptr_method(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *cn = ast_node(k->ast, callee);
    bool sb = false;
    TypeId u = bt, et = 0;      /* not a distinct type's (3.3) */
    bool src_mut = false;
    const char *m = sym(k, cn->b);
    bool want_mut = strcmp(m, "ptr_mut") == 0;
    if (!want_mut && strcmp(m, "ptr") != 0)
        return 0;
    if (type_kind(c, u) == TY_SLICE) {
        et = type_elem(c, u);
        src_mut = (type_get(c, u)->flags & TYF_MUT) != 0;
    } else if (type_kind(c, u) == TY_ARRAY || (std_seq_elem(c, u, &sb) && !sb)) {
        et = type_kind(c, u) == TY_ARRAY ? type_elem(c, u) : std_seq_elem(c, u, NULL);
        src_mut = want_mut && place_status(k, cn->a, NULL) == PS_MUTABLE;
    } else if (u == TY_CSTR && !want_mut) {
        et = CHAR_MIN < 0 ? TY_I8 : TY_U8;      /* `c_char` (13.2) */
    } else {
        return 0;
    }
    k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, BM_PTR, 0 };
    const Node *n = ast_node(k->ast, e);
    if (targs_at || ast_list_len(k->ast, n->b)) {
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
            check_expr(k, ast_list(k->ast, n->b)[i], TY_NONE);
        kerr(k, e, "type-mismatch", "`%s` takes no arguments", m);
        return bad(k, e);
    }
    if (k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "`%s` requires `unsafe`", m);
    else if (want_mut && !src_mut)
        kerr(k, e, "mut-of-immutable",
             "`ptr_mut` needs a `[]mut` slice or a mutable place, as a `mut` argument does (13.1)");
    return set_type(k, e, type_ptr(c, find_type(k, et), !want_mut));
}

/* `s.to_array[N]()` of a slice or List of plain elements (5.7), as if
 * `fn to_array[N: usize](self) ?[N]T`: N written, or the length of the
 * expected `?[N]T`. Not in builtin.c's table, since a generic method
 * satisfies no interface method (8.3) and has no `dyn` slot. 0 when bt
 * has no such method (arrays and `str` do not). */
TypeId check_to_array(Checker *k, NodeId e, NodeId callee, TypeId bt, NodeId targs_at, TypeId expected)
{
    Compiler *c = k->c;
    const Node *cn = ast_node(k->ast, callee);
    if (strcmp(sym(k, cn->b), "to_array") != 0)
        return 0;
    TypeId et = 0;
    bool sb = false;
    if (type_kind(c, bt) == TY_SLICE)
        et = type_elem(c, bt);
    else if (type_kind(c, bt) == TY_STRUCT && (et = std_seq_elem(c, bt, &sb)) && sb)
        et = 0;
    if (!et)
        return 0;
    const Node *n = ast_node(k->ast, e);
    /* On the call's callee, the INDEX with the length when it is written. */
    k->t->res[callee] = k->t->res[n->a] = (Res){ RES_BUILTIN_METHOD, BM_TO_ARRAY, 0 };
    if (ast_list_len(k->ast, n->b)) {
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
            check_expr(k, ast_list(k->ast, n->b)[i], TY_NONE);
        kerr(k, e, "type-mismatch", "`to_array` takes no arguments");
        return bad_call(k, e);
    }
    TypeId z = zonk(k, et, 0);
    if (!type_has_var(k, z)
        && (type_kind(c, z) == TY_PARAM ? !param_provides_pred(k, z, PI_PLAIN)
                                        : !satisfies(c, vis_file(k), z, type_iface(c, 0, PI_PLAIN, NULL, 0)))) {
        kerr(k, e, "constraint-not-satisfied",
             "`to_array` copies the elements, and `%s` is not `Plain`", tname(k, et));
        return bad_call(k, e);
    }
    TypeId len;
    if (targs_at) {
        const Node *tn = ast_node(k->ast, targs_at);
        if (ast_list_len(k->ast, tn->b) != 1) {
            kerr(k, targs_at, "type-argument-count", "`to_array` takes 1 type argument, its length");
            return bad_call(k, e);
        }
        ResolveEnv env;
        resolve_env(k, &env);
        len = resolve_const_targ(c, &env, ast_list(k->ast, tn->b)[0], TY_I64);
        if (len == TY_ERROR)
            return bad_call(k, e);
    } else {
        TypeId x = expected ? find_type(k, expected) : 0;
        x = x && type_kind(c, x) == TY_OPTIONAL ? find_type(k, type_elem(c, x)) : 0;
        if (!x || type_kind(c, x) != TY_ARRAY) {
            kerr(k, e, "cannot-infer-type", "the length of `to_array` cannot be inferred: write `to_array[N]()`");
            return bad_call(k, e);
        }
        const Type *xt = type_get(c, x);
        len = xt->flags & TYF_PLEN ? (TypeId)xt->n : type_constarg(c, TY_I64, xt->n);
    }
    return set_type(k, e, type_optional(c, type_array_plen(c, et, len)));
}

TypeId check_tile_ctor(Checker *k, NodeId e, Builtin b, TypeId t)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const NodeId *args = ast_list(k->ast, n->b);
    uint32_t na = ast_list_len(k->ast, n->b);
    if (!k->fn || !decl_is_kernel(c, k->fn))
        kerr(k, e, "kernel-only-operation", "tile operations are allowed only inside a `kernel fn`");
    purity_call(k, e, 0);
    TypeId elem = type_elem(c, t);
    uint32_t want = b == BI_TILE_ZERO ? 0u : b == BI_TILE_FILL ? 1u
                  : (b == BI_TILE_LOAD || b == BI_TILE_LOAD_T || b == BI_TILE_LOAD_PACKED || b == BI_TILE_LOAD_T_PACKED) ? 3u : 6u;
    const char *name = b == BI_TILE_ZERO ? "zero" : b == BI_TILE_FILL ? "fill"
                     : b == BI_TILE_LOAD ? "load" : b == BI_TILE_LOAD_T ? "load_t"
                     : b == BI_TILE_LOAD_OR ? "load_or" : b == BI_TILE_LOAD_T_OR ? "load_t_or"
                     : b == BI_TILE_LOAD_PACKED ? "load_packed" : "load_t_packed";
    if (na != want) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i], TY_NONE);
        kerr(k, e, "type-mismatch", "`%s.%s` takes %u argument%s", type_name(c, t), name, want, want == 1 ? "" : "s");
        return bad(k, e);
    }
    for (uint32_t i = 0; i < na; i++) {
        if (ast_node(k->ast, args[i])->kind == N_MUT_ARG) {
            kerr(k, args[i], "unexpected-mut-marker", "`%s.%s` takes no `mut` arguments", type_name(c, t), name);
            return bad(k, e);
        }
    }
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, t };
    if (b == BI_TILE_FILL) {
        if (check_expect(k, args[0], elem) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
    } else if (b == BI_TILE_LOAD || b == BI_TILE_LOAD_T || b == BI_TILE_LOAD_OR || b == BI_TILE_LOAD_T_OR
               || b == BI_TILE_LOAD_PACKED || b == BI_TILE_LOAD_T_PACKED) {
        bool packed = b == BI_TILE_LOAD_PACKED || b == BI_TILE_LOAD_T_PACKED;
        if (packed && elem != TY_I8) {
            kerr(k, e, "type-mismatch", "`%s.%s` is only defined on `tile[i8, M, N]`", type_name(c, t), name);
            return bad(k, e);
        }
        TypeId sl_t = type_slice(c, packed ? TY_U32 : elem, false);
        if (check_expect(k, args[0], sl_t) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        if (check_expect(k, args[1], TY_I64) == TY_ERROR
            || check_expect(k, args[2], TY_I64) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[1], MU_BORROW);
        note_value_use(k, args[2], MU_BORROW);
        if (b == BI_TILE_LOAD_OR || b == BI_TILE_LOAD_T_OR) {
            if (check_expect(k, args[3], TY_I64) == TY_ERROR
                || check_expect(k, args[4], TY_I64) == TY_ERROR
                || check_expect(k, args[5], elem) == TY_ERROR)
                return bad(k, e);
            note_value_use(k, args[3], MU_BORROW);
            note_value_use(k, args[4], MU_BORROW);
            note_value_use(k, args[5], MU_BORROW);
        }
    }
    return set_type(k, e, t);
}

TypeId check_tile_method(Checker *k, NodeId e, NodeId callee, TypeId bt, Sym mname, NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const NodeId *args = ast_list(k->ast, n->b);
    uint32_t na = ast_list_len(k->ast, n->b);
    const char *m = sym(k, mname);
    if (!k->fn || !decl_is_kernel(c, k->fn))
        kerr(k, e, "kernel-only-operation", "tile operations are allowed only inside a `kernel fn`");
    if (targs_at) {
        kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", m);
        return bad_call(k, e);
    }
    purity_call(k, e, 0);
    TypeId elem = type_elem(c, bt);
    uint32_t rows = type_tile_rows(c, bt);
    uint32_t cols = type_tile_cols(c, bt);
    BuiltinMethod bm = BM_NONE;
    uint32_t want = 0;
    TypeId ret = bt;
    bool f32_only = false;
    if (strcmp(m, "store") == 0) {
        bm = BM_TILE_STORE; want = 3; ret = TY_VOID;
    } else if (strcmp(m, "store_bounds") == 0) {
        bm = BM_TILE_STORE_BOUNDS; want = 5; ret = TY_VOID;
    } else if (strcmp(m, "row_max") == 0) {
        bm = BM_TILE_ROW_MAX; want = 0; ret = type_array(c, elem, rows); f32_only = true;
    } else if (strcmp(m, "row_sum") == 0) {
        bm = BM_TILE_ROW_SUM; want = 0; ret = type_array(c, elem, rows); f32_only = true;
    } else if (strcmp(m, "scale") == 0) {
        bm = BM_TILE_SCALE; want = 1; ret = bt; f32_only = true;
    } else if (strcmp(m, "sub_rows") == 0) {
        bm = BM_TILE_SUB_ROWS; want = 1; ret = bt; f32_only = true;
    } else if (strcmp(m, "mul_rows") == 0) {
        bm = BM_TILE_MUL_ROWS; want = 1; ret = bt; f32_only = true;
    } else if (strcmp(m, "mul_cols") == 0) {
        bm = BM_TILE_MUL_COLS; want = 1; ret = bt; f32_only = true;
    } else if (strcmp(m, "mul_rows_slice") == 0) {
        bm = BM_TILE_MUL_ROWS_SLICE; want = 2; ret = bt; f32_only = true;
    } else if (strcmp(m, "mul_cols_slice") == 0) {
        bm = BM_TILE_MUL_COLS_SLICE; want = 2; ret = bt; f32_only = true;
    } else if (strcmp(m, "add") == 0) {
        bm = BM_TILE_ADD; want = 1; ret = bt; f32_only = true;
    } else if (strcmp(m, "exp") == 0) {
        bm = BM_TILE_EXP; want = 0; ret = bt; f32_only = true;
    } else if (strcmp(m, "mask_causal") == 0) {
        bm = BM_TILE_MASK_CAUSAL; want = 4; ret = bt; f32_only = true;
    } else if (strcmp(m, "cast_f32") == 0) {
        if (elem != TY_I32) {
            kerr(k, callee, "type-mismatch", "`cast_f32` requires an `i32` tile, got `%s`", tname(k, bt));
            return bad_call(k, e);
        }
        bm = BM_TILE_CAST_F32; want = 0; ret = type_tile(c, TY_F32, rows, cols);
    } else if (strcmp(m, "cast_f16") == 0) {
        bm = BM_TILE_CAST_F16; want = 0; ret = type_tile(c, TY_F16, rows, cols); f32_only = true;
    } else {
        no_method(k, callee, bt, mname);
        return bad_call(k, e);
    }
    if (f32_only && elem != TY_F32) {
        kerr(k, callee, "type-mismatch", "`%s` requires an `f32` tile, got `%s`", m, tname(k, bt));
        return bad_call(k, e);
    }
    if (na != want) {
        kerr(k, e, "type-mismatch", "`%s` takes %u argument%s", m, want, want == 1 ? "" : "s");
        return bad_call(k, e);
    }
    for (uint32_t i = 0; i < na; i++) {
        if (ast_node(k->ast, args[i])->kind == N_MUT_ARG &&
            !(i == 0 && (bm == BM_TILE_STORE || bm == BM_TILE_STORE_BOUNDS))) {
            kerr(k, args[i], "unexpected-mut-marker", "`%s` takes no `mut` marker on its arguments", m);
            return bad_call(k, e);
        }
    }
    k->t->res[callee] = k->t->res[n->a] = (Res){ RES_BUILTIN_METHOD, bm, 0 };
    switch (bm) {
    case BM_TILE_STORE:
    case BM_TILE_STORE_BOUNDS: {
        TypeId sl_t = type_slice(c, elem, true);
        bool is_mut_arg = ast_node(k->ast, args[0])->kind == N_MUT_ARG;
        NodeId a0 = is_mut_arg ? ast_node(k->ast, args[0])->a : args[0];
        if (is_mut_arg) {
            TypeId got = find_type(k, check_expr(k, a0, TY_NONE));
            if (got == TY_ERROR) return bad(k, e);
            if (type_kind(c, got) == TY_SLICE && type_elem(c, got) == elem) {
                set_type(k, a0, sl_t);
            } else if (!coerce_to(k, a0, got, sl_t)) {
                report_mismatch(k, a0, got, sl_t, "type-mismatch");
                return bad(k, e);
            }
        } else if (check_expect(k, a0, sl_t) == TY_ERROR) {
            return bad(k, e);
        }
        if (check_expect(k, args[1], TY_I64) == TY_ERROR
            || check_expect(k, args[2], TY_I64) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, a0, MU_BORROW);
        note_value_use(k, args[1], MU_BORROW);
        note_value_use(k, args[2], MU_BORROW);
        if (bm == BM_TILE_STORE_BOUNDS) {
            if (check_expect(k, args[3], TY_I64) == TY_ERROR
                || check_expect(k, args[4], TY_I64) == TY_ERROR)
                return bad(k, e);
            note_value_use(k, args[3], MU_BORROW);
            note_value_use(k, args[4], MU_BORROW);
        }
        break;
    }
    case BM_TILE_SCALE:
        if (check_expect(k, args[0], elem) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        break;
    case BM_TILE_SUB_ROWS:
    case BM_TILE_MUL_ROWS:
        if (check_expect(k, args[0], type_array(c, elem, rows)) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        break;
    case BM_TILE_MUL_COLS:
        if (check_expect(k, args[0], type_array(c, elem, cols)) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        break;
    case BM_TILE_MUL_ROWS_SLICE:
    case BM_TILE_MUL_COLS_SLICE:
        if (check_expect(k, args[0], type_slice(c, elem, false)) == TY_ERROR
            || check_expect(k, args[1], TY_I64) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        note_value_use(k, args[1], MU_BORROW);
        break;
    case BM_TILE_ADD:
        if (check_expect(k, args[0], bt) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        break;
    case BM_TILE_MASK_CAUSAL:
        if (check_expect(k, args[0], TY_I64) == TY_ERROR
            || check_expect(k, args[1], TY_I64) == TY_ERROR
            || check_expect(k, args[2], TY_I64) == TY_ERROR
            || check_expect(k, args[3], elem) == TY_ERROR)
            return bad(k, e);
        note_value_use(k, args[0], MU_BORROW);
        note_value_use(k, args[1], MU_BORROW);
        note_value_use(k, args[2], MU_BORROW);
        note_value_use(k, args[3], MU_BORROW);
        break;
    default:
        break;
    }
    return set_type(k, e, ret);
}

