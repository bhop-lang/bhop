/* The type checker: match statements and expressions, patterns, and the
 * exhaustiveness and reachability analysis of 6.6. See check_internal.h and
 * bootstrap/DESIGN.md section 4.4.
 *
 * The analysis is the usefulness algorithm of Maranget ("Warnings for
 * pattern matching", 2007): an arm is unreachable when its patterns are
 * not useful after the unguarded arms before it, and a match is
 * exhaustive when a wildcard is not useful after all of them. Integer,
 * `char` and `bool` patterns are intervals of keys (values mapped to u128
 * so that the order is kept); a wildcard over them is split into the
 * pieces that the patterns' bounds delimit. */
#include "check_internal.h"

#include <stdlib.h>

static const char *sym(Checker *k, Sym s)
{
    return sym_text(&k->c->names, s);
}

static bool is_underscore(Checker *k, Sym s)
{
    return s && sym_len(&k->c->names, s) == 1 && sym(k, s)[0] == '_';
}

/* ---- Checking patterns --------------------------------------------------------- */

typedef struct ArmBinds {
    Vec(uint32_t) locals;
    Vec(NodeId) nodes;
    NodeId first_binding;       /* the first pattern that binds */
    bool borrowed;              /* the scrutinee cannot be moved from (7.2) */
    bool mut_;                  /* `match (mut e)`, `if let (p = mut e)`: the
                                   bindings are mutable (6.6) */
    NodeId arm;                 /* an `if let` arm */
} ArmBinds;

static void add_binding(Checker *k, ArmBinds *ab, NodeId p, Sym name, TypeId t, uint8_t kind)
{
    /* The same name in two alternatives (an error, reported once) is one
     * local. */
    for (uint32_t i = 0; i < ab->locals.len; i++)
        if (k->body->locals.items[ab->locals.items[i]].name == name
            && ab->nodes.items[i] != p) {
            Res *r = &k->t->res[p];
            r->aux = ab->locals.items[i] + 1;
            if (!ab->first_binding)
                ab->first_binding = p;
            return;
        }
    uint32_t l = add_local(k, name, t, p, kind, ab->mut_);
    k->body->locals.items[l].of_borrowed = ab->borrowed;
    k->t->res[p].aux = l + 1;
    move_frame_bind(k, l);
    declare(k, name, l, p);
    vec_push(&k->c->arena, &ab->locals, l);
    vec_push(&k->c->arena, &ab->nodes, p);
    if (!ab->first_binding)
        ab->first_binding = p;
}

/* The variant a dotted pattern path names, or -1 (reported). */
static int32_t path_variant(Checker *k, NodeId p, const uint32_t *syms, uint32_t n, TypeId st)
{
    Compiler *c = k->c;
    NameRef r = lookup_file_name(c, k->file, syms[0]);
    uint32_t i = 1;
    TypeId t = 0;
    for (;;) {
        if (r.kind == NK_NONE) {
            if (r.id == 0)
                kerr(k, p, "undefined-name", "`%s` is not declared", sym(k, syms[i - 1]));
            return -1;
        }
        if (r.kind == NK_MODULE && i < n) {
            DeclId d = lookup_module_member(c, r.id, syms[i], k->file, ast_span(k->ast, p));
            if (!d)
                return -1;
            r = (NameRef){ NK_DECL, d };
            i++;
            continue;
        }
        if (r.kind == NK_DECL) {
            program_resolve_decl(c, r.id);
            note_use(c, k->ast, p, r.id);
            if (decl_get(c, r.id)->kind == DK_ENUM)
                t = decl_get(c, r.id)->type;
            else if (decl_get(c, r.id)->kind == DK_ALIAS
                     && type_kind(c, decl_get(c, r.id)->type) == TY_ENUM)
                t = decl_get(c, r.id)->type;
        }
        break;
    }
    if (!t || i != n - 1) {
        kerr(k, p, "type-mismatch", "this pattern does not name an enum variant");
        return -1;
    }
    int32_t v = decl_member_index(c, type_decl(c, t), syms[n - 1]);
    if (v < 0) {
        kerr(k, p, "unknown-member", "`%s` has no variant `%s`", type_name(c, t), sym(k, syms[n - 1]));
        return -1;
    }
    if (st != TY_ERROR && find_type(k, st) != t) {
        kerr(k, p, "type-mismatch", "the pattern has type `%s`, but the value has type `%s`",
             type_name(c, t), tname(k, st));
        return -1;
    }
    return v;
}

/* Whether pattern p is `_` (no sub-pattern). */
static bool is_wildcard(Checker *k, NodeId p)
{
    const Node *n = ast_node(k->ast, p);
    return n->kind == N_PAT_PATH && !(n->flags & NF_HAS_BINDING) && ast_list_len(k->ast, n->a) == 1
        && is_underscore(k, ast_list(k->ast, n->a)[0]);
}

static void check_pattern(Checker *k, NodeId p, TypeId st, ArmBinds *ab, int depth);

/* Checks a variant pattern's sub-pattern, which binds the whole payload
 * (6.6): a name, or `_`. */
static void variant_sub(Checker *k, NodeId p, TypeId et, uint32_t v, NodeId sub, bool has_sub, ArmBinds *ab,
                        int depth)
{
    Compiler *c = k->c;
    DeclId d = type_decl(c, et);
    Variant *var = decl_variant(c, d, v);
    k->t->res[p] = (Res){ RES_VARIANT, v, 0 };
    note_member_use(c, k->ast, p, var->deprecated, decl_get(c, d)->file, var->item, var->name);
    if (!has_sub)
        return;
    if (!var->payload) {
        kerr(k, p, "type-mismatch", "the variant `%s` has no payload to bind", sym(k, var->name));
        return;
    }
    if (var->valued) {
        /* A value variant: its value matches any pattern (6.6). */
        check_pattern(k, sub, c->prog->fields.items[var->first_field].type, ab, depth + 1);
        return;
    }
    const Node *sn = ast_node(k->ast, sub);
    TypeId pt = type_payload(c, d, v);
    set_type(k, sub, pt);
    if (sn->kind != N_PAT_PATH || (sn->flags & NF_HAS_BINDING) || ast_list_len(k->ast, sn->a) != 1) {
        kerr(k, sub, "type-mismatch", "a payload is bound by one name: `%s(p)`", sym(k, var->name));
        return;
    }
    Sym name = ast_list(k->ast, sn->a)[0];
    if (is_underscore(k, name))
        return;
    add_binding(k, ab, p, name, pt, LK_PAYLOAD);
}

/* Whether `name` is `ok` or `err`: 1 or 2, else 0. */
static int ok_err(Checker *k, Sym name)
{
    const char *s = sym(k, name);
    return strcmp(s, "ok") == 0 ? 1 : strcmp(s, "err") == 0 ? 2 : 0;
}


/* Pattern p against a value of type st, after any lifting through
 * optionals (check_pattern). */
