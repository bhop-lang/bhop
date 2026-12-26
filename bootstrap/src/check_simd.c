/* The type checker: vectors, matrices and complex numbers (spec 3.3, 5.3,
 * 5.6). See check_internal.h and bootstrap/DESIGN.md section 4.6.
 *
 * Operators on these types are checked here, called from the scalar code
 * in check_expr.c and check_stmt.c whenever an operand has one of them;
 * so are their literals, broadcasts `T(s)`, swizzles, lane indexing and
 * the mask functions `all`, `any` and `blend`. Constants of these types
 * are aggregates (check.c): the lanes of a vector, the columns of a
 * matrix, and re, im of a complex number. */
#include "check_internal.h"

static TypeId bad(Checker *k, NodeId e)
{
    return set_type(k, e, TY_ERROR);
}

static bool is_const(Checker *k, NodeId e)
{
    return (k->t->flags[e] & NFL_CONST) != 0;
}

static TypeKind kind_of(Checker *k, TypeId t)
{
    t = find_type(k, t);
    if (type_kind(k->c, t) == TY_VAR)
        return TY_VAR;
    return type_kind(k->c, type_underlying(k->c, t));
}

bool is_simd(Checker *k, TypeId t)
{
    TypeKind tk = kind_of(k, t);
    return tk == TY_VECTOR || tk == TY_MATRIX || tk == TY_COMPLEX;
}

bool is_simd_operand(Checker *k, TypeId t)
{
    t = find_type(k, t);
    return is_simd(k, t) && !(type_kind(k->c, t) == TY_DISTINCT && type_op_underlying(k->c, t) == t);
}

/* The lane (element, part) type of a vector, matrix or complex type. */
static TypeId lane_of(Checker *k, TypeId t)
{
    return find_type(k, type_elem(k->c, type_underlying(k->c, find_type(k, t))));
}

/* Whether t is a vector of a generic body, `vec[T, N]` (8.5): its lane
 * type a type parameter, or its lane count a constant parameter; or a
 * vector still holding inference variables. Only the operators that
 * DESIGN.md 4.6 lists take such vectors; the rest are not implemented. */
bool simd_generic(Checker *k, TypeId t)
{
    t = zonk(k, find_type(k, t), 0);
    if (type_kind(k->c, t) == TY_MATRIX)
        return (type_get(k->c, t)->flags & TYF_PLEN) != 0;     /* `mat[T, R, C]` of a count */
    if (type_kind(k->c, t) != TY_VECTOR)
        return false;
    TypeKind lk = type_kind(k->c, type_elem(k->c, t));
    return (type_get(k->c, t)->flags & TYF_PLEN) || lk == TY_PARAM || lk == TY_VAR;
}

static TypeId generic_unsupported(Checker *k, NodeId e, const char *what)
{
    not_implemented(k->c, k->ast, e, what);
    return TY_ERROR;
}

static uint32_t lanes_of(Checker *k, TypeId t)
{
    return (uint32_t)type_get(k->c, type_underlying(k->c, find_type(k, t)))->n;
}

static const char *op_name(BinaryOp op)
{
    return bop_text(op);
}

static bool is_arith(BinaryOp op)
{
    return op == BOP_ADD || op == BOP_SUB || op == BOP_MUL || op == BOP_DIV || op == BOP_REM;
}

static bool is_ordering(BinaryOp op)
{
    return op == BOP_LT || op == BOP_LE || op == BOP_GT || op == BOP_GE;
}

/* Whether op applies to lanes of type t (3.3): as it does to scalars, and
 * `&&`, `||` to bool lanes; for a type parameter, as its constraints
 * provide (8.5). */
static bool lane_supports(Checker *k, BinaryOp op, TypeId t)
{
    if (type_kind(k->c, t) == TY_PARAM)
        return op != BOP_AND && op != BOP_OR && param_supports(k, op, t);
    if (op == BOP_AND || op == BOP_OR)
        return t == TY_BOOL;
    if (op == BOP_EQ || op == BOP_NE)
        return true;
    if (is_arith(op) || is_ordering(op))
        return type_is_numeric(t);
    return type_is_integer(t);
}

/* A scalar operand `sn` of type st combined with lanes of type lane: an
 * untyped constant takes the lane type. */
static bool scalar_matches(Checker *k, NodeId e, NodeId sn, TypeId st, TypeId lane, const char *what)
{
    st = find_type(k, st);
    if (type_kind(k->c, st) == TY_VAR) {
        if (unify(k, st, lane))
            return true;
        if (var_class(k, st) == VC_FLOAT && type_is_integer(lane)) {
            kerr(k, sn, "float-constant-to-integer", "a floating-point constant cannot have type `%s`",
                 type_name(k->c, lane));
            return false;
        }
    } else if (st == lane) {
        return true;
    }
    if (type_kind(k->c, st) == TY_VAR || type_is_numeric(type_underlying(k->c, st)) || st == TY_BOOL
        || st == TY_CHAR)
        kerr(k, e, "operand-type-mismatch", "%s `%s` does not combine with `%s`", what, tname(k, st),
             type_name(k->c, lane));
    else
        kerr(k, e, "operand-type-mismatch", "`%s` does not combine with lanes of type `%s`: the other operand "
             "must be of the same type or of the lane type", tname(k, st), type_name(k->c, lane));
    return false;
}

static TypeId vector_binary(Checker *k, NodeId e, BinaryOp op, NodeId an, NodeId bn, TypeId lt,
                            TypeId rt)
{
    Compiler *c = k->c;
    lt = zonk(k, find_type(k, lt), 0);
    rt = zonk(k, find_type(k, rt), 0);
    bool lv = kind_of(k, lt) == TY_VECTOR, rv = kind_of(k, rt) == TY_VECTOR;
    TypeId vt = lv ? find_type(k, lt) : find_type(k, rt);
    if ((simd_generic(k, lt) || simd_generic(k, rt))
        && (op == BOP_SHL || op == BOP_SHR || op == BOP_AND || op == BOP_OR
            || type_kind(c, lane_of(k, vt)) == TY_VAR))
        return generic_unsupported(k, e, "this operator on a vector of a generic body");
    TypeId lane = lane_of(k, vt);
    if (op == BOP_EQ || op == BOP_NE) {
        /* Whole vectors, giving a bool (3.3); no scalar broadcast. */
        if (!lv || !rv || find_type(k, lt) != find_type(k, rt)) {
            kerr(k, e, "operand-type-mismatch", "`%s` needs two vectors of one type, found `%s` and `%s`%s",
                 op_name(op), tname(k, lt), tname(k, rt), lv && rv ? "" : op == BOP_EQ ? "; `.==` compares each lane"
                 : "; `.!=` compares each lane");
            return TY_ERROR;
        }
        return TY_BOOL;
    }
    if (is_ordering(op)) {
        kerr(k, e, "invalid-operand-type", "`%s` is not defined for `%s`; `.%s` compares each lane",
             op_name(op), tname(k, vt), op_name(op));
        return TY_ERROR;
    }
    bool mask = bop_lanewise(op);
    BinaryOp written = op;
    op = bop_base(op);
    if (!lane_supports(k, op, lane)) {
        kerr(k, e, "invalid-operand-type", "`%s` is not defined for `%s`", op_name(written), tname(k, vt));
        return TY_ERROR;
    }
    if (op == BOP_SHL || op == BOP_SHR) {
        /* 5.3: the amount is a scalar of any integer type, or an integer
         * vector with as many lanes. */
        if (!lv) {
            kerr(k, e, "operand-type-mismatch", "a shift of a scalar by a vector is not defined");
            return TY_ERROR;
        }
        if (rv) {
            if (!type_is_integer(lane_of(k, rt))) {
                kerr(k, bn, "invalid-operand-type", "a shift amount must be an integer or integer vector, found `%s`",
                     tname(k, rt));
                return TY_ERROR;
            }
            if (lanes_of(k, rt) != lanes_of(k, vt)) {
                kerr(k, e, "operand-type-mismatch", "a shift amount of type `%s` does not fit `%s`",
                     tname(k, rt), tname(k, vt));
                return TY_ERROR;
            }
            return vt;
        }
        TypeId s = find_type(k, rt);
        if (type_kind(c, s) == TY_VAR ? var_class(k, s) == VC_FLOAT
                                      : !type_is_integer(type_underlying(c, s))) {
            kerr(k, bn, "invalid-operand-type", "a shift amount must be an integer");
            return TY_ERROR;
        }
        return vt;
    }
    if (lv && rv) {
        if (find_type(k, lt) != find_type(k, rt)) {
            kerr(k, e, "operand-type-mismatch", "`%s` needs operands of the same type, found `%s` and `%s`",
                 op_name(written), tname(k, lt), tname(k, rt));
            return TY_ERROR;
        }
    } else if (!scalar_matches(k, e, lv ? bn : an, lv ? rt : lt, lane, "a scalar of type")) {
        return TY_ERROR;
    }
    if (op == BOP_AND || op == BOP_OR || mask)
        return type_vector_like(c, vt, TY_BOOL);
    return vt;
}