static void pattern_core(Checker *k, NodeId p, TypeId st, ArmBinds *ab, int depth)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, p);
    TypeId ft = find_type(k, st);
    switch (n->kind) {
    case N_PAT_PATH: {
        uint32_t ns = ast_list_len(k->ast, n->a);
        const uint32_t *syms = ast_list(k->ast, n->a);
        bool hb = (n->flags & NF_HAS_BINDING) != 0;
        if (ns == 1) {
            if (is_underscore(k, syms[0]) && !hb)
                return;
            if (hb && ft != TY_ERROR && type_kind(c, ft) == TY_ERRUNION && ok_err(k, syms[0])) {
                /* `ok(p)`, `err(p)` (9.4). */
                bool is_ok = ok_err(k, syms[0]) == 1;
                k->t->res[p] = (Res){ RES_VARIANT, is_ok ? 0 : 1, 0 };
                check_pattern(k, n->b, is_ok ? type_elem(c, ft) : type_err(c, ft), ab, depth + 1);
                return;
            }
            if (ft != TY_ERROR && type_kind(c, ft) == TY_ENUM) {
                int32_t v = decl_member_index(c, type_decl(c, ft), syms[0]);
                if (v >= 0) {
                    variant_sub(k, p, ft, (uint32_t)v, n->b, hb, ab, depth);
                    return;
                }
            }
            if (hb) {
                kerr(k, p, "undefined-name", "`%s` is not a variant of `%s`", sym(k, syms[0]), tname(k, st));
                return;
            }
            add_binding(k, ab, p, syms[0], st, LK_VALUE);
            return;
        }
        int32_t v = path_variant(k, p, syms, ns, st);
        if (v >= 0 && ft != TY_ERROR)
            variant_sub(k, p, ft, (uint32_t)v, n->b, hb, ab, depth);
        return;
    }
    case N_PAT_DOT: {
        if (ft == TY_ERROR)
            return;
        if (type_kind(c, ft) != TY_ENUM) {
            kerr(k, p, "type-mismatch", "`.%s` needs an enum value, found `%s`", sym(k, n->a), tname(k, st));
            return;
        }
        int32_t v = decl_member_index(c, type_decl(c, ft), n->a);
        if (v < 0) {
            kerr(k, p, "unknown-member", "`%s` has no variant `%s`", tname(k, st), sym(k, n->a));
            return;
        }
        variant_sub(k, p, ft, (uint32_t)v, n->b, (n->flags & NF_HAS_BINDING) != 0, ab, depth);
        return;
    }
    case N_PAT_LIT: case N_PAT_RANGE: {
        if (ft != TY_ERROR && type_kind(c, ft) == TY_ERRUNION) {
            kerr(k, p, "type-mismatch", "an error-union pattern requires `ok(p)` or `err(p)`");
            return;
        }
        NodeId lits[2] = { n->a, n->kind == N_PAT_RANGE ? n->b : 0 };
        if (ft != TY_ERROR && n->kind == N_PAT_RANGE) {
            TypeId u = type_kind(c, ft) == TY_VAR ? ft : type_underlying(c, ft);
            bool numeric_param = type_kind(c, u) == TY_PARAM
                && (param_provides_pred(k, u, PI_INTEGER) || param_provides_pred(k, u, PI_FLOAT));
            if (type_kind(c, u) != TY_VAR && !numeric_param
                && !type_is_integer(u) && u != TY_CHAR && !type_is_float(u)) {
                kerr(k, p, "type-mismatch", "a range pattern needs an integer, `char` or float value");
                return;
            }
        }
        for (int i = 0; i < 2 && lits[i]; i++) {
            check_expect(k, lits[i], ft == TY_ERROR ? TY_NONE : st);
            if (!(k->t->flags[lits[i]] & NFL_CONST))
                kerr(k, lits[i], "type-mismatch", "a pattern must be a constant");
        }
        return;
    }
    case N_PAT_NULL:
        if (ft != TY_ERROR && type_kind(c, ft) != TY_OPTIONAL)
            kerr(k, p, "type-mismatch", "`null` matches an optional, not `%s`", tname(k, st));
        return;
    case N_PAT_TUPLE: {
        uint32_t ne = ast_list_len(k->ast, n->a);
        bool ok = ft != TY_ERROR && type_kind(c, ft) == TY_TUPLE && type_list_len(c, ft) == ne;
        if (ft != TY_ERROR && !ok) {
            if (type_kind(c, ft) == TY_TUPLE)
                kerr(k, p, "tuple-pattern-arity", "a pattern of %u elements cannot match `%s`", ne,
                     tname(k, st));
            else
                kerr(k, p, "type-mismatch", "a tuple pattern cannot match `%s`", tname(k, st));
        }
        for (uint32_t i = 0; i < ne; i++)
            check_pattern(k, ast_list(k->ast, n->a)[i], ok ? type_list(c, ft)[i] : TY_ERROR, ab, depth + 1);
        return;
    }
    default:
        kerr(k, p, "type-mismatch", "this is not a pattern");
        return;
    }
}

/* Checks pattern p against a value of type st. Against an optional `?T`,
 * any pattern but `null` and `_` matches a present value (6.6): a name
 * binds the `T`, one level down, and any other pattern looks through as
 * many levels as it needs. The type it then matches is recorded as the
 * pattern's coerce type (node type st), for lowering and the analysis. */
static void check_pattern(Checker *k, NodeId p, TypeId st, ArmBinds *ab, int depth)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, p);
    TypeId ft = find_type(k, st);
    if (depth > 100) {
        kerr(k, p, "nesting-too-deep", "the pattern is nested too deeply");
        return;
    }
    set_type(k, p, st);
    if (ft == TY_ERROR || type_kind(c, ft) != TY_OPTIONAL || n->kind == N_PAT_NULL || is_wildcard(k, p)) {
        pattern_core(k, p, st, ab, depth);
        return;
    }
    if (k->subst && k->generic) {
        /* An instance looks through the levels its generic definition
         * did, where a type parameter is no optional (6.6, 8.4). */
        const CheckedBody *g = generic_body(c, k->generic);
        if (g && g->node_type[p]) {
            TypeId gt = g->node_type[p], gc = g->node_coerce[p];
            int levels = 0;
            for (; gc && gt != gc && type_kind(c, gt) == TY_OPTIONAL && levels < 100; levels++)
                gt = type_elem(c, gt);
            TypeId target = ft;
            for (int i = 0; i < levels && type_kind(c, target) == TY_OPTIONAL; i++)
                target = find_type(k, type_elem(c, target));
            if (levels)
                k->t->coerce[p] = target;
            pattern_core(k, p, levels ? target : st, ab, depth);
            return;
        }
    }
    TypeId inner = ft;
    for (int i = 0; i < 100 && type_kind(c, inner) == TY_OPTIONAL; i++)
        inner = find_type(k, type_elem(c, inner));
    bool name = n->kind == N_PAT_PATH && !(n->flags & NF_HAS_BINDING) && ast_list_len(k->ast, n->a) == 1;
    if (name && type_kind(c, inner) == TY_ENUM
        && decl_member_index(c, type_decl(c, inner), ast_list(k->ast, n->a)[0]) >= 0)
        name = false;   /* a variant of the enum inside */
    TypeId target = name ? type_elem(c, ft) : inner;
    k->t->coerce[p] = target;
    pattern_core(k, p, target, ab, depth);
}

/* The operand e of `match (mut e)` or `if let (p = mut e)` (6.6, 6.4):
 * lent mutably, so a mutable place or a value that is not a place. */
/* The type a `match` or `if let` operand e is matched against. */
static TypeId matched_type(Checker *k, NodeId e)
{
    return is_auto_deref(k, e) ? k->t->coerce[e] : k->t->type[e];
}

/* `e is .V`, `e is not E.V` (5.4): e of an enum type, or an optional of
 * one at any depth, read where it is; the variant is a pattern without a
 * payload, which binds nothing. */
TypeId check_variant_test(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId st = check_expr(k, n->a, TY_NONE);
    note_value_use(k, n->a, MU_BORROW);
    if (find_type(k, st) == TY_ERROR || (k->t->flags[n->a] & NFL_BAD))
        return set_type(k, e, TY_BOOL);
    st = matched_type(k, n->a);
    TypeId inner = find_type(k, st);
    for (int i = 0; i < 100 && type_kind(c, inner) == TY_OPTIONAL; i++)
        inner = find_type(k, type_elem(c, inner));
    if (type_kind(c, inner) != TY_ENUM) {
        kerr(k, n->a, "invalid-operand-type", "`is` tests the variant of an enum, not of `%s`",
             tname(k, st));
        return set_type(k, e, TY_BOOL);
    }
    ArmBinds ab = { .borrowed = true };
    check_pattern(k, n->b, st, &ab, 0);
    return set_type(k, e, TY_BOOL);
}

static void mut_operand(Checker *k, NodeId e, NodeId at)
{
    NodeId mv = 0;
    PlaceStatus ps = place_status(k, e, &mv);
    if (ps == PS_IMMUTABLE)
        kerr(k, at, immutable_slug(k, e, "mut-of-immutable"), "cannot borrow an immutable value as mutable");
    else if (ps == PS_MUTABLE)
        pure_capture_write(k, e, at);
}

/* A guard sees the bindings of `match (mut e)` read-only (6.6). */
static void guard_bindings(Checker *k, ArmBinds *ab, bool mut_)
{
    for (uint32_t i = 0; i < ab->locals.len; i++)
        k->body->locals.items[ab->locals.items[i]].mutable_ = mut_;
}

TypeId check_match(Checker *k, NodeId m, TypeId expected, bool is_expr)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, m);
    bool lend = k->lend_branches;
    k->lend_branches = false;
    TypeId alt = k->coalesce_alt;
    k->coalesce_alt = 0;
    k->keep_union = true;       /* taken as it is inside `try` (9.3) */
    TypeId st = check_expr(k, n->a, TY_NONE);
    note_value_use(k, n->a, MU_BORROW);      /* a match borrows its scrutinee (6.6) */
    bool mut_ = (n->flags & NF_MUT) != 0;
    if (mut_ && find_type(k, st) != TY_ERROR)
        mut_operand(k, n->a, m);
    move_frame_open(k, m, n->a);
    if (find_type(k, st) == TY_NEVER) {     /* a `void` value is one (3.2) */
        kerr(k, n->a, "type-mismatch", "a `match` needs a value");
        st = TY_ERROR;
    }
    uint32_t na = ast_list_len(k->ast, n->b);
    NodeId *bodies = arena_alloc(&c->arena, (na + 1) * sizeof *bodies);
    bool pattern_errors = false;
    BranchLoans loans = { .first_local = k->body ? k->body->locals.len : 0 };
    TypeId want = expected ? find_type(k, expected) : TY_NONE;
    if (want == TY_ERROR)
        want = TY_NONE;
    for (uint32_t i = 0; i < na; i++) {
        NodeId arm = ast_list(k->ast, n->b)[i];
        const Node *an = ast_node(k->ast, arm);
        uint32_t errs = c->error_count;
        ArmBinds ab = { .borrowed = scrutinee_borrowed(k, n->a), .mut_ = mut_ };
        scope_open(k);
        uint32_t np = ast_list_len(k->ast, an->a);
        for (uint32_t j = 0; j < np; j++)
            check_pattern(k, ast_list(k->ast, an->a)[j], st, &ab, 0);
        bool alt_error = false;
        if (np > 1 && ab.first_binding) {
            kerr(k, ab.first_binding, "binding-in-alternative",
                 "a pattern with alternatives cannot bind names");
            alt_error = true;
        }
        /* Only pattern errors suppress coverage analysis (6.6). Guard
         * errors must not hide independently determined pattern errors,
         * including empty ranges discovered during normalization. */
        if (c->error_count != errs)
            pattern_errors = true;
        if (an->b) {
            guard_bindings(k, &ab, false);
            k->mguard++;
            check_condition(k, an->b);
            k->mguard--;
            guard_bindings(k, &ab, mut_);
        }
        if (is_expr) {
            if (ast_node(k->ast, an->c)->kind != N_BLOCK)
                k->lend_branches = lend;
            check_value_block(k, an->c, want, &loans);
        } else {
            /* No arm of a `match` statement gives a value (6.6): the
             * parser made an expression body an expression statement. */
            check_stmt(k, an->c);
        }
        /* A block body's final expression is typed as an expression body
         * in its place would be (5.12). */
        const Node *bn = ast_node(k->ast, an->c);
        bodies[i] = is_expr && bn->kind == N_BLOCK && bn->b ? bn->b : an->c;
        if (!alt_error)
            for (uint32_t j = 0; j < ab.locals.len; j++)
                if (k->local_uses.items[ab.locals.items[j]] == 0)
                    kerr(k, ab.nodes.items[j], "unused-binding", "the binding `%s` is never used",
                         sym(k, k->body->locals.items[ab.locals.items[j]].name));
        scope_close(k);
    }
    move_frame_close(k);
    if (pattern_errors || find_type(k, st) == TY_ERROR)
        k->t->flags[m] |= NFL_BAD;
    vec_push(&c->arena, &k->matches, m);
    if (!is_expr)
        return set_type(k, m, TY_VOID);
    k->coalesce_alt = alt;
    TypeId t = join_lent_branches(k, bodies, na, want, m, lend);
    if (t != TY_ERROR && type_is_scoped(c, find_type(k, t)))
        lexical_join(k, &loans);
    k->coalesce_alt = 0;
    return set_type(k, m, t);
}

struct ArmBinds *if_let_open(Checker *k, NodeId arm, NodeId else_kw, bool allow_scoped_init)
{
    Compiler *c = k->c;
    const Node *an = ast_node(k->ast, arm);
    scope_open(k);
    NodeId saved_init = k->lexical_init;
    k->lexical_init = allow_scoped_init ? an->c : 0;
    TypeId st = check_expr(k, an->c, TY_NONE);
    k->lexical_init = saved_init;
    note_value_use(k, an->c, MU_BORROW);
    TypeId ft = find_type(k, st);
    if (ft == TY_NEVER) {                   /* a `void` value is one (3.2) */
        kerr(k, an->c, "type-mismatch", "an `if let` needs a value");
        st = TY_ERROR;
    }
    ArmBinds *ab = arena_alloc(&c->arena, sizeof *ab);
    *ab = (ArmBinds){ .borrowed = scrutinee_borrowed(k, an->c), .mut_ = (an->flags & NF_MUT) != 0, .arm = arm };
    if (ab->mut_ && ft != TY_ERROR)
        mut_operand(k, an->c, an->c);
    move_frame_open(k, arm, an->c);
    if (!ab->borrowed && ft != TY_ERROR && type_is_scoped(c, ft))
        k->mframes.items[k->mframes.len - 1].scoped_if_let = true;
    uint32_t np = ast_list_len(k->ast, an->a), errs = c->error_count;
    for (uint32_t j = 0; j < np; j++)
        check_pattern(k, ast_list(k->ast, an->a)[j], st, ab, 0);
    if (np > 1 && ab->first_binding) {
        kerr(k, ab->first_binding, "binding-in-alternative", "a pattern with alternatives cannot bind names");
        ab->locals.len = 0;
    }
    if (errs == c->error_count && st != TY_ERROR) {
        vec_push(&c->arena, &k->if_lets, arm);
        vec_push(&c->arena, &k->if_lets, else_kw);
    }
    return ab;
}

void if_let_close(Checker *k, struct ArmBinds *ab)
{
    for (uint32_t j = 0; j < ab->locals.len; j++)
        if (k->local_uses.items[ab->locals.items[j]] == 0)
            kerr(k, ab->nodes.items[j], "unused-binding", "the binding `%s` is never used",
                 sym(k, k->body->locals.items[ab->locals.items[j]].name));
    scope_close(k);
    move_frame_close(k);
}

/* ---- Analysis -------------------------------------------------------------------- */

/* Patterns in the normal form of 6.6 ("Checking exhaustiveness"). */
typedef enum MPKind { MP_WILD, MP_RANGE, MP_VARIANT, MP_TUPLE, MP_OPAQUE } MPKind;

typedef struct MPat {
    uint8_t kind;
    unsigned __int128 lo, hi;   /* MP_RANGE: ranks (rank_of), inclusive; empty when lo > hi */
    uint32_t variant;           /* MP_VARIANT: an enum's variant; of a CK_SUM column,
                                   0 null / ok, 1 some / err */
    struct MPat **elems;        /* MP_TUPLE; MP_VARIANT of a CK_SUM column: the
                                   sub-pattern of some, ok and err */
    uint32_t n;
    bool valued;                /* MP_VARIANT of an enum's value variant: n is 1,
                                   elems[0] the pattern of its value */
    ConstValue value;           /* MP_OPAQUE: the literal, or a float range's low end */
    ConstValue value_hi;        /* MP_OPAQUE with variant 1: a float range's high end */
    bool total;                 /* matches every value (6.6): the wildcard, or a
                                   constructor or interval alone complete, with
                                   total sub-patterns */
} MPat;

/* A float literal or range (MP_OPAQUE) also keeps its ends as order keys
 * in lo and hi, so that an arm inside one earlier float range is found
 * unreachable by the interval code (6.6). */
static bool float_pat(const MPat *p)
{
    return p->kind == MP_OPAQUE && p->value.kind == CV_FLOAT;
}