static TypeId matrix_binary(Checker *k, NodeId e, BinaryOp op, NodeId an, NodeId bn, TypeId lt,
                            TypeId rt)
{
    Compiler *c = k->c;
    TypeKind lk = kind_of(k, lt), rk = kind_of(k, rt);
    bool lm = lk == TY_MATRIX, rm = rk == TY_MATRIX;
    TypeId mt = lm ? find_type(k, lt) : find_type(k, rt);
    if (op == BOP_EQ || op == BOP_NE || op == BOP_ADD || op == BOP_SUB) {
        if (find_type(k, lt) != find_type(k, rt)) {
            kerr(k, e, "operand-type-mismatch", "`%s` needs operands of the same type, found `%s` and `%s`",
                 op_name(op), tname(k, lt), tname(k, rt));
            return TY_ERROR;
        }
        return op == BOP_EQ || op == BOP_NE ? TY_BOOL : mt;
    }
    if (op != BOP_MUL) {
        kerr(k, e, "invalid-operand-type", "`%s` is not defined for `%s`", op_name(op), tname(k, mt));
        return TY_ERROR;
    }
    if (!lm) {
        if (lk == TY_VECTOR) {
            kerr(k, e, "invalid-operand-type", "a vector times a matrix is not defined");
            return TY_ERROR;
        }
        if (lk == TY_COMPLEX) {
            kerr(k, e, "operand-type-mismatch", "`*` of `%s` and `%s`", tname(k, lt), tname(k, rt));
            return TY_ERROR;
        }
        return scalar_matches(k, e, an, lt, lane_of(k, mt), "a scalar of type") ? mt : TY_ERROR;
    }
    const Type *a = type_get(c, type_underlying(c, mt));
    uint32_t rows = (uint32_t)(a->n & 0xFF), inner = (uint32_t)(a->n >> 8);
    if (rm || rk == TY_VECTOR) {
        TypeId bt = find_type(k, rt);
        if (lane_of(k, bt) != a->a) {
            kerr(k, e, "operand-type-mismatch", "a product of `%s` and `%s` mixes element types",
                 tname(k, lt), tname(k, rt));
            return TY_ERROR;
        }
        const Type *b = type_get(c, type_underlying(c, bt));
        uint32_t brows = rm ? (uint32_t)(b->n & 0xFF) : (uint32_t)b->n;
        if (brows != inner) {
            kerr(k, e, "matrix-dimension-mismatch",
                 "`%s` has %u columns, but `%s` has %u %s", tname(k, lt), inner, tname(k, rt), brows,
                 rm ? "rows" : "lanes");
            return TY_ERROR;
        }
        return rm ? type_matrix(c, a->a, rows, (uint32_t)(b->n >> 8)) : type_vector(c, a->a, rows);
    }
    if (rk == TY_COMPLEX) {
        kerr(k, e, "operand-type-mismatch", "`*` of `%s` and `%s`", tname(k, lt), tname(k, rt));
        return TY_ERROR;
    }
    return scalar_matches(k, e, bn, rt, a->a, "a scalar of type") ? mt : TY_ERROR;
}

static TypeId complex_binary(Checker *k, NodeId e, BinaryOp op, TypeId lt, TypeId rt)
{
    TypeId ct = kind_of(k, lt) == TY_COMPLEX ? find_type(k, lt) : find_type(k, rt);
    bool defined = op == BOP_EQ || op == BOP_NE || op == BOP_ADD || op == BOP_SUB || op == BOP_MUL
                   || op == BOP_DIV;
    if (!defined) {
        kerr(k, e, "invalid-operand-type", "`%s` is not defined for `%s`", op_name(op), tname(k, ct));
        return TY_ERROR;
    }
    if (k->subst)
        unify(k, lt, rt);   /* a literal of a type parameter's type (exact_to_cv) */
    if (find_type(k, lt) != find_type(k, rt)) {
        kerr(k, e, "operand-type-mismatch", "`%s` needs operands of the same type, found `%s` and `%s`",
             op_name(op), tname(k, lt), tname(k, rt));
        return TY_ERROR;
    }
    return op == BOP_EQ || op == BOP_NE ? TY_BOOL : ct;
}