/* An order key of a non-NaN double: IEEE <= on doubles is <= on keys, and
 * -0.0 has the key of 0.0. */
static unsigned __int128 float_key(double f)
{
    uint64_t b;
    if (f == 0)
        f = 0.0;
    memcpy(&b, &f, sizeof b);
    return b >> 63 ? ~b : b | (1ull << 63);
}

/* CK_SUM: an optional (constructors null, of arity 0, and some, of arity
 * 1) or an error union (ok and err, each of arity 1). CK_INTERVAL: an
 * integer type, `char` or `bool`, whose literals and ranges are intervals
 * of ranks. */
typedef enum ColKind { CK_INTERVAL, CK_ENUM, CK_TUPLE, CK_SUM, CK_OPAQUE } ColKind;

/* A row of the matrix, or the rest of one: its patterns as a list, shared
 * by the matrices that specialization makes from it. */
typedef struct Cell {
    MPat *p;
    const struct Cell *next;
} Cell;

/* The column types, as a list in the same way. */
typedef struct TyCell {
    TypeId t;
    const struct TyCell *next;
} TyCell;

enum { MATCH_WORK_LIMIT = 1000000, MATCH_MAX_DEPTH = 10000 };

typedef struct Analysis {
    Checker *k;
    MPat wild;
    uint64_t work;              /* steps of 6.6 so far */
    bool over;                  /* the work exceeded MATCH_WORK_LIMIT */
    bool too_deep;              /* columns nested past MATCH_MAX_DEPTH */
    /* Per enum variant, the epoch of the last U that saw it and its slot
     * there (enum_spec); grown to the largest enum met. */
    uint32_t *stamp, *slot, nstamp, epoch;
} Analysis;

static ColKind col_kind(Compiler *c, TypeId t)
{
    TypeId u = type_underlying(c, t);
    if (type_is_integer(u) || u == TY_CHAR || u == TY_BOOL)
        return CK_INTERVAL;
    if (type_kind(c, u) == TY_ENUM)
        return CK_ENUM;
    if (type_kind(c, u) == TY_TUPLE)
        return CK_TUPLE;
    if (type_kind(c, u) == TY_OPTIONAL || type_kind(c, u) == TY_ERRUNION)
        return CK_SUM;
    return CK_OPAQUE;
}

/* The values of an interval type, numbered from 0 in order (their ranks):
 * the largest rank. `char` leaves out the surrogates, so that every rank
 * is a value (6.6 divides the type's values). */
static unsigned __int128 max_rank(Compiler *c, TypeId t)
{
    TypeId u = type_underlying(c, t);
    if (u == TY_BOOL)
        return 1;
    if (u == TY_CHAR)
        return 0x10FFFF - 0x800;
    uint32_t bits = type_bits(u);
    return bits == 128 ? ~(unsigned __int128)0 : ((unsigned __int128)1 << bits) - 1;
}

/* The rank of value v of interval type t; for `char`, of the first scalar
 * value at or above v (up) or at or below it. */
static unsigned __int128 rank_of(Compiler *c, TypeId t, ConstValue v, bool up)
{
    TypeId u = type_underlying(c, t);
    if (u == TY_CHAR) {
        unsigned __int128 x = v.mag;
        if (x >= 0xD800 && x <= 0xDFFF)
            return up ? 0xD800 : 0xD7FF;
        return x < 0xD800 ? x : x - 0x800;
    }
    if (type_is_signed(u)) {
        unsigned __int128 x = v.neg ? ~v.mag + 1 : v.mag;
        uint32_t bits = type_bits(u);
        unsigned __int128 half = (unsigned __int128)1 << (bits - 1);
        return x + half;        /* mod 2^128: -half maps to 0 */
    }
    return v.mag;
}

static MPat *mk_pat(Analysis *a, uint8_t kind)
{
    MPat *p = arena_alloc(&a->k->c->arena, sizeof *p);
    p->kind = kind;
    return p;
}

static bool lit_value(Checker *k, NodeId lit, ConstValue *v)
{
    if ((k->t->flags[lit] & (NFL_DONE | NFL_BAD)) != NFL_DONE)
        return false;
    *v = k->t->konst[lit];
    return true;
}

static MPat *build_nf(Analysis *a, NodeId p, TypeId t, int depth);

/* Whether constructor or interval m of a column of type t is alone a
 * complete set (6.6, step 2), its sub-patterns aside. */
static bool alone_complete(Analysis *a, const MPat *m, TypeId t)
{
    Compiler *c = a->k->c;
    switch (m->kind) {
    case MP_TUPLE:
        return true;
    case MP_RANGE:
        return m->lo == 0 && m->hi == max_rank(c, t);
    case MP_VARIANT: {
        if (col_kind(c, t) != CK_ENUM)
            return false;
        Decl *dp = decl_get(c, type_decl(c, type_underlying(c, t)));
        bool ext = (dp->attrs & DA_EXTENSIBLE) && !file_in_module(c, a->k->file, dp->module);
        return !ext && dp->count == 1;
    }
    default:
        return false;
    }
}

/* Builds the normal form of AST pattern p against type t, marking total
 * patterns; NULL on error. */
static MPat *build(Analysis *a, NodeId p, TypeId t, int depth)
{
    MPat *m = build_nf(a, p, t, depth);
    if (!m || m->kind == MP_WILD)
        return m;
    if (alone_complete(a, m, t)) {
        bool all = true;
        for (uint32_t i = 0; i < m->n && all; i++)
            all = m->elems[i]->kind == MP_WILD || m->elems[i]->total;
        m->total = all;
    }
    return m;
}

static MPat *build_nf(Analysis *a, NodeId p, TypeId t, int depth)
{
    Checker *k = a->k;
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, p);
    if (depth > 100)
        return NULL;
    TypeId lift = k->t->coerce[p];
    if (lift && type_kind(c, t) == TY_OPTIONAL && lift != t) {
        /* Against `?T`, a pattern but `null` and `_` is some (check_pattern). */
        MPat *m = mk_pat(a, MP_VARIANT);
        m->variant = 1;
        m->n = 1;
        m->elems = arena_alloc(&c->arena, sizeof *m->elems);
        m->elems[0] = build(a, p, type_elem(c, t), depth + 1);
        return m->elems[0] ? m : NULL;
    }
    switch (n->kind) {
    case N_PAT_NULL:
        return mk_pat(a, MP_VARIANT);
    case N_PAT_PATH: case N_PAT_DOT:
        if (k->t->res[p].kind == RES_VARIANT) {
            MPat *m = mk_pat(a, MP_VARIANT);
            m->variant = k->t->res[p].id;
            if (type_kind(c, t) == TY_ERRUNION) {
                m->n = 1;
                m->elems = arena_alloc(&c->arena, sizeof *m->elems);
                m->elems[0] = build(a, n->b, m->variant ? type_err(c, t) : type_elem(c, t), depth + 1);
                if (!m->elems[0])
                    return NULL;
            } else if (type_kind(c, type_underlying(c, t)) == TY_ENUM) {
                Variant *var = decl_variant(c, type_decl(c, type_underlying(c, t)), m->variant);
                if (var->valued) {
                    /* `V(p)`: p against the value; `V` alone as `V(_)` (6.6). */
                    m->valued = true;
                    m->n = 1;
                    m->elems = arena_alloc(&c->arena, sizeof *m->elems);
                    m->elems[0] = n->b ? build(a, n->b, c->prog->fields.items[var->first_field].type, depth + 1)
                                       : &a->wild;
                    if (!m->elems[0])
                        return NULL;
                }
            }
            return m;
        }
        return &a->wild;
    case N_PAT_LIT: case N_PAT_RANGE: {
        ConstValue lo, hi;
        if (!lit_value(k, n->a, &lo))
            return NULL;
        hi = lo;
        if (n->kind == N_PAT_RANGE && !lit_value(k, n->b, &hi))
            return NULL;
        if (col_kind(c, t) != CK_INTERVAL) {
            /* A literal, or a float range, is a constructor of its own
             * (6.6): variant 1 marks a range, value_hi its high end. */
            MPat *m = mk_pat(a, MP_OPAQUE);
            m->value = lo;
            if (n->kind == N_PAT_RANGE) {
                bool empty = lo.kind == CV_FLOAT && hi.kind == CV_FLOAT && !(lo.f <= hi.f);
                if (lo.kind == CV_INT && hi.kind == CV_INT) {
                    bool ln = lo.neg && lo.mag, hn = hi.neg && hi.mag;
                    empty = ln != hn ? hn : (ln ? lo.mag < hi.mag : lo.mag > hi.mag);
                }
                /* Generic Float constants use f64 after universal bound
                 * fitting. Its finer precision detects every range that
                 * can be empty in an admitted float type (6.6, 8.4). */
                if (empty) {
                    kerr(k, p, "empty-range-pattern", "the range pattern is empty: its start is above its end");
                    return NULL;
                }
                m->variant = 1;
                m->value_hi = hi;
            }
            if (lo.kind == CV_FLOAT && hi.kind == CV_FLOAT) {
                m->lo = float_key(lo.f);
                m->hi = float_key(hi.f);
            }
            return m;
        }
        MPat *m = mk_pat(a, MP_RANGE);
        m->lo = rank_of(c, t, lo, true);
        m->hi = rank_of(c, t, hi, false);
        if (n->kind == N_PAT_RANGE && m->lo > m->hi) {
            kerr(k, p, "empty-range-pattern", "the range pattern is empty: its start is above its end");
            return NULL;
        }
        return m;
    }
    case N_PAT_TUPLE: {
        uint32_t ne = ast_list_len(k->ast, n->a);
        MPat *m = mk_pat(a, MP_TUPLE);
        m->n = ne;
        m->elems = arena_alloc(&c->arena, (ne + 1) * sizeof *m->elems);
        bool valid = true;
        for (uint32_t i = 0; i < ne; i++) {
            m->elems[i] = build(a, ast_list(k->ast, n->a)[i], type_list(c, t)[i], depth + 1);
            if (!m->elems[i])
                valid = false;
        }
        return valid ? m : NULL;
    }
    default:
        return NULL;
    }
}

static bool same_opaque(ConstValue x, ConstValue y)
{
    if (x.kind != y.kind)
        return false;
    switch (x.kind) {
    case CV_STR: return x.str == y.str;
    case CV_FLOAT: return x.f == y.f;       /* IEEE: 0.0 is -0.0 (6.6) */
    default: return x.neg == y.neg && x.mag == y.mag;
    }
}

/* Whether two MP_OPAQUE patterns, or an edge and one, are the same
 * constructor: both literals or both float ranges, with equal ends. */
static bool same_opaque_pat(uint32_t va, ConstValue xa, ConstValue ha, uint32_t vb, ConstValue xb, ConstValue hb)
{
    return va == vb && same_opaque(xa, xb) && (!va || same_opaque(ha, hb));
}

/* ---- Exhaustiveness: U of 6.6, with its work counted ---------------------------------
 *
 * Bound: time and memory proportional to the work that 6.6 counts, plus
 * a sort of each interval column (r log r). Specializing reuses the rest
 * of each row (Cell lists), so a row costs its new sub-patterns, not its
 * width; rows are grouped by their head constructor in one pass, so each
 * spec(c, P) costs its own rows; an interval column is swept once over
 * its sorted bounds. The work is at most MATCH_WORK_LIMIT + 1 steps. */

static bool U(Analysis *a, const Cell **rows, uint32_t nr, const TyCell *ty, uint32_t depth);

static const Cell *cons(Analysis *a, MPat *p, const Cell *next)
{
    Cell *x = arena_alloc(&a->k->c->arena, sizeof *x);
    x->p = p;
    x->next = next;
    return x;
}

static const TyCell *tcons(Analysis *a, TypeId t, const TyCell *next)
{
    TyCell *x = arena_alloc(&a->k->c->arena, sizeof *x);
    x->t = t;
    x->next = next;
    return x;
}

/* The rest of row r after its head h, specialized by a constructor of
 * arity `arity`: h's sub-patterns, or as many wildcards, then the rest. */
static const Cell *spec_row(Analysis *a, const Cell *r, uint32_t arity)
{
    const Cell *rest = r->next;
    MPat *h = r->p;
    for (uint32_t i = arity; i-- > 0;)
        rest = cons(a, h->kind == MP_WILD || i >= h->n ? &a->wild : h->elems[i], rest);
    return rest;
}

/* U(spec(c, P)) for a constructor of arity `arity`: the rows `with` whose
 * head is c (or holds it), then the wildcard rows. */
static bool spec_u(Analysis *a, const Cell **with, uint32_t nwith, const Cell **wild, uint32_t nwild,
                   uint32_t arity, const TyCell *sub, const TyCell *rest_ty, uint32_t depth)
{
    const Cell **rows = arena_alloc(&a->k->c->arena, (nwith + nwild + 1) * sizeof *rows);
    uint32_t n = 0;
    for (uint32_t i = 0; i < nwith; i++)
        rows[n++] = spec_row(a, with[i], arity);
    for (uint32_t i = 0; i < nwild; i++)
        rows[n++] = spec_row(a, wild[i], arity);
    /* sub: the sub-column types, a list ending in rest_ty. */
    return U(a, rows, n, sub ? sub : rest_ty, depth + 1);
}

struct Bound {
    unsigned __int128 at;
    uint32_t row;               /* index into the interval rows */
};

static int cmp_bound(const void *x, const void *y)
{
    const struct Bound *p = x, *q = y;
    return p->at < q->at ? -1 : p->at > q->at ? 1 : (p->row > q->row) - (p->row < q->row);
}

static int cmp_u128(const void *x, const void *y)
{
    unsigned __int128 a = *(const unsigned __int128 *)x, b = *(const unsigned __int128 *)y;
    return a < b ? -1 : a > b;
}

/* Step 3 for an interval column, or false when S is not complete. */
static bool interval_u(Analysis *a, const Cell **rows, uint32_t nr, const TyCell *ty, uint32_t depth,
                       bool *complete)
{
    Compiler *c = a->k->c;
    unsigned __int128 top = max_rank(c, ty->t);
    const Cell **iv = arena_alloc(&c->arena, (nr + 1) * sizeof *iv);
    const Cell **wild = arena_alloc(&c->arena, (nr + 1) * sizeof *wild);
    uint32_t ni = 0, nw = 0;
    for (uint32_t i = 0; i < nr; i++) {
        MPat *h = rows[i]->p;
        if (h->kind == MP_WILD)
            wild[nw++] = rows[i];
        else if (h->kind == MP_RANGE && h->lo <= h->hi)
            iv[ni++] = rows[i];
    }
    /* Complete when the intervals cover every rank. */
    struct Bound *starts = arena_alloc(&c->arena, (ni + 1) * sizeof *starts);
    for (uint32_t i = 0; i < ni; i++)
        starts[i] = (struct Bound){ iv[i]->p->lo, i };
    qsort(starts, ni, sizeof *starts, cmp_bound);
    unsigned __int128 next = 0;     /* the first rank not yet covered */
    bool all = false;
    for (uint32_t i = 0; i < ni && !all; i++) {
        MPat *h = iv[starts[i].row]->p;
        if (h->lo > next)
            break;
        if (h->hi == top)
            all = true;
        else if (h->hi + 1 > next)
            next = h->hi + 1;
    }
    *complete = all;
    if (!all)
        return false;
    /* C: the pieces between consecutive bounds. */
    unsigned __int128 *cuts = arena_alloc(&c->arena, (2 * ni + 2) * sizeof *cuts);
    uint32_t nc = 0;
    cuts[nc++] = 0;
    for (uint32_t i = 0; i < ni; i++) {
        cuts[nc++] = iv[i]->p->lo;
        if (iv[i]->p->hi != top)
            cuts[nc++] = iv[i]->p->hi + 1;
    }
    qsort(cuts, nc, sizeof *cuts, cmp_u128);
    struct Bound *ends = arena_alloc(&c->arena, (ni + 1) * sizeof *ends);
    for (uint32_t i = 0; i < ni; i++)
        ends[i] = (struct Bound){ iv[i]->p->hi, i };
    qsort(ends, ni, sizeof *ends, cmp_bound);
    /* Sweep: the active rows hold the current piece. */
    const Cell **active = arena_alloc(&c->arena, (ni + 1) * sizeof *active);
    uint32_t *pos = arena_alloc(&c->arena, (ni + 1) * sizeof *pos);
    uint32_t *who = arena_alloc(&c->arena, (ni + 1) * sizeof *who);
    uint32_t na = 0, si = 0, ei = 0;
    bool any = false;
    for (uint32_t ci = 0; ci < nc; ci++) {
        if (ci > 0 && cuts[ci] == cuts[ci - 1])
            continue;
        unsigned __int128 at = cuts[ci];
        while (si < ni && iv[starts[si].row]->p->lo <= at) {
            uint32_t r = starts[si++].row;
            pos[r] = na;
            who[na] = r;
            active[na++] = iv[r];
        }
        while (ei < ni && ends[ei].at < at) {
            uint32_t r = ends[ei++].row;
            uint32_t p = pos[r];
            na--;
            active[p] = active[na];
            who[p] = who[na];
            pos[who[p]] = p;
        }
        if (spec_u(a, active, na, wild, nw, 0, NULL, ty->next, depth))
            any = true;
        if (a->over || a->too_deep)
            return true;
    }
    return any;
}