TypeId simd_binary(Checker *k, NodeId e, BinaryOp op, NodeId an, NodeId bn, TypeId lt, TypeId rt)
{
    TypeKind lk = kind_of(k, lt), rk = kind_of(k, rt);
    if (bop_lanewise(op) && (lk == TY_MATRIX || rk == TY_MATRIX || lk == TY_COMPLEX || rk == TY_COMPLEX)) {
        /* A vector against a matrix or complex number is a mismatch of
         * operands; neither a vector is an invalid operand (3.3). */
        if (lk == TY_VECTOR || rk == TY_VECTOR) {
            kerr(k, e, "operand-type-mismatch", "`%s` needs a vector and a vector or lane of its type, found `%s` and `%s`",
                 op_name(op), tname(k, lt), tname(k, rt));
            return TY_ERROR;
        }
        kerr(k, e, "invalid-operand-type", "`%s` is defined only on vectors, found `%s`", op_name(op),
             tname(k, lk == TY_MATRIX || lk == TY_COMPLEX ? lt : rt));
        return TY_ERROR;
    }
    if ((lk == TY_MATRIX || rk == TY_MATRIX) && (simd_generic(k, lt) || simd_generic(k, rt)))
        return generic_unsupported(k, e, "an operator on a matrix of a generic body");
    if (lk == TY_MATRIX || rk == TY_MATRIX)
        return matrix_binary(k, e, op, an, bn, lt, rt);
    if (lk == TY_COMPLEX || rk == TY_COMPLEX) {
        if ((lk == TY_COMPLEX) != (rk == TY_COMPLEX) && (lk == TY_VECTOR || rk == TY_VECTOR)) {
            kerr(k, e, "operand-type-mismatch", "`%s` of `%s` and `%s`", op_name(op), tname(k, lt),
                 tname(k, rt));
            return TY_ERROR;
        }
        return complex_binary(k, e, op, lt, rt);
    }
    return vector_binary(k, e, op, an, bn, lt, rt);
}

TypeId simd_unary(Checker *k, NodeId e, UnaryOp op, TypeId t)
{
    if (simd_generic(k, t))
        return generic_unsupported(k, e, "a unary operator on a vector of a generic body");
    TypeKind tk = kind_of(k, t);
    TypeId lane = lane_of(k, t);
    bool ok;
    switch (op) {
    case UOP_NOT: ok = tk == TY_VECTOR && lane == TY_BOOL; break;
    case UOP_NEG: ok = type_is_signed(lane) || type_is_float(lane); break;
    default: ok = tk == TY_VECTOR && type_is_integer(lane); break;
    }
    if (!ok) {
        kerr(k, e, "invalid-operand-type", "unary `%s` is not defined for `%s`",
             op == UOP_NOT ? "!" : op == UOP_NEG ? "-" : "~", tname(k, t));
        return TY_ERROR;
    }
    return find_type(k, t);
}

/* 5.6: a vector converts to a vector with as many lanes, lane by lane;
 * a matrix or complex value only to its own type. `scalar_valid` is the
 * scalar table. */
bool simd_cast_valid(Checker *k, TypeId from, TypeId to, bool (*scalar_valid)(Checker *, TypeId, TypeId))
{
    from = find_type(k, from);
    to = find_type(k, to);
    if (from == to)
        return true;
    /* A distinct type converts only to and from its own underlying type
     * (3.3, 5.6), not lane by lane to another vector type. */
    if (type_kind(k->c, from) == TY_DISTINCT || type_kind(k->c, to) == TY_DISTINCT)
        return (type_kind(k->c, from) == TY_DISTINCT && decl_get(k->c, type_decl(k->c, from))->base == to)
            || (type_kind(k->c, to) == TY_DISTINCT && decl_get(k->c, type_decl(k->c, to))->base == from);
    if (kind_of(k, from) != TY_VECTOR || kind_of(k, to) != TY_VECTOR)
        return false;
    /* In a generic body a lane count may be a constant parameter: the
     * same parameter on both sides (8.2). */
    if (lanes_of(k, from) != lanes_of(k, to)
        || ((type_get(k->c, type_underlying(k->c, from))->flags ^ type_get(k->c, type_underlying(k->c, to))->flags)
            & TYF_PLEN))
        return false;
    return scalar_valid(k, lane_of(k, from), lane_of(k, to));
}

/* ---- Literals and broadcasts ------------------------------------------------------- */