/* Step 3 for an enum column, or false when S is not complete. */
static bool enum_u(Analysis *a, const Cell **rows, uint32_t nr, const TyCell *ty, uint32_t depth,
                   bool *complete)
{
    Compiler *c = a->k->c;
    DeclId d = type_decl(c, type_underlying(c, ty->t));
    Decl *dp = decl_get(c, d);
    if (dp->count > a->nstamp) {
        a->nstamp = dp->count * 2;
        a->stamp = arena_alloc(&c->arena, a->nstamp * sizeof *a->stamp);
        a->slot = arena_alloc(&c->arena, a->nstamp * sizeof *a->slot);
        a->epoch = 0;
    }
    uint32_t ep = ++a->epoch;
    uint32_t nd = 0, nw = 0;
    uint32_t *count = arena_alloc(&c->arena, (nr + 1) * sizeof *count);
    for (uint32_t i = 0; i < nr; i++) {
        MPat *h = rows[i]->p;
        if (h->kind != MP_VARIANT) {
            nw++;
            continue;
        }
        if (a->stamp[h->variant] != ep) {
            a->stamp[h->variant] = ep;
            a->slot[h->variant] = nd;
            count[nd++] = 0;
        }
        count[a->slot[h->variant]]++;
    }
    /* Never complete outside the module of an `@extensible` enum (4.7). */
    bool ext = (dp->attrs & DA_EXTENSIBLE) && !file_in_module(c, a->k->file, dp->module);
    *complete = !ext && nd == dp->count;
    if (!*complete)
        return false;
    /* Group the rows by variant (a counting sort), in one pass. */
    uint32_t *at = arena_alloc(&c->arena, (nd + 1) * sizeof *at);
    for (uint32_t i = 0, s = 0; i < nd; i++) {
        at[i] = s;
        s += count[i];
    }
    const Cell **by = arena_alloc(&c->arena, (nr - nw + 1) * sizeof *by);
    const Cell **wild = arena_alloc(&c->arena, (nw + 1) * sizeof *wild);
    uint32_t w = 0;
    uint32_t *fill = arena_alloc(&c->arena, (nd + 1) * sizeof *fill);
    for (uint32_t i = 0; i < nd; i++)
        fill[i] = at[i];
    for (uint32_t i = 0; i < nr; i++) {
        MPat *h = rows[i]->p;
        if (h->kind != MP_VARIANT)
            wild[w++] = rows[i];
        else
            by[fill[a->slot[h->variant]]++] = rows[i];
    }
    bool any = false;
    for (uint32_t i = 0; i < nd; i++) {
        /* A value variant has one sub-column, its value (6.6). */
        Variant *var = decl_variant(c, d, by[at[i]]->p->variant);
        if (var->valued) {
            const TyCell *sub = tcons(a, c->prog->fields.items[var->first_field].type, ty->next);
            if (spec_u(a, by + at[i], count[i], wild, nw, 1, sub, ty->next, depth))
                any = true;
            if (a->over || a->too_deep)
                return true;
            continue;
        }
        if (spec_u(a, by + at[i], count[i], wild, nw, 0, NULL, ty->next, depth))
            any = true;
        if (a->over || a->too_deep)
            return true;
    }
    return any;
}

static bool U(Analysis *a, const Cell **rows, uint32_t nr, const TyCell *ty, uint32_t depth)
{
    Compiler *c = a->k->c;
    if (a->over || a->too_deep)
        return true;
    a->work += nr + 1;
    if (a->work > MATCH_WORK_LIMIT) {
        a->over = true;
        return true;
    }
    if (depth > MATCH_MAX_DEPTH) {
        a->too_deep = true;
        return true;
    }
    if (!ty)
        return nr == 0;
    bool complete = false, r = false;
    switch (col_kind(c, ty->t)) {
    case CK_INTERVAL:
        r = interval_u(a, rows, nr, ty, depth, &complete);
        break;
    case CK_ENUM:
        r = enum_u(a, rows, nr, ty, depth, &complete);
        break;
    case CK_TUPLE: {
        bool any = false;
        for (uint32_t i = 0; i < nr && !any; i++)
            any = rows[i]->p->kind == MP_TUPLE;
        if (!any)
            break;
        complete = true;
        TypeId u = type_underlying(c, ty->t);
        uint32_t ne = type_list_len(c, u);
        const TyCell *sub = ty->next;
        for (uint32_t i = ne; i-- > 0;)
            sub = tcons(a, type_list(c, u)[i], sub);
        r = spec_u(a, rows, nr, NULL, 0, ne, sub, ty->next, depth);
        break;
    }
    case CK_SUM: {
        bool have[2] = { false, false };
        uint32_t nw = 0;
        for (uint32_t i = 0; i < nr; i++) {
            MPat *h = rows[i]->p;
            if (h->kind == MP_VARIANT && h->variant < 2)
                have[h->variant] = true;
            else
                nw++;
        }
        if (!have[0] || !have[1])
            break;
        complete = true;
        TypeId u = type_underlying(c, ty->t);
        bool opt = type_kind(c, u) == TY_OPTIONAL;
        const Cell **wild = arena_alloc(&c->arena, (nw + 1) * sizeof *wild);
        const Cell **with = arena_alloc(&c->arena, (nr + 1) * sizeof *with);
        uint32_t w = 0;
        for (uint32_t i = 0; i < nr; i++)
            if (rows[i]->p->kind != MP_VARIANT)
                wild[w++] = rows[i];
        for (uint32_t v = 0; v < 2 && !a->over && !a->too_deep; v++) {
            uint32_t nwith = 0;
            for (uint32_t i = 0; i < nr; i++)
                if (rows[i]->p->kind == MP_VARIANT && rows[i]->p->variant == v)
                    with[nwith++] = rows[i];
            uint32_t arity = opt && v == 0 ? 0 : 1;
            TypeId st = opt || v == 0 ? type_elem(c, u) : type_err(c, u);
            const TyCell *sub = arity ? tcons(a, st, ty->next) : ty->next;
            if (spec_u(a, with, nwith, wild, nw, arity, sub, ty->next, depth))
                r = true;
        }
        break;
    }
    default:
        break;
    }
    if (complete)
        return r;
    /* Step 4: the default matrix. */
    const Cell **def = arena_alloc(&c->arena, (nr + 1) * sizeof *def);
    uint32_t nd = 0;
    for (uint32_t i = 0; i < nr; i++)
        if (rows[i]->p->kind == MP_WILD)
            def[nd++] = rows[i]->next;
    return U(a, def, nd, ty->next, depth + 1);
}

/* ---- Unreachable arms: covered by one earlier arm ------------------------------------- */

/* Whether p covers q (6.6), both in normal form. Recursion is bounded by
 * the nesting of patterns (build stops at 100). */
static bool covers(const MPat *p, const MPat *q)
{
    if (p->kind == MP_WILD || p->total)
        return true;
    if (q->kind != p->kind)
        return false;
    if (float_pat(p) && float_pat(q))
        return p->lo <= q->lo && q->hi <= p->hi;
    switch (p->kind) {
    case MP_RANGE:
        return p->lo <= q->lo && q->hi <= p->hi;
    case MP_OPAQUE:
        return same_opaque_pat(p->variant, p->value, p->value_hi, q->variant, q->value, q->value_hi);
    case MP_VARIANT:
        if (p->variant != q->variant)
            return false;
        /* fallthrough */
    case MP_TUPLE:
        for (uint32_t i = 0; i < p->n && i < q->n; i++)
            if (!covers(p->elems[i], q->elems[i]))
                return false;
        return true;
    default:
        return false;
    }
}

/* The alternatives of earlier unguarded arms, in a discrimination trie
 * over their patterns in preorder (wildcard, constructor or interval at
 * each step), so that finding one that covers a pattern follows only the
 * edges that can: the wildcard edge, and the edge of the pattern's own
 * constructor, or, for an interval, the edges of the intervals holding it
 * (an interval tree per node, pruned by the largest upper bound). Bound:
 * insertion is the pattern's size times log of a node's intervals; a
 * query visits the stored patterns that cover each prefix of it, which
 * for literals, ranges and variant tables is the pattern's size times a
 * log. */
typedef struct TNode TNode;

typedef struct Iv {
    unsigned __int128 lo, hi, maxhi;
    uint32_t prio;
    struct Iv *l, *r;
    TNode *child;
} Iv;

struct TNode {
    uint32_t id;
    TNode *wild, *tuple, *sum[2];
    Iv *iv;
    Vec(uint32_t) arms;         /* arms with an alternative that ends here */
};

typedef struct Edge {
    uint32_t node;              /* TNode id */
    uint8_t kind;               /* MP_VARIANT or MP_OPAQUE */
    uint32_t variant;
    ConstValue value, value_hi;
    TNode *child;
    struct Edge *next;          /* in the same hash bucket */
} Edge;

typedef struct Trie {
    Analysis *a;
    TNode *root;
    uint32_t nodes, seed;
    Edge **buckets;
    uint32_t nbuckets, nedges;
} Trie;

static TNode *tnode(Trie *t)
{
    TNode *n = arena_alloc(&t->a->k->c->arena, sizeof *n);
    n->id = ++t->nodes;
    return n;
}

static uint64_t edge_hash(uint32_t node, uint8_t kind, uint32_t variant, ConstValue v)
{
    uint64_t h = ((uint64_t)node * 0x9E3779B97F4A7C15ull) ^ kind;
    if (kind == MP_VARIANT) {
        h ^= (uint64_t)variant * 0xC2B2AE3D27D4EB4Full;
    } else {
        uint64_t x;
        if (v.kind == CV_FLOAT) {
            double f = v.f == 0 ? 0.0 : v.f;    /* -0.0 hashes as 0.0 */
            memcpy(&x, &f, sizeof x);
        } else if (v.kind == CV_STR) {
            x = v.str;
        } else {
            x = (uint64_t)v.mag ^ (uint64_t)(v.mag >> 64) ^ v.neg;
        }
        h ^= (x + v.kind) * 0xC2B2AE3D27D4EB4Full;
    }
    h ^= h >> 29;
    return h;
}

static TNode **edge(Trie *t, TNode *n, const MPat *p, bool add)
{
    Compiler *c = t->a->k->c;
    uint64_t h = edge_hash(n->id, p->kind, p->variant, p->value);
    if (t->nbuckets) {
        for (Edge *e = t->buckets[h & (t->nbuckets - 1)]; e; e = e->next)
            if (e->node == n->id && e->kind == p->kind
                && (p->kind == MP_VARIANT ? e->variant == p->variant
                    : same_opaque_pat(e->variant, e->value, e->value_hi, p->variant, p->value, p->value_hi)))
                return &e->child;
    }
    if (!add)
        return NULL;
    if ((t->nedges + 1) * 2 > t->nbuckets) {
        uint32_t nb = t->nbuckets ? t->nbuckets * 2 : 64;
        Edge **b = arena_alloc(&c->arena, nb * sizeof *b);
        for (uint32_t i = 0; i < t->nbuckets; i++) {
            for (Edge *e = t->buckets[i]; e;) {
                Edge *nx = e->next;
                uint64_t eh = edge_hash(e->node, e->kind, e->variant, e->value);
                e->next = b[eh & (nb - 1)];
                b[eh & (nb - 1)] = e;
                e = nx;
            }
        }
        t->buckets = b;
        t->nbuckets = nb;
    }
    Edge *e = arena_alloc(&c->arena, sizeof *e);
    e->node = n->id;
    e->kind = p->kind;
    e->variant = p->variant;
    e->value = p->value;
    e->value_hi = p->value_hi;
    e->next = t->buckets[h & (t->nbuckets - 1)];
    t->buckets[h & (t->nbuckets - 1)] = e;
    t->nedges++;
    return &e->child;
}

static unsigned __int128 iv_max(const Iv *v)
{
    return v ? v->maxhi : 0;
}

static void iv_fix(Iv *v)
{
    v->maxhi = v->hi;
    if (v->l && v->l->maxhi > v->maxhi)
        v->maxhi = v->l->maxhi;
    if (v->r && v->r->maxhi > v->maxhi)
        v->maxhi = v->r->maxhi;
}

static bool iv_less(unsigned __int128 alo, unsigned __int128 ahi, const Iv *b)
{
    return alo < b->lo || (alo == b->lo && ahi < b->hi);
}

/* Splits treap v into the intervals ordered before (lo, hi) and the rest. */
static void iv_split(Iv *v, unsigned __int128 lo, unsigned __int128 hi, Iv **l, Iv **r)
{
    if (!v) {
        *l = *r = NULL;
        return;
    }
    if (iv_less(v->lo, v->hi, &(Iv){ .lo = lo, .hi = hi })) {
        iv_split(v->r, lo, hi, &v->r, r);
        *l = v;
    } else {
        iv_split(v->l, lo, hi, l, &v->l);
        *r = v;
    }
    iv_fix(v);
}

static Iv *iv_merge(Iv *l, Iv *r)
{
    if (!l)
        return r;
    if (!r)
        return l;
    if (l->prio > r->prio) {
        l->r = iv_merge(l->r, r);
        iv_fix(l);
        return l;
    }
    r->l = iv_merge(l, r->l);
    iv_fix(r);
    return r;
}

/* The child of the interval edge [lo, hi] of n, made when missing. */
static TNode **iv_edge(Trie *t, TNode *n, unsigned __int128 lo, unsigned __int128 hi)
{
    for (Iv *v = n->iv; v;) {
        if (v->lo == lo && v->hi == hi)
            return &v->child;
        v = iv_less(lo, hi, v) ? v->l : v->r;
    }
    Iv *x = arena_alloc(&t->a->k->c->arena, sizeof *x);
    x->lo = lo;
    x->hi = hi;
    x->maxhi = hi;
    t->seed = t->seed * 1103515245u + 12345u;
    x->prio = t->seed;
    Iv *l, *r;
    iv_split(n->iv, lo, hi, &l, &r);
    n->iv = iv_merge(iv_merge(l, x), r);
    return &x->child;
}

/* Adds arm `arm`'s alternative q, whose remaining patterns are `rest`. */
static void trie_add(Trie *t, const Cell *rest, uint32_t arm)
{
    TNode *n = t->root;
    while (rest) {
        MPat *p = rest->p;
        TNode **slot;
        rest = rest->next;
        /* A total pattern is stored as the wildcard: it covers what the
         * wildcard does (6.6). */
        switch (p->total ? MP_WILD : p->kind) {
        case MP_WILD:
            slot = &n->wild;
            break;
        case MP_TUPLE:
            slot = &n->tuple;
            break;
        case MP_RANGE:
            slot = iv_edge(t, n, p->lo, p->hi);
            break;
        case MP_OPAQUE:
            slot = float_pat(p) ? iv_edge(t, n, p->lo, p->hi) : edge(t, n, p, true);
            break;
        case MP_VARIANT:
            if (p->n && !p->valued) {
                slot = &n->sum[p->variant & 1];
                break;
            }
            /* fallthrough */
        default:
            slot = edge(t, n, p, true);
            break;
        }
        if (!p->total && (p->kind == MP_TUPLE || (p->kind == MP_VARIANT && p->n)))
            for (uint32_t i = p->n; i-- > 0;)
                rest = cons(t->a, p->elems[i], rest);
        if (!*slot)
            *slot = tnode(t);
        n = *slot;
    }
    if (!n->arms.len || n->arms.items[n->arms.len - 1] != arm)
        vec_push(&t->a->k->c->arena, &n->arms, arm);
}