/* `vec[T, N]{ ... }`, `mat[T, R, C]{ ... }` (lanes and columns, all or
 * none) and `complex[T]{ re = ..., im = ... }` (3.3, 5.8). */
TypeId simd_literal(Checker *k, NodeId e, TypeId t, ListId inits)
{
    Compiler *c = k->c;
    if (simd_generic(k, t)) {
        /* `vec[T, N]{}`, all lanes zero, has the vector's type; lanes
         * given one by one are not implemented in a generic body. */
        if (ast_list_len(k->ast, inits) == 0)
            return t;
        generic_unsupported(k, e, "a vector literal of a generic body");
        return bad(k, e);
    }
    TypeId u = type_underlying(c, t);
    uint32_t ni = ast_list_len(k->ast, inits);
    bool ok = true;
    if (type_kind(c, u) == TY_COMPLEX) {
        bool given[2] = { false, false };
        for (uint32_t i = 0; i < ni; i++) {
            NodeId in = ast_list(k->ast, inits)[i];
            const Node *ni_ = ast_node(k->ast, in);
            if (ni_->kind != N_NAMED_INIT) {
                check_expr(k, in, TY_NONE);
                kerr(k, in, "type-mismatch", "the parts of a complex number are named: `re = value`");
                ok = false;
                continue;
            }
            const char *name = sym_text(&c->names, ni_->a);
            int part = strcmp(name, "re") == 0 ? 0 : strcmp(name, "im") == 0 ? 1 : -1;
            if (part < 0) {
                check_expr(k, ni_->b, TY_NONE);
                kerr(k, in, "unknown-member", "`%s` has no field `%s`", type_name(c, t), name);
                ok = false;
                continue;
            }
            if (given[part]) {
                kerr(k, in, "duplicate-field", "the field `%s` is initialized twice (4.4)", name);
                ok = false;
            }
            given[part] = true;
            k->t->res[in] = (Res){ RES_FIELD, (uint32_t)part, 0 };
            if (check_expect(k, ni_->b, type_elem(c, u)) == TY_ERROR)
                ok = false;
            set_type(k, in, type_elem(c, u));
        }
    } else {
        bool mat = type_kind(c, u) == TY_MATRIX;
        uint32_t want = mat ? (uint32_t)(type_get(c, u)->n >> 8) : (uint32_t)type_get(c, u)->n;
        TypeId et = mat ? type_vector(c, type_elem(c, u), (uint32_t)(type_get(c, u)->n & 0xFF))
                        : type_elem(c, u);
        for (uint32_t i = 0; i < ni; i++) {
            NodeId x = ast_list(k->ast, inits)[i];
            if (ast_node(k->ast, x)->kind == N_NAMED_INIT) {
                check_expr(k, ast_node(k->ast, x)->b, TY_NONE);
                kerr(k, x, "type-mismatch", "the %s of `%s` are not named", mat ? "columns" : "lanes",
                     type_name(c, t));
                ok = false;
                continue;
            }
            if (check_expect(k, x, et) == TY_ERROR)
                ok = false;
        }
        if (ni != 0 && ni != want) {
            kerr(k, e, "array-literal-length", "`%s` has %u %s, but %u are given", type_name(c, t), want,
                 mat ? "columns" : "lanes", ni);
            ok = false;
        }
    }
    if (!ok)
        return bad(k, e);
    set_type(k, e, t);
    bool all = true;
    for (uint32_t i = 0; i < ni && all; i++) {
        NodeId x = ast_list(k->ast, inits)[i];
        if (ast_node(k->ast, x)->kind == N_NAMED_INIT)
            x = ast_node(k->ast, x)->b;
        all = is_const(k, x);
    }
    if (all)
        mark_const(k, e);
    return t;
}

/* `T(s)` for a vector or matrix type T: every lane or element is s. The
 * callee's res is RES_TYPE. */