typedef struct Query {
    Trie *t;
    bool all;                   /* collect every arm, not only find one */
    Vec(uint32_t) found;
    uint32_t *seen, epoch;
    uint32_t steps;
} Query;

static bool trie_find(Query *q, const TNode *n, const Cell *rest, uint32_t depth);

static bool iv_find(Query *q, const Iv *v, const MPat *p, const Cell *rest, uint32_t depth)
{
    if (!v || iv_max(v) < p->hi)
        return false;
    if (iv_find(q, v->l, p, rest, depth))
        return true;
    if (v->lo > p->lo)
        return false;
    if (v->hi >= p->hi && v->child && trie_find(q, v->child, rest, depth + 1))
        return true;
    return iv_find(q, v->r, p, rest, depth);
}

/* Whether a stored alternative covers the patterns `rest` from node n;
 * with q->all, collects every arm that has one. */
static bool trie_find(Query *q, const TNode *n, const Cell *rest, uint32_t depth)
{
    if (!n)
        return false;
    q->steps++;
    if (!rest) {
        if (!n->arms.len)
            return false;
        if (!q->all)
            return true;
        for (uint32_t i = 0; i < n->arms.len; i++) {
            uint32_t arm = n->arms.items[i];
            if (q->seen[arm] != q->epoch) {
                q->seen[arm] = q->epoch;
                vec_push(&q->t->a->k->c->arena, &q->found, arm);
            }
        }
        return false;
    }
    MPat *p = rest->p;
    /* A stored wildcard covers p, skipping it. */
    if (trie_find(q, n->wild, rest->next, depth + 1))
        return true;
    switch (p->kind) {
    case MP_WILD:
        return false;
    case MP_TUPLE: case MP_VARIANT: {
        const TNode *ch;
        if (p->kind == MP_TUPLE)
            ch = n->tuple;
        else if (p->n && !p->valued)
            ch = n->sum[p->variant & 1];
        else {
            TNode **s = edge(q->t, (TNode *)n, p, false);
            ch = s ? *s : NULL;
        }
        if (!ch)
            return false;
        const Cell *sub = rest->next;
        for (uint32_t i = p->n; i-- > 0;)
            sub = cons(q->t->a, p->elems[i], sub);
        return trie_find(q, ch, sub, depth + 1);
    }
    case MP_RANGE:
        return iv_find(q, n->iv, p, rest->next, depth);
    default: {
        if (float_pat(p))
            return iv_find(q, n->iv, p, rest->next, depth);
        TNode **s = edge(q->t, (TNode *)n, p, false);
        return s && trie_find(q, *s, rest->next, depth + 1);
    }
    }
}

/* An `if let` is a `match` with the arms `p` and `_` (6.4): with an `else`,
 * the `_` arm is the `else` block, unreachable when an alternative of the
 * pattern is total, and reported at `else_kw`. */
void analyze_if_let(Checker *k, NodeId arm, NodeId else_kw)
{
    const Node *an = ast_node(k->ast, arm);
    TypeId st = zonk(k, matched_type(k, an->c), 0);
    if (st == TY_ERROR)
        return;
    Analysis a = { 0 };
    a.k = k;
    a.wild.kind = MP_WILD;
    bool total = false;
    for (uint32_t j = 0; j < ast_list_len(k->ast, an->a); j++) {
        MPat *m = build(&a, ast_list(k->ast, an->a)[j], st, 0);
        if (!m)
            return;
        total |= m->kind == MP_WILD || m->total;
    }
    if (else_kw && total)
        kerr(k, else_kw, "unreachable-arm",
             "this `else` can never run: the `if let` pattern matches every value");
}

void analyze_match(Checker *k, NodeId m)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, m);
    if (k->t->flags[m] & NFL_BAD)
        return;
    TypeId st = zonk(k, matched_type(k, n->a), 0);
    if (st == TY_ERROR)
        return;
    Analysis a = { 0 };
    a.k = k;
    a.wild.kind = MP_WILD;
    uint32_t na = ast_list_len(k->ast, n->b);
    /* Normal forms; the rows of P are the alternatives of unguarded arms. */
    MPat ***alts = arena_alloc(&c->arena, (na + 1) * sizeof *alts);
    uint32_t *nalt = arena_alloc(&c->arena, (na + 1) * sizeof *nalt);
    uint32_t nrows = 0;
    for (uint32_t i = 0; i < na; i++) {
        const Node *an = ast_node(k->ast, ast_list(k->ast, n->b)[i]);
        uint32_t np = ast_list_len(k->ast, an->a);
        alts[i] = arena_alloc(&c->arena, (np + 1) * sizeof **alts);
        nalt[i] = np;
        for (uint32_t j = 0; j < np; j++) {
            alts[i][j] = build(&a, ast_list(k->ast, an->a)[j], st, 0);
            if (!alts[i][j])
                return;
        }
        if (!an->b)
            nrows += np;
    }
    /* Unreachable arms (6.6): covered by one earlier arm without a guard. */
    Trie t = { .a = &a, .seed = 2463534242u };
    t.root = tnode(&t);
    Query q = { .t = &t };
    q.seen = arena_alloc(&c->arena, (na + 1) * sizeof *q.seen);
    for (uint32_t i = 0; i < na; i++) {
        NodeId arm = ast_list(k->ast, n->b)[i];
        const Node *an = ast_node(k->ast, arm);
        bool covered = false;
        if (nalt[i] == 1) {
            q.all = false;
            covered = trie_find(&q, t.root, cons(&a, alts[i][0], NULL), 0);
        } else if (nalt[i] > 1) {
            /* The arms that cover the first alternative, then whether one
             * of them covers the others too. */
            q.all = true;
            q.epoch++;
            q.found.len = 0;
            trie_find(&q, t.root, cons(&a, alts[i][0], NULL), 0);
            for (uint32_t f = 0; f < q.found.len && !covered; f++) {
                uint32_t e = q.found.items[f];
                bool all = true;
                for (uint32_t j = 1; j < nalt[i] && all; j++) {
                    bool one = false;
                    for (uint32_t x = 0; x < nalt[e] && !one; x++)
                        one = covers(alts[e][x], alts[i][j]);
                    all = one;
                }
                covered = all;
            }
        }
        if (covered)
            kerr(k, arm, "unreachable-arm", "this arm can never be chosen: an earlier arm covers its values");
        if (!an->b)
            for (uint32_t j = 0; j < nalt[i]; j++)
                trie_add(&t, cons(&a, alts[i][j], NULL), i);
    }
    /* Exhaustiveness: U(P), its work counted and limited (6.6). */
    const Cell **rows = arena_alloc(&c->arena, (nrows + 1) * sizeof *rows);
    uint32_t nr = 0;
    for (uint32_t i = 0; i < na; i++)
        if (!ast_node(k->ast, ast_list(k->ast, n->b)[i])->b)
            for (uint32_t j = 0; j < nalt[i]; j++)
                rows[nr++] = cons(&a, alts[i][j], NULL);
    bool missing = U(&a, rows, nr, tcons(&a, st, NULL), 0);
    if (a.over)
        kerr(k, m, "match-too-complex",
             "checking that this `match` is exhaustive takes more than 1,000,000 steps (6.6); "
             "split it into nested matches, or replace arms that list many combinations by `_`");
    else if (a.too_deep)
        not_implemented(c, k->ast, m, "exhaustiveness of patterns nested this deeply");
    else if (missing)
        kerr(k, m, "non-exhaustive-match", "the `match` does not cover every value of `%s`",
             type_name(c, st));
}