TypeId simd_broadcast(Checker *k, NodeId e, TypeId t)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    TypeId u = type_underlying(c, t);
    if (type_kind(c, u) != TY_COMPLEX && na == 1
        && ast_node(k->ast, ast_list(k->ast, n->b)[0])->kind == N_MUT_ARG) {
        /* The argument is borrowed, as a call's, and is still checked
         * against the lane type (3.3, 4.2). */
        NodeId a = ast_list(k->ast, n->b)[0];
        kerr(k, a, "unexpected-mut-marker", "the argument of a broadcast is not written `mut`");
        check_expect(k, ast_node(k->ast, a)->a, type_elem(c, u));
        return bad(k, e);
    }
    if (type_kind(c, u) == TY_COMPLEX || na != 1) {
        for (uint32_t i = 0; i < na; i++) {
            NodeId a = ast_list(k->ast, n->b)[i];
            int marked = ast_node(k->ast, a)->kind == N_MUT_ARG;
            NodeId value = marked ? ast_node(k->ast, a)->a : a;
            if (i == 0 && type_kind(c, u) != TY_COMPLEX) {
                if (marked)
                    kerr(k, a, "unexpected-mut-marker", "the argument of a broadcast is not written `mut`");
                check_expect(k, value, type_elem(c, u));
            } else {
                check_expr(k, value, TY_NONE);
            }
        }
        if (type_kind(c, u) == TY_COMPLEX)
            kerr(k, e, "type-mismatch", "`%s` is not a function", type_name(c, t));
        else
            kerr(k, e, "type-mismatch", "`%s(s)` takes one scalar", type_name(c, t));
        return bad(k, e);
    }
    k->t->res[n->a] = (Res){ RES_TYPE, t, 0 };
    NodeId a = ast_list(k->ast, n->b)[0];
    if (check_expect(k, a, type_elem(c, u)) == TY_ERROR)
        return bad(k, e);
    set_type(k, e, t);
    if (is_const(k, a))
        mark_const(k, e);
    return t;
}

/* `vec[T, N].from_array(a: [N]T)`, `vec[T, N].load(s: []T, at: usize)`,
 * and `vec[T, N].store(mut s: []mut T, at: usize, v: vec[T, N])` (3.3). */
TypeId simd_vec_ctor(Checker *k, NodeId e, Builtin b, TypeId t)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const uint32_t *args = ast_list(k->ast, n->b);
    TypeId u = type_underlying(c, t);
    if (simd_generic(k, u)) {
        generic_unsupported(k, e, b == BI_VEC_LOAD ? "`load` of a vector of a generic body"
                                : b == BI_VEC_STORE ? "`store` of a vector of a generic body"
                                                    : "`from_array` of a vector of a generic body");
        return bad(k, e);
    }
    TypeId lane = type_elem(c, u);
    uint64_t nlanes = type_get(c, u)->n;
    const char *name = b == BI_VEC_LOAD ? "load" : b == BI_VEC_STORE ? "store"
                     : b == BI_VEC_ZIP_LO ? "zip_lo" : b == BI_VEC_ZIP_HI ? "zip_hi"
                     : b == BI_VEC_SQRT ? "sqrt" : b == BI_VEC_ABS ? "abs" : b == BI_VEC_FLOOR ? "floor"
                     : b == BI_VEC_MIN ? "min" : b == BI_VEC_MAX ? "max" : "from_array";
    uint32_t want = b == BI_VEC_STORE ? 3
                  : (b == BI_VEC_LOAD || b == BI_VEC_ZIP_LO || b == BI_VEC_ZIP_HI
                     || b == BI_VEC_MIN || b == BI_VEC_MAX) ? 2 : 1;
    bool ok = na == want;
    for (uint32_t i = 0; i < na; i++) {
        bool is_mut_arg = (ast_node(k->ast, args[i])->kind == N_MUT_ARG);
        if (b == BI_VEC_STORE && i == 0) {
            if (!is_mut_arg) {
                kerr(k, args[i], "missing-mut-marker", "`store` requires `mut` on its slice argument");
                check_expr(k, args[i], TY_NONE);
                ok = false;
            }
        } else if (is_mut_arg) {
            kerr(k, args[i], "unexpected-mut-marker", "`%s` takes no `mut` on this argument", name);
            check_expr(k, ast_node(k->ast, args[i])->a, TY_NONE);
            ok = false;
        }
    }
    if (!ok) {
        if (na != want) {
            for (uint32_t i = 0; i < na; i++)
                if (ast_node(k->ast, args[i])->kind != N_MUT_ARG)
                    check_expr(k, args[i], TY_NONE);
            kerr(k, e, "type-mismatch", "`%s.%s` takes %u argument%s", type_name(c, t), name,
                 want, want == 1 ? "" : "s");
        }
        return bad(k, e);
    }
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, 0 };
    purity_call(k, e, NF_PURE);
    if (b == BI_VEC_FROM_ARRAY) {
        TypeId arr_t = type_array(c, lane, nlanes);
        if (check_expect(k, args[0], arr_t) == TY_ERROR)
            return bad(k, e);
        return set_type(k, e, t);
    } else if (b == BI_VEC_LOAD) {
        TypeId sl_t = type_slice(c, lane, false);
        if (check_expect(k, args[0], sl_t) == TY_ERROR)
            return bad(k, e);
        if (check_expect(k, args[1], TY_USIZE) == TY_ERROR)
            return bad(k, e);
        return set_type(k, e, t);
    } else if (b == BI_VEC_ZIP_LO || b == BI_VEC_ZIP_HI || b == BI_VEC_MIN || b == BI_VEC_MAX) {
        if (check_expect(k, args[0], t) == TY_ERROR)
            return bad(k, e);
        if (check_expect(k, args[1], t) == TY_ERROR)
            return bad(k, e);
        return set_type(k, e, t);
    } else if (b == BI_VEC_SQRT || b == BI_VEC_ABS || b == BI_VEC_FLOOR) {
        if (check_expect(k, args[0], t) == TY_ERROR)
            return bad(k, e);
        return set_type(k, e, t);
    } else {
        TypeId sl_t = type_slice(c, lane, true);
        if (check_expect(k, ast_node(k->ast, args[0])->a, sl_t) == TY_ERROR)
            return bad(k, e);
        if (check_expect(k, args[1], TY_USIZE) == TY_ERROR)
            return bad(k, e);
        if (check_expect(k, args[2], t) == TY_ERROR)
            return bad(k, e);
        return set_type(k, e, TY_VOID);
    }
}

/* ---- Swizzles, parts and lanes ----------------------------------------------------- */

/* `v.xy`, `z.re` (3.3). bt is a vector or complex type. */
TypeId simd_member(Checker *k, NodeId e, TypeId bt)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (simd_generic(k, bt)) {
        generic_unsupported(k, e, "a swizzle of a vector of a generic body");
        return bad(k, e);
    }
    TypeId u = type_underlying(c, find_type(k, bt));
    const char *name = sym_text(&c->names, n->b);
    TypeId lane = type_elem(c, u);
    TypeId t;
    if (type_kind(c, u) == TY_COMPLEX) {
        int part = strcmp(name, "re") == 0 ? 0 : strcmp(name, "im") == 0 ? 1 : -1;
        if (part < 0) {
            kerr(k, e, "unknown-member", "`%s` has no field `%s`", tname(k, bt), name);
            return bad(k, e);
        }
        k->t->res[e] = (Res){ RES_SWIZZLE, 1, (uint32_t)part };
        t = lane;
    } else if (type_kind(c, u) == TY_VECTOR) {
        size_t len = strlen(name);
        uint32_t n_lanes = (uint32_t)type_get(c, u)->n, aux = 0;
        bool ok = n_lanes <= 4 && len >= 1 && len <= 4;
        for (size_t i = 0; i < len && ok; i++) {
            const char *p = strchr("xyzw", name[i]);
            uint32_t l = p && name[i] ? (uint32_t)(p - "xyzw") : 4;
            ok = l < n_lanes;
            aux |= l << (2 * i);
        }
        if (!ok) {
            if (n_lanes > 4)
                kerr(k, e, "invalid-swizzle", "`%s` has more than four lanes and no swizzles; use `v[i]`",
                     tname(k, bt));
            else
                kerr(k, e, "invalid-swizzle", "`%s` is not a swizzle of `%s`", name, tname(k, bt));
            return bad(k, e);
        }
        k->t->res[e] = (Res){ RES_SWIZZLE, (uint32_t)len, aux };
        t = len == 1 ? lane : type_vector(c, lane, (uint32_t)len);
    } else {
        kerr(k, e, "unknown-member", "`%s` has no field `%s`", tname(k, bt), name);
        return bad(k, e);
    }
    set_type(k, e, t);
    if (is_const(k, n->a) && !(k->t->flags[n->a] & NFL_BAD)
        && !(k->fn && type_kind(c, bt) == TY_VECTOR && type_is_float(t)))
        mark_const(k, e);
    return t;
}

/* Whether a swizzle names every lane once at most: then it is a place. */
bool swizzle_is_place(Res r)
{
    for (uint32_t i = 0; i < r.id; i++)
        for (uint32_t j = i + 1; j < r.id; j++)
            if (((r.aux >> (2 * i)) & 3) == ((r.aux >> (2 * j)) & 3))
                return false;
    return true;
}

/* The type of `v[i]` (a lane) or `m[c]` (a column). */
TypeId simd_index_type(Checker *k, TypeId bt)
{
    Compiler *c = k->c;
    TypeId u = type_underlying(c, find_type(k, bt));
    if (type_kind(c, u) == TY_MATRIX && (type_get(c, u)->flags & TYF_PLEN))
        return type_vector_plen(c, type_elem(c, u), type_list(c, (TypeId)type_get(c, u)->n)[0]);
    if (type_kind(c, u) == TY_MATRIX)
        return type_vector(c, type_elem(c, u), (uint32_t)(type_get(c, u)->n & 0xFF));
    return type_elem(c, u);
}

/* ---- all, any, blend ---------------------------------------------------------------- */

static bool is_mask(Checker *k, TypeId t)
{
    return kind_of(k, t) == TY_VECTOR && lane_of(k, t) == TY_BOOL;
}

TypeId simd_builtin(Checker *k, NodeId e, Builtin b)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->b);
    const uint32_t *args = ast_list(k->ast, n->b);
    uint32_t want = b == BI_BLEND ? 3 : 1;
    const char *name = b == BI_ALL ? "all" : b == BI_ANY ? "any" : b == BI_BITMASK ? "bitmask" : "blend";
    bool ok = na == want;
    TypeId t[3] = { TY_ERROR, TY_ERROR, TY_ERROR };
    for (uint32_t i = 0; i < na; i++) {
        NodeId a = args[i];
        if (ast_node(k->ast, a)->kind == N_MUT_ARG) {
            kerr(k, a, "unexpected-mut-marker", "`%s` takes no `mut` arguments", name);
            check_expr(k, ast_node(k->ast, a)->a, TY_NONE);
            ok = false;
            continue;
        }
        TypeId got = check_expr(k, a, i == 2 && t[1] != TY_ERROR ? t[1] : TY_NONE);
        if (i < 3)
            t[i] = find_type(k, got);
    }
    if (!ok) {
        if (na != want)
            kerr(k, e, "type-mismatch", "`%s` takes %u argument%s", name, want, want == 1 ? "" : "s");
        return bad(k, e);
    }
    for (uint32_t i = 0; i < na; i++)
        if (t[i] == TY_ERROR)
            return bad(k, e);
    if (!is_mask(k, t[0])) {
        kerr(k, args[0], "type-mismatch", "`%s` takes a mask `vec[bool, N]`, found `%s`", name,
             tname(k, t[0]));
        return bad(k, e);
    }
    k->t->res[n->a] = (Res){ RES_BUILTIN, b, 0 };
    if (b == BI_BITMASK)
        return set_type(k, e, TY_U64);
    if (b != BI_BLEND)
        return set_type(k, e, TY_BOOL);
    if (simd_generic(k, t[0]) || simd_generic(k, t[1]) || simd_generic(k, t[2])) {
        generic_unsupported(k, e, "`blend` of vectors of a generic body");
        return bad(k, e);
    }
    if (kind_of(k, t[1]) != TY_VECTOR || lanes_of(k, t[1]) != lanes_of(k, t[0])) {
        kerr(k, args[1], "operand-type-mismatch", "`blend` takes vectors with as many lanes as the mask, found `%s`",
             tname(k, t[1]));
        return bad(k, e);
    }
    if (!coerce_to(k, args[2], t[2], t[1])) {
        kerr(k, args[2], "operand-type-mismatch", "`blend` takes two vectors of one type, found `%s` and `%s`",
             tname(k, t[1]), tname(k, t[2]));
        return bad(k, e);
    }
    (void)c;
    return set_type(k, e, t[1]);
}

/* ---- kprint ----------------------------------------------------------------------------- */

/* Whether kprint prints t: scalars, and arrays, vectors, matrices and
 * complex numbers of them (std.md 5). */
bool kprint_simple(Checker *k, TypeId t, int depth)
{
    Compiler *c = k->c;
    t = find_type(k, t);
    if (depth > 6)
        return false;
    TypeId u = t;
    /* Not `str` or `Error`, which are managed (12.7, 3.1, 9.5). */
    if (type_is_numeric(u) || u == TY_BOOL || u == TY_CHAR)
        return true;
    switch (type_kind(c, u)) {
    case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX:
        return true;
    case TY_ARRAY:
        return kprint_simple(k, type_elem(c, u), depth + 1);
    default:
        return false;
    }
}
