/* The type checker: expressions (spec chapter 5). See check_internal.h and
 * bootstrap/DESIGN.md section 4. */
#include "check_internal.h"
#include "cname.h"
#include "lower.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>


static TypeId bad(Checker *k, NodeId e)
{
    return set_type(k, e, TY_ERROR);
}

static const char *sym(Checker *k, Sym s)
{
    return sym_text(&k->c->names, s);
}

/* A constant whose value is known now. */
void const_done(Checker *k, NodeId e, ConstValue v)
{
    k->t->flags[e] |= NFL_CONST | NFL_DONE | NFL_TYPED;
    k->t->konst[e] = v;
}

/* Whether e is a constant that an enclosing constant can include. A
 * constant converted to an error union (coerce_to) is not: such values
 * have no ConstValue form, so the enclosing expression is computed at run
 * time. One converted to an optional is (check.c, coerced_const). */
static bool is_const(Checker *k, NodeId e)
{
    if (!(k->t->flags[e] & NFL_CONST))
        return false;
    TypeId w = k->t->coerce[e];
    if (w && type_kind(k->c, find_type(k, w)) == TY_ERRUNION)
        return false;
    return true;
}

static bool is_untyped(Checker *k, NodeId e)
{
    return (k->t->flags[e] & (NFL_UNTYPED | NFL_BAD)) == NFL_UNTYPED;
}

/* ---- Paths: names that may denote modules, types, variants -------------------- */

/* A vector, matrix or complex type (3.3). */
static bool is_simd_type(Compiler *c, TypeId t)
{
    switch (type_kind(c, type_underlying(c, t))) {
    case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX: return true;
    default: return false;
    }
}

/* Whether INDEX node e is `G[...]` or `m.G[...]` for a generic type G,
 * looked up without reporting anything. */
static bool index_names_generic(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *b = ast_node(k->ast, ast_node(k->ast, e)->a);
    uint32_t l;
    NameRef r;
    if (b->kind == N_NAME) {
        if (lookup_local(k, b->a, &l))
            return false;
        r = lookup_file_name(c, k->file, b->a);
    } else if (b->kind == N_MEMBER && ast_node(k->ast, b->a)->kind == N_NAME) {
        Sym m = ast_node(k->ast, b->a)->a;
        if (lookup_local(k, m, &l))
            return false;
        r = lookup_file_name(c, k->file, m);
        if (r.kind != NK_MODULE)
            return false;
        Module *mod = module_get(c, r.id);
        uint32_t d;
        if (!u32map_get(&mod->names, b->b, &d))
            return false;
        r = (NameRef){ NK_DECL, d };
    } else {
        return false;
    }
    if (r.kind != NK_DECL)
        return false;
    uint8_t dk = decl_get(c, r.id)->kind;
    return (dk == DK_STRUCT || dk == DK_ENUM || dk == DK_UNION
            || (dk == DK_ALIAS && c->files.items[k->file]->generated)) && decl_get(c, r.id)->ntparams;
}

/* Whether INDEX node e is `T[...]` or `m.T[...]` for a type T that is not
 * generic, whose type arguments are `type-argument-count` (8.2); looked
 * up without reporting anything. *name is T. */
static bool index_names_plain_type(Checker *k, NodeId e, Sym *name)
{
    Compiler *c = k->c;
    const Node *b = ast_node(k->ast, ast_node(k->ast, e)->a);
    uint32_t l, ti;
    NameRef r;
    if (b->kind == N_NAME) {
        if (!(b->flags & NF_OUTER) && (lookup_local(k, b->a, &l) || checker_tparam(k, b->a, &ti)))
            return false;
        r = lookup_file_name(c, k->file, b->a);
        *name = b->a;
        if (r.kind == NK_TYPE)
            return !c->files.items[k->file]->generated;
    } else if (b->kind == N_MEMBER && ast_node(k->ast, b->a)->kind == N_NAME) {
        Sym m = ast_node(k->ast, b->a)->a;
        if (lookup_local(k, m, &l))
            return false;
        r = lookup_file_name(c, k->file, m);
        if (r.kind != NK_MODULE)
            return false;
        uint32_t d;
        if (!u32map_get(&module_get(c, r.id)->names, b->b, &d))
            return false;
        r = (NameRef){ NK_DECL, d };
        *name = b->b;
    } else {
        return false;
    }
    if (r.kind != NK_DECL)
        return false;
    uint8_t dk = decl_get(c, r.id)->kind;
    return (dk == DK_STRUCT || dk == DK_ENUM || dk == DK_UNION || dk == DK_DISTINCT || dk == DK_ALIAS)
           && !decl_get(c, r.id)->ntparams;
}

static bool pred_provides(Checker *k, TypeId t, Sym name);



/* Associated functions and methods through a parameter's bound (4.3,
 * 8.1: `U.mk()`, `U.size(x)`, the receiver then the first argument), or
 * associated functions through an open structural type whose elements
 * carry that bound. A concrete instance resolves the same path to its
 * generated ordinary function. */
static bool constrained_static_method(Checker *k, TypeId t, Sym name, IfaceMethod *out)
{
    Compiler *c = k->c;
    if (type_kind(c, t) == TY_PARAM)
        return param_method(k, t, name, out);
    TypeId iface = type_iface(c, 0, PI_DECODE, NULL, 0);
    return type_is_open(c, t) && iface_method(c, iface, t, name, out)
           && !out->has_self && satisfies(c, vis_file(k), t, iface);
}

/* A generic type named without its type arguments: they are written at
 * every use (8.2). */
static Path generic_unwritten(Checker *k, NodeId e, DeclId d)
{
    const Decl *dp = decl_get(k->c, d);
    kerr(k, e, "type-argument-count", "`%s` takes %u type argument%s, written after its name (8.2)",
         sym(k, dp->name), dp->ntparams, dp->ntparams == 1 ? "" : "s");
    return (Path){ P_ERROR, 0, 0 };
}

static bool is_simd_constructor(Checker *k, NodeId e);

Path resolve_path(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    Path p = { P_VALUE, 0, 0 };
    if (k->t->flags[e] & NFL_VALUEPATH)
        return p;
    if (n->kind == N_NAME) {
        uint32_t l;
        if (!(n->flags & NF_OUTER) && lookup_local(k, n->a, &l))
            return (Path){ P_LOCAL, l, 0 };
        uint32_t ti;
        if (!(n->flags & NF_OUTER) && checker_tparam(k, n->a, &ti)) {
            const TParam *tp = &decl_get(c, k->generic)->tparams[ti];
            if (tp->const_type)
                return (Path){ P_CONST_PARAM, ti, tp->const_type };
            return (Path){ P_TYPE, 0, k->subst ? k->subst[ti] : type_param(c, k->generic, ti) };
        }
        NameRef r = lookup_file_name(c, k->file, n->a);
        switch (r.kind) {
        case NK_DECL: {
            program_resolve_decl(c, r.id);
            note_use(c, k->ast, e, r.id);
            Decl *d = decl_get(c, r.id);
            switch (d->kind) {
            case DK_STRUCT: case DK_ENUM: case DK_UNION: case DK_DISTINCT: case DK_ALIAS:
                /* A generic type without its arguments (8.2). */
                if (d->ntparams && d->type != TY_ERROR)
                    return generic_unwritten(k, e, r.id);
                return (Path){ P_TYPE, r.id, d->type };
            case DK_INTERFACE:
                not_implemented(c, k->ast, e, "interfaces");
                return (Path){ P_ERROR, 0, 0 };
            default:
                return (Path){ P_DECL, r.id, 0 };
            }
        }
        case NK_MODULE: return (Path){ P_MODULE, r.id, 0 };
        case NK_TYPE:
            if (c->files.items[k->file]->generated && !strncmp(sym(k, n->a), "\001bhop_type_", 11))
                return (Path){ P_TYPE, 0, resolve_local_type(k, e) };
            return (Path){ P_TYPE, 0, r.id };
        case NK_BUILTIN: return (Path){ P_BUILTIN, r.id, 0 };
        case NK_BUILTIN_NS: return (Path){ P_BUILTIN_NS, 0, 0 };
        default:
            if (r.id == 0)
                kerr(k, e, "undefined-name", "`%s` is not declared", sym(k, n->a));
            return (Path){ P_ERROR, 0, 0 };
        }
    }
    if (n->kind != N_MEMBER)
        return p;
    NodeId base = n->a;
    uint16_t bk = ast_node(k->ast, base)->kind;
    Path bp;
    Sym plain = 0;
    if ((bk == N_INDEX && index_names_generic(k, base)) || is_simd_constructor(k, base)) {
        /* `G[args].member` or `vec[T, N].member`: a member of an instantiation. */
        TypeId t = resolve_local_type(k, base);
        bp = (Path){ t == TY_ERROR ? P_ERROR : P_TYPE, 0, t };
    } else if (bk == N_INDEX && index_names_plain_type(k, base, &plain)) {
        /* `Point[i32].origin`: type arguments for a type that is not
         * generic (8.2). */
        kerr(k, base, "type-argument-count", "`%s` is not generic: it takes no type arguments", sym(k, plain));
        return (Path){ P_ERROR, 0, 0 };
    } else {
        if (bk != N_NAME && bk != N_MEMBER)
            return p;
        if (!enter(k, e))
            return (Path){ P_ERROR, 0, 0 };
        bp = resolve_path(k, base);
        leave(k);
    }
    switch (bp.kind) {
    case P_ERROR:
        return bp;
    case P_MODULE: {
        DeclId d = 0;
        if (e == k->callee_path) {
            /* A private function called: `not-public` when the call fits
             * it (diagnostics.md, check_call_to). */
            Module *mod = c->prog->modules.items[bp.id];
            uint32_t md;
            if (u32map_get(&mod->names, n->b, &md) && !decl_get(c, md)->pub
                && !file_in_module(c, k->file, bp.id) && decl_get(c, md)->kind == DK_FN) {
                d = md;
                k->priv_at = e;
                k->priv_d = d;
            }
        }
        if (!d)
            d = lookup_module_member(c, bp.id, n->b, k->file, ast_span(k->ast, e));
        if (!d)
            return (Path){ P_ERROR, 0, 0 };
        program_resolve_decl(c, d);
        note_use(c, k->ast, e, d);
        Decl *dp = decl_get(c, d);
        switch (dp->kind) {
        case DK_STRUCT: case DK_ENUM: case DK_UNION: case DK_DISTINCT: case DK_ALIAS:
            if (dp->ntparams && dp->type != TY_ERROR)
                return generic_unwritten(k, e, d);
            return (Path){ P_TYPE, d, dp->type };
        case DK_INTERFACE:
            not_implemented(c, k->ast, e, "interfaces");
            return (Path){ P_ERROR, 0, 0 };
        default:
            return (Path){ P_DECL, d, 0 };
        }
    }
    case P_BUILTIN: {
        const char *mn = sym(k, n->b);
        if (bp.id == BI_SUBGROUP) {
            if (strcmp(mn, "sum") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_SUM, 0 };
            if (strcmp(mn, "barrier") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_BARRIER, 0 };
            if (strcmp(mn, "max") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_MAX, 0 };
            if (strcmp(mn, "min") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_MIN, 0 };
            if (strcmp(mn, "broadcast") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_BROADCAST, 0 };
            if (strcmp(mn, "count") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_COUNT, 0 };
            if (strcmp(mn, "prefix_count") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_PREFIX_COUNT, 0 };
            if (strcmp(mn, "lane") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_LANE, 0 };
            if (strcmp(mn, "index") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_INDEX, 0 };
            if (strcmp(mn, "size") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_SIZE, 0 };
            if (strcmp(mn, "mma") == 0) return (Path){ P_BUILTIN, BI_SUBGROUP_MMA, 0 };
            kerr(k, e, "unknown-member", "`subgroup` has no operation `%s`", mn);
            return (Path){ P_ERROR, 0, 0 };
        }
        if (bp.id == BI_WORKGROUP) {
            if (strcmp(mn, "subgroup_count") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_SUBGROUP_COUNT, 0 };
            if (strcmp(mn, "barrier") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_BARRIER, 0 };
            if (strcmp(mn, "sum") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_SUM, 0 };
            if (strcmp(mn, "max") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_MAX, 0 };
            if (strcmp(mn, "min") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_MIN, 0 };
            if (strcmp(mn, "id_x") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_ID_X, 0 };
            if (strcmp(mn, "id_y") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_ID_Y, 0 };
            if (strcmp(mn, "id_z") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_ID_Z, 0 };
            if (strcmp(mn, "local_id_x") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_LOCAL_ID_X, 0 };
            if (strcmp(mn, "local_id_y") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_LOCAL_ID_Y, 0 };
            if (strcmp(mn, "local_id_z") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_LOCAL_ID_Z, 0 };
            if (strcmp(mn, "local_index") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_LOCAL_INDEX, 0 };
            if (strcmp(mn, "size_x") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_SIZE_X, 0 };
            if (strcmp(mn, "size_y") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_SIZE_Y, 0 };
            if (strcmp(mn, "size_z") == 0) return (Path){ P_BUILTIN, BI_WORKGROUP_SIZE_Z, 0 };
            kerr(k, e, "unknown-member", "`workgroup` has no operation `%s`", mn);
            return (Path){ P_ERROR, 0, 0 };
        }
        kerr(k, e, "undefined-name", "a builtin has no members");
        return (Path){ P_ERROR, 0, 0 };
    }
    case P_TYPE: {
        TypeId t = bp.type;
        if (t == TY_ERROR)
            return (Path){ P_ERROR, 0, 0 };
        {
            /* `T.MIN` and `T.MAX` of an integer type, also a type
             * parameter `T: Integer` (3.2). */
            const char *m = sym(k, n->b);
            bool lim = !strcmp(m, "MIN") || !strcmp(m, "MAX");
            if (lim && (type_is_integer(t)
                        || (type_kind(c, t) == TY_PARAM
                            && satisfies(c, vis_file(k), t, type_iface(c, 0, PI_INTEGER, NULL, 0)))))
                return (Path){ P_INT_LIMIT, m[1] == 'A', t };
        }
        if (type_kind(c, t) == TY_PARAM) {
            /* `T.f`: a function without a receiver that T's constraints
             * provide (8.1). */
            IfaceMethod im;
            if (constrained_static_method(k, t, n->b, &im))
                return (Path){ P_PARAM_FN, n->b, t };
            kerr(k, e, "unknown-member", "`%s` has no associated function `%s`", type_name(c, t), sym(k, n->b));
            return (Path){ P_ERROR, 0, 0 };
        }
        if (t == TY_CSTR && strcmp(sym(k, n->b), "from_ptr") == 0)
            return (Path){ P_BUILTIN, BI_CSTR_FROM_PTR, 0 };      /* a built-in (13.1) */
        if (type_kind(c, type_underlying(c, t)) == TY_VECTOR) {
            const char *mn = sym(k, n->b);
            if (strcmp(mn, "from_array") == 0)
                return (Path){ P_BUILTIN, BI_VEC_FROM_ARRAY, t };
            if (strcmp(mn, "load") == 0)
                return (Path){ P_BUILTIN, BI_VEC_LOAD, t };
            if (strcmp(mn, "store") == 0)
                return (Path){ P_BUILTIN, BI_VEC_STORE, t };
            if (strcmp(mn, "zip_lo") == 0)
                return (Path){ P_BUILTIN, BI_VEC_ZIP_LO, t };
            if (strcmp(mn, "zip_hi") == 0)
                return (Path){ P_BUILTIN, BI_VEC_ZIP_HI, t };
            if (strcmp(mn, "sqrt") == 0)
                return (Path){ P_BUILTIN, BI_VEC_SQRT, t };
            if (strcmp(mn, "abs") == 0)
                return (Path){ P_BUILTIN, BI_VEC_ABS, t };
            if (strcmp(mn, "floor") == 0)
                return (Path){ P_BUILTIN, BI_VEC_FLOOR, t };
            if (strcmp(mn, "min") == 0)
                return (Path){ P_BUILTIN, BI_VEC_MIN, t };
            if (strcmp(mn, "max") == 0)
                return (Path){ P_BUILTIN, BI_VEC_MAX, t };
        }
        if (type_kind(c, type_underlying(c, t)) == TY_TILE) {
            const char *mn = sym(k, n->b);
            if (strcmp(mn, "zero") == 0)
                return (Path){ P_BUILTIN, BI_TILE_ZERO, t };
            if (strcmp(mn, "fill") == 0)
                return (Path){ P_BUILTIN, BI_TILE_FILL, t };
            if (strcmp(mn, "load") == 0)
                return (Path){ P_BUILTIN, BI_TILE_LOAD, t };
            if (strcmp(mn, "load_t") == 0)
                return (Path){ P_BUILTIN, BI_TILE_LOAD_T, t };
            if (strcmp(mn, "load_or") == 0)
                return (Path){ P_BUILTIN, BI_TILE_LOAD_OR, t };
            if (strcmp(mn, "load_t_or") == 0)
                return (Path){ P_BUILTIN, BI_TILE_LOAD_T_OR, t };
            if (strcmp(mn, "load_packed") == 0)
                return (Path){ P_BUILTIN, BI_TILE_LOAD_PACKED, t };
            if (strcmp(mn, "load_t_packed") == 0)
                return (Path){ P_BUILTIN, BI_TILE_LOAD_T_PACKED, t };
            kerr(k, e, "unknown-member", "`%s` has no associated function `%s`", type_name(c, t), mn);
            return (Path){ P_ERROR, 0, 0 };
        }
        if (type_kind(c, t) == TY_ENUM) {
            int32_t v = decl_member_index(c, type_decl(c, t), n->b);
            if (v >= 0)
                return (Path){ P_VARIANT, (uint32_t)v, t };
        }
        DeclId owner = type_kind(c, t) >= TY_STRUCT && type_kind(c, t) <= TY_DISTINCT ? type_decl(c, t)
                     : builtin_method_owner(c, t, n->b);
        if (owner && decl_get(c, owner)->generic)
            owner = decl_get(c, owner)->generic;
        DeclId md = owner ? lookup_method(c, owner, n->b) : 0;
        if (md && md == decl_get(c, owner)->drop) {
            kerr(k, e, "drop-called-directly", "`drop` is called only by the compiler: it cannot be called or named");
            return (Path){ P_ERROR, 0, 0 };
        }
        if (md && owner == c->prog->map_decl && !strcmp(sym(k, n->b), "get") && type_kind(c, t) == TY_STRUCT) {
            const Decl *inst = decl_get(c, type_decl(c, t));
            if (inst->targs && type_class(c, find_type(k, inst->targs[1])) >= TC_OWNED) {
                kerr(k, e, "move-out-of-place", "`Map.get` requires a copyable value type (plain, `str`, or `shared`); for owned values use `get_ref` or `with`");
                return (Path){ P_ERROR, 0, 0 };
            }
        }
        if (md) {
            /* `T.m`: an associated function, or a method called or used
             * through its type (4.3). */
            Decl *mp = decl_get(c, md);
            if (!mp->pub && !private_method_visible(c, k->file, mp->module) && !k->subst) {
                if (e == k->callee_path) {
                    /* Called: `not-public` when the call fits it. */
                    k->priv_at = e;
                    k->priv_d = md;
                } else {
                    kerr(k, e, "not-public", "`%s.%s` is not public", type_name(c, t), sym(k, n->b));
                    return (Path){ P_ERROR, 0, 0 };
                }
            }
            note_use(c, k->ast, e, md);
            return (Path){ P_DECL, md, t };
        }
        if (strcmp(sym(k, n->b), "check") == 0) {
            DeclId rd = bp.id;
            if (!rd && type_kind(c, t) == TY_DISTINCT)
                rd = type_decl(c, t);
            if (rd && decl_get(c, rd)->is_refinement)
                return (Path){ P_BUILTIN, BI_REFINE_CHECK, rd };
        }
        {
            /* `T.clone(x)`, `T.eq(a, b)`, `T.cmp(a, b)` of a type that has
             * them built in (8.5), called through the type. */
            const char *m = sym(k, n->b);
            if ((strcmp(m, "clone") == 0 || strcmp(m, "eq") == 0 || strcmp(m, "cmp") == 0)
                && pred_provides(k, t, n->b))
                return (Path){ P_PRED_METHOD, n->b, t };
        }
        IfaceMethod constrained;
        if (constrained_static_method(k, t, n->b, &constrained))
            return (Path){ P_PARAM_FN, n->b, t };
        if (!c->prog->hasher_decl && strcmp(sym(k, n->b), "hash") == 0)
            kerr(k, e, "unknown-member", "`%s` has no member `hash`: `hash` takes the `Hasher` that std/hash "
                 "declares, and no module of this program imports std/hash", type_name(c, t));
        else
            kerr(k, e, "unknown-member", "`%s` has no member `%s`", type_name(c, t), sym(k, n->b));
        return (Path){ P_ERROR, 0, 0 };
    }
    case P_BUILTIN_NS: {
        /* `builtin.<name>`: the predeclared name, even where the module
         * hides it (4.1). */
        /* The safe constructor shares Str.from_utf8's validator, error
         * type and ordinary function-call checking, even under shadowing. */
        if (!strcmp(sym(k, n->b), "from_utf8") && c->prog->str_owner) {
            DeclId d = lookup_method(c, c->prog->str_owner, n->b);
            if (d) {
                program_resolve_decl(c, d);
                note_use(c, k->ast, e, d);
                return (Path){ P_DECL, d, 0 };
            }
        }
        NameRef r = lookup_universe(c, n->b);
        if (r.kind == NK_TYPE)
            return (Path){ P_TYPE, 0, r.id };
        Builtin sb = std_builtin(c, k->file, n->b);
        if (sb != BI_NONE && sb != BI_BUF && r.kind == NK_NONE)
            return (Path){ P_BUILTIN, sb, 0 };
        if (r.kind == NK_BUILTIN)
            return (Path){ P_BUILTIN, r.id, 0 };
        kerr(k, e, "undefined-name", "`builtin` has no member `%s`", sym(k, n->b));
        return (Path){ P_ERROR, 0, 0 };
    }
    default:
        k->t->flags[e] |= NFL_VALUEPATH;
        return p;
    }
}

/* ---- Places ------------------------------------------------------------------ */

void check_var_access(Checker *k, NodeId use, DeclId d)
{
    Compiler *c = k->c;
    if (decl_get(c, d)->kind == DK_VAR || decl_get(c, d)->kind == DK_TASK_LOCAL)
        k->impure_seen = true;
    /* The first read of a `once let` runs its initializer: pure code may
     * read one whose initializer is pure (4.6, 14.1). */
    bool in_once = k->fn && decl_get(c, k->fn)->kind == DK_ONCE_LET;
    if (decl_get(c, d)->kind == DK_ONCE_LET && (k->pure || k->contract || in_once)) {
        check_once_let(c, d);
        if (k->cs->decl_bad[d]) {
            k->impure_seen = true;
            if (k->pure || k->contract)
                kerr(k, use, "impure-operation",
                     "pure and hermetic code cannot read `%s`, whose initializer is not hermetic code", sym(k, decl_get(c, d)->name));
        }
    }
    if ((decl_get(k->c, d)->kind == DK_VAR || decl_get(k->c, d)->kind == DK_TASK_LOCAL) && k->pure)
        kerr(k, use, "impure-operation", "pure and hermetic code cannot access the module-level var `%s`",
             sym(k, decl_get(k->c, d)->name));
    if ((decl_get(k->c, d)->kind == DK_VAR || (decl_get(k->c, d)->attrs & DA_EXTERN)) && k->unsafe_depth == 0 && k->fn)
        kerr(k, use, "unsafe-required", "access to the module-level var `%s` requires `unsafe`",
             sym(k, decl_get(k->c, d)->name));
}

static bool managed_capture(Checker *k, uint32_t l);

/* The source of view expression e (3.6): the place, or the slice or view,
 * that its slices, view makers, blocks, lines and transposes start from;
 * 0 when e is not a view expression. */
NodeId view_expr_source(Checker *k, NodeId e)
{
    bool view = false;
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (n->kind == N_PAREN && !is_auto_deref(k, n->a)) {
            e = n->a;
            continue;
        }
        if (n->kind == N_INDEX) {
            bool ranged = false;
            for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
                ranged |= ast_node(k->ast, ast_list(k->ast, n->b)[i])->kind == N_RANGE;
            if (ranged) {
                e = n->a;
                view = true;
                continue;
            }
        }
        if (n->kind == N_CALL && ast_node(k->ast, n->a)->kind == N_MEMBER) {
            Res r = k->t->res[n->a];
            if (r.kind == RES_BUILTIN_METHOD && (r.id == BM_RESHAPE || r.id == BM_RESHAPE_COL || r.id == BM_STRIDED
                                                 || r.id == BM_TRANSPOSE)) {
                e = ast_node(k->ast, n->a)->a;
                view = true;
                continue;
            }
        }
        break;
    }
    return view ? e : 0;
}

/* Whether the source src of a view expression can be changed (3.6): a
 * mutable slice or view, or a mutable place of an array or List. */
PlaceStatus view_source_status(Checker *k, NodeId src, NodeId *module_var)
{
    Compiler *c = k->c;
    TypeId t = find_type(k, is_auto_deref(k, src) ? k->t->coerce[src] : k->t->type[src]);
    if (type_kind(c, t) == TY_SLICE || type_kind(c, t) == TY_VIEW)
        return type_get(c, t)->flags & TYF_MUT ? PS_MUTABLE : PS_IMMUTABLE;
    bool sb = false;
    if (t == TY_STR || (std_seq_elem(c, t, &sb) && sb))
        return PS_IMMUTABLE;
    return place_status(k, src, module_var);
}

PlaceStatus place_status(Checker *k, NodeId e, NodeId *module_var)
{
    Compiler *c = k->c;
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (is_auto_deref(k, e)) {
            /* The target of a reference: mutable through `&mut` (7.3),
             * never through a `shared` (7.7). */
            TypeId rt = find_type(k, k->t->type[e]);
            if (type_kind(c, rt) == TY_BORROW && type_kind(c, find_type(k, type_elem(c, rt))) == TY_SHARED
                && type_kind(c, find_type(k, k->t->coerce[e])) != TY_SHARED)
                rt = find_type(k, type_elem(c, rt));    /* `&shared T` to T: an object */
            if (type_kind(c, rt) == TY_SHARED)
                return PS_IMMUTABLE;
            if (type_kind(c, rt) == TY_PTR)
                return type_get(c, rt)->flags & TYF_CONST ? PS_IMMUTABLE : PS_MUTABLE;
            return type_get(c, rt)->flags & TYF_MUT ? PS_MUTABLE : PS_IMMUTABLE;
        }
        if (k->t->flags[e] & NFL_UNWRAP)
            return PS_NOT_PLACE;        /* an unwrap of `try` is a value (9.3) */
        switch (n->kind) {
        case N_PAREN:
            e = n->a;
            continue;
        case N_UNWRAP:
            /* `a!` is a place when `a` is; the value inside a chain's
             * optional is not mutable, as a `let` (5.5). */
            if (n->flags & NF_CHAIN)
                return PS_IMMUTABLE;
            e = n->a;
            if (ast_node(k->ast, e)->kind == N_CALL && !is_auto_deref(k, e))
                return PS_CALL_RESULT;
            continue;
        case N_NAME: case N_SELF_VALUE: {
            Res r = k->t->res[e];
            if (r.kind == RES_LOCAL) {
                LocalInfo *l = &k->body->locals.items[r.id];
                if (l->kind == LK_CONST)
                    return PS_NOT_PLACE;
                if (managed_capture(k, r.id))
                    return PS_IMMUTABLE;
                return l->mutable_ ? PS_MUTABLE : PS_IMMUTABLE;
            }
            if (r.kind == RES_DECL) {
                Decl *d = decl_get(c, r.id);
                if (d->kind == DK_VAR || d->kind == DK_TASK_LOCAL) {
                    if (module_var && d->kind == DK_VAR)
                        *module_var = e;
                    return PS_MUTABLE;
                }
                if (d->kind == DK_LET || d->kind == DK_ONCE_LET)
                    return PS_IMMUTABLE;
            }
            return PS_NOT_PLACE;
        }
        case N_MEMBER: case N_TUPLE_INDEX:
            if (k->t->res[e].kind == RES_SWIZZLE && !swizzle_is_place(k->t->res[e]))
                return PS_NOT_PLACE;
            if (k->t->res[e].kind != RES_FIELD && k->t->res[e].kind != RES_TUPLE_FIELD
                && k->t->res[e].kind != RES_SWIZZLE) {
                if (k->t->res[e].kind == RES_DECL) {
                    Decl *d = decl_get(c, k->t->res[e].id);
                    if (d->kind == DK_VAR || d->kind == DK_TASK_LOCAL) {
                        if (module_var && d->kind == DK_VAR)
                            *module_var = e;
                        return PS_MUTABLE;
                    }
                    if (d->kind == DK_LET || d->kind == DK_ONCE_LET)
                        return PS_IMMUTABLE;
                }
                return PS_NOT_PLACE;
            }
            e = n->a;
            if (ast_node(k->ast, e)->kind == N_CALL && !is_auto_deref(k, e))
                return PS_CALL_RESULT;
            continue;
        case N_INDEX: {
            TypeId bt = find_type(k, k->t->type[n->a]);
            /* An element of a view expression is read-only, and mutable
             * where `mut` is written on it when the source is (3.6, 5.7). */
            NodeId vsrc = view_expr_source(k, n->a);
            if (vsrc && !view_expr_source(k, e))
                return k->in_mut_arg || k->for_mut ? view_source_status(k, vsrc, module_var) : PS_IMMUTABLE;
            if (type_kind(c, bt) == TY_VIEW)
                return type_get(c, bt)->flags & TYF_MUT ? PS_MUTABLE : PS_IMMUTABLE;
            /* Mutable only through IndexMut[T] (5.7): not a `str`'s or a
             * StringBuilder's bytes. */
            SeqCaps sc;
            seq_caps(c, vis_file(k), bt, &sc);
            if (sc.index == SQ_AT && !k->index_quiet) {
                /* It may be reached through `at_mut` (DF_INDEX_AT). */
                uint32_t use = 0;
                u32map_get(&k->index_use, e, &use);
                u32map_put(&c->arena, &k->index_use, e, use | 1);
            }
            if (sc.index == SQ_SLICE) {
                /* An element of a slice of a place, `a[i..j][k]`, is an
                 * element of the place (5.7, 11.6). */
                NodeId sl = n->a;
                while (ast_node(k->ast, sl)->kind == N_PAREN)
                    sl = ast_node(k->ast, sl)->a;
                const Node *sn = ast_node(k->ast, sl);
                if (sn->kind == N_INDEX && ast_list_len(k->ast, sn->b) == 1
                    && ast_node(k->ast, ast_list(k->ast, sn->b)[0])->kind == N_RANGE && !is_auto_deref(k, sl)) {
                    SeqCaps whole;
                    seq_caps(c, vis_file(k), find_type(k, k->t->type[sn->a]), &whole);
                    if (whole.index == SQ_SLICE || whole.index == SQ_ARRAY) {
                        e = sl;
                        continue;
                    }
                }
            }
            if (sc.index == SQ_SLICE)
                return sc.index_mut ? PS_MUTABLE : PS_IMMUTABLE;
            if (sc.index != SQ_NONE && !sc.index_mut)
                return PS_IMMUTABLE;
            e = n->a;
            if (ast_node(k->ast, e)->kind == N_CALL && !is_auto_deref(k, e))
                return PS_CALL_RESULT;
            continue;
        }
        case N_UNARY: {
            /* `*p`: writable through a `*T` (13.1). */
            TypeId pt = n->op == UOP_DEREF ? find_type(k, k->t->type[n->a]) : TY_NONE;
            if (pt && type_kind(c, pt) == TY_PTR)
                return type_get(c, pt)->flags & TYF_CONST ? PS_IMMUTABLE : PS_MUTABLE;
            if (pt && box_target(c, pt)) {
                e = n->a;           /* `*b`: as mutable as b (3.4) */
                continue;
            }
            return PS_NOT_PLACE;
        }
        default:
            return PS_NOT_PLACE;
        }
    }
    return PS_NOT_PLACE;
}

/* The slug of an error for a write to, or a mutable borrow of, place e
 * that is not mutable: `chain-not-assignable` when e is reached through
 * an optional chain and not through a reference (5.5), else slug. */
const char *immutable_slug(Checker *k, NodeId e, const char *slug)
{
    for (int guard = 0; guard < 100000; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (is_auto_deref(k, e) || (k->t->flags[e] & NFL_UNWRAP))
            return slug;
        switch (n->kind) {
        case N_CHAIN:
            return "chain-not-assignable";
        case N_UNWRAP:
            if (n->flags & NF_CHAIN)
                return "chain-not-assignable";
            e = n->a;
            continue;
        case N_PAREN: case N_MEMBER: case N_TUPLE_INDEX: case N_INDEX:
            e = n->a;
            continue;
        default:
            return slug;
        }
    }
    return slug;
}

/* Whether e, a place that is written or lent mutably, is an optional
 * chain, which is not a place (5.5): then checked as a value and
 * reported `chain-not-assignable` at `at`. */
bool chain_target(Checker *k, NodeId e, NodeId at)
{
    NodeId x = e;
    for (int guard = 0; guard < 100000 && ast_node(k->ast, x)->kind == N_PAREN; guard++)
        x = ast_node(k->ast, x)->a;
    if (ast_node(k->ast, x)->kind != N_CHAIN)
        return false;
    check_expr(k, e, TY_NONE);
    kerr(k, at, "chain-not-assignable", "an optional chain is a value, not a place: it cannot be assigned or "
         "lent mutably; test the optional with `if let`, or unwrap it with `!`");
    return true;
}

static bool parallel_capture(Checker *k, uint32_t l)
{
    for (uint32_t i = k->lits.len; i-- > 0;) {
        const ClosureInfo *ci = &k->body->closures.items[k->lits.items[i]];
        if (l >= ci->first_local)
            return false;
        if (ci->parallel)
            return true;
    }
    return false;
}

static uint32_t parallel_root_local(Checker *k, NodeId e)
{
    for (;;) {
        const Node *n = ast_node(k->ast, e);
        switch (n->kind) {
        case N_PAREN: case N_UNWRAP:
            e = n->a;
            continue;
        case N_MEMBER: case N_TUPLE_INDEX: case N_INDEX:
            e = n->a;
            continue;
        case N_NAME: case N_SELF_VALUE: {
            Res r = k->t->res[e];
            if (r.kind == RES_LOCAL && k->body->locals.items[r.id].kind != LK_CONST
                && parallel_capture(k, r.id))
                return r.id;
            return UINT32_MAX;
        }
        default:
            return UINT32_MAX;
        }
    }
}

/* A write to place e, reported at `at`. In pure code (14.1), in a function
 * literal, the variable at the root of e must not be one the literal
 * captures (5.11). A write through a borrow, a slice or a view changes
 * what the variable refers to, not the variable. */
void pure_capture_write(Checker *k, NodeId e, NodeId at)
{
    if (k->in_parallel) {
        uint32_t l = parallel_root_local(k, e);
        if (l != UINT32_MAX) {
            kerr(k, at, "parallel-mut-capture",
                 "a `parallel` body cannot mutate or move enclosing variable `%s`",
                 sym(k, k->body->locals.items[l].name));
            return;
        }
    }
    if (!k->pure)
        return;
    Compiler *c = k->c;
    for (;;) {
        const Node *n = ast_node(k->ast, e);
        if (is_auto_deref(k, e))
            return;     /* what the borrow's owner allows */
        if (!k->lits.len && n->kind != N_PAREN && n->kind != N_MEMBER && n->kind != N_TUPLE_INDEX
            && n->kind != N_INDEX && n->kind != N_UNWRAP)
            return;
        switch (n->kind) {
        case N_PAREN: case N_UNWRAP:
            e = n->a;
            continue;
        case N_NAME: case N_SELF_VALUE: {
            Res r = k->t->res[e];
            if (!k->lits.len || r.kind != RES_LOCAL || k->body->locals.items[r.id].kind == LK_CONST)
                return;
            /* A block is part of the body that writes it (14.1): the
             * innermost function literal around it decides. */
            const ClosureInfo *ci = NULL;
            for (uint32_t i = k->lits.len; i-- > 0 && !ci;)
                if (!k->body->closures.items[k->lits.items[i]].block)
                    ci = &k->body->closures.items[k->lits.items[i]];
            if (ci && r.id < ci->first_local)
                kerr(k, at, "impure-operation", "a function literal checked as hermetic code cannot modify `%s`, which it captures",
                     sym(k, k->body->locals.items[r.id].name));
            return;
        }
        case N_MEMBER: case N_TUPLE_INDEX: {
            uint8_t rk = k->t->res[e].kind;
            if (rk != RES_FIELD && rk != RES_TUPLE_FIELD && rk != RES_SWIZZLE)
                return;
            e = n->a;
            continue;
        }
        case N_INDEX: {
            TypeId bt = find_type(k, k->t->type[n->a]);
            if (type_kind(c, bt) == TY_SLICE || type_kind(c, bt) == TY_VIEW)
                return;
            e = n->a;
            continue;
        }
        default:
            return;
        }
    }
}

/* ---- Conversions -------------------------------------------------------------- */

/* Whether e, a value of `fn` type got, is a borrowed closure (not a
 * named function) where want, a `shared fn` or an optional of one, of the same signature is expected: a conversion only a named
 * function or a literal makes. A signature that differs (a parameter's
 * mode, a type) is an ordinary mismatch. */
static bool fn_to_shared_fn(Checker *k, NodeId e, TypeId got, TypeId want)
{
    Compiler *c = k->c;
    TypeId w = find_type(k, want);
    if (type_kind(c, w) == TY_OPTIONAL)
        w = find_type(k, type_elem(c, w));
    if (type_kind(c, find_type(k, got)) != TY_FN || type_kind(c, w) != TY_SHARED
        || find_type(k, type_elem(c, w)) != find_type(k, got))
        return false;
    while (ast_node(k->ast, e)->kind == N_PAREN)
        e = ast_node(k->ast, e)->a;
    Res r = k->t->res[e];
    return !(r.kind == RES_METHOD || r.kind == RES_CONSTRAINT_METHOD
             || (r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN));
}

/* A message's hint for a value of type t used where its target would
 * do: a reference is a value of its own type until `*` (7.3). */
const char *deref_hint(Checker *k, TypeId t)
{
    TypeKind tk = type_kind(k->c, find_type(k, t));
    return tk == TY_BORROW || tk == TY_SHARED ? "; `*` reaches the target of a reference (7.3)" : "";
}

void report_mismatch(Checker *k, NodeId e, TypeId got, TypeId want, const char *slug)
{
    Compiler *c = k->c;
    TypeId fw = find_type(k, want);
    /* 8.4: under Integer without Float, every admitted type is an
     * integer type. */
    bool int_param = type_kind(c, fw) == TY_PARAM && param_provides_pred(k, fw, PI_INTEGER)
                     && !param_provides_pred(k, fw, PI_FLOAT);
    if (var_class(k, got) == VC_FLOAT && (int_param || type_is_integer(type_underlying(c, fw))))
        kerr(k, e, "float-constant-to-integer", "a floating-point value cannot have type `%s`",
             tname(k, want));
    else if (type_is_block(c, find_type(k, got)) && !type_is_block(c, fw))
        kerr(k, e, "parameter-only-type",
             "a block is the type of a parameter only: it is called or passed on as a block, and cannot become "
             "`%s` (5.15)", tname(k, want));
    else if (fn_to_shared_fn(k, e, got, want))
        kerr(k, e, slug, "expected `%s`, found `%s`: a borrowed `fn` closure cannot become a `shared fn`; "
             "write the function literal where that type is expected, or name a function (3.7)",
             tname(k, want), tname(k, got));
    else
        kerr(k, e, slug, "expected `%s`, found `%s`%s", tname(k, want), tname(k, got), deref_hint(k, got));
}

/* The method `name` of nominal type t that a conversion to `dyn` or a
 * formatter calls: for a generic type's method, its instantiation is
 * checked too (8.2). Returns it, or 0. */
DeclId need_method(Checker *k, NodeId at, TypeId t, Sym name)
{
    Compiler *c = k->c;
    /* Variables bound by inference resolved, or t would look open. */
    t = zonk(k, t, 0);
    TypeId sig;
    DeclId md = find_method(c, vis_file(k), t, name, &sig);
    if (!md)
        return 0;
    const Decl *mp = decl_get(c, md);
    const Decl *tp = decl_get(c, type_decl(c, t));

    if (mp->nprefix && tp->generic && !type_is_open(c, t))
        enqueue_instance(k, at, md, tp->targs, mp->nprefix);
    return md;
}

void need_format(Checker *k, NodeId at, TypeId t, int depth)
{
    Compiler *c = k->c;
    if (depth > 64)
        return;
    if (!depth)
        t = zonk(k, t, 0);      /* bound variables resolved throughout */
    switch (type_kind(c, t)) {
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT:
        if (!need_method(k, at, t, intern(&c->names, "format", 6)) && type_kind(c, t) == TY_DISTINCT)
            need_format(k, at, type_underlying(c, t), depth + 1);
        return;
    case TY_ARRAY: case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX: case TY_OPTIONAL:
        need_format(k, at, type_elem(c, t), depth + 1);
        return;
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            need_format(k, at, type_list(c, t)[i], depth + 1);
        return;
    default:
        return;
    }
}

/* A method of type t without a declaration (8.5) that the table of a
 * `dyn` for t holds: the instance of builtin_method_fn for a closed t,
 * which a use or the instance being checked needs (8.4); a formatter. */
static void need_builtin_method(Checker *k, NodeId at, TypeId t, Sym name, bool open)
{
    Compiler *c = k->c;
    IfaceMethod im;
    if (!builtin_method_sig(c, vis_file(k), t, name, &im))
        return;
    if (!strcmp(sym_text(&c->names, name), "format")) {
        if (!open)
            need_format(k, at, t, 0);
        return;
    }
    TypeId sig;
    if (find_method(c, vis_file(k), t, name, &sig))
        return;                 /* declared for the type (std 3), and not generic */
    const TypeId *targs;
    uint32_t nt;
    DeclId f = builtin_method_fn(c, t, name, im.type, &targs, &nt);
    if (!f)
        return;
    if (!open)
        enqueue_instance(k, at, f, targs, nt);
}

/* The methods of type t that the table of `dyn I` for t holds. */
static void need_dyn_methods(Checker *k, NodeId at, TypeId t, TypeId iface)
{
    Compiler *c = k->c;
    t = zonk(k, t, 0);          /* bound variables resolved, or t looks open */
    bool open = type_is_open(c, t);
    if (open && !(k->generic && !k->subst))
        return;
    TypeKind tk0 = type_kind(c, t);
    if ((tk0 == TY_STRUCT || tk0 == TY_ENUM || tk0 == TY_UNION) && !decl_get(c, type_decl(c, t))->generic)
        return;                 /* no method of it is instantiated */
    if (!open) {
        /* Once per (type, interface): the methods a table holds do not
         * depend on the conversion. Per unit of the build cache, which
         * keeps the instances each unit needs (incr.h). */
        TypeId key[3] = { t, iface, type_constarg(c, TY_U32, c->cur_unit) };
        if (!u32map_put(&c->arena, &k->cs->dyn_done, type_targs(c, key, 3), 1))
            return;
    }
    const TypeId *mem;
    uint32_t nmem = iface_members(c, iface, &mem);
    for (uint32_t j = 0; j < nmem; j++) {
        TypeId mi = mem[j];
        const Type *it = type_get(c, mi);
        if ((it->flags & TYF_PRED) && it->n == PI_FORMAT) {
            /* A conversion to `dyn` adds no edge (8.4). */
            if (!open)
                need_format(k, at, t, 0);
            continue;
        }
        const Sym *names;
        uint32_t nm = iface_own_methods(c, mi, &names);
        for (uint32_t i = 0; i < nm; i++) {
            TypeId mt = t;
            TypeKind mk = type_kind(c, mt);
            bool mnominal = mk == TY_STRUCT || mk == TY_ENUM || mk == TY_UNION || mk == TY_DISTINCT;
            if (mnominal && !open)
                need_method(k, at, mt, names[i]);
            /* One without a declaration: `split_at` of a List too. */
            need_builtin_method(k, at, mt, names[i], open);
        }
        nmem = iface_members(c, iface, &mem);
    }
}

static bool second_class_to_dyn_at(Compiler *c, TypeId t, int depth);

/* Whether t, an element of an optional or a tuple that converts to a
 * `dyn`, may be second-class: a read-only `&T`, or a type that converts
 * itself (second_class_to_dyn). */
static bool second_class_part_to_dyn(Compiler *c, TypeId t, int depth)
{
    if (type_class(c, t) != TC_SECOND_CLASS)
        return true;
    if (type_kind(c, t) == TY_BORROW)
        return !(type_get(c, t)->flags & TYF_MUT);
    return depth < 100 && second_class_to_dyn_at(c, t, depth + 1);
}

/* Whether second-class type t converts to a `dyn` by borrowing it, as a
 * value of a plain type does: a view struct, a slice, a view, and an
 * optional or a tuple whose second-class parts are read-only `&T`s or
 * such types themselves, as `Map.get` gives `?&V` and a map's iterator
 * `(&K, &V)`; the `dyn` borrows what the `&T`s do (3.10 rule 4, 8.6). */
static bool second_class_to_dyn_at(Compiler *c, TypeId t, int depth)
{
    TypeKind tk = type_kind(c, t);
    if (tk == TY_STRUCT || tk == TY_SLICE || tk == TY_VIEW)
        return true;
    if (tk == TY_DISTINCT)      /* as the type it is over (3.3) */
        return depth < 100 && second_class_to_dyn_at(c, decl_get(c, type_decl(c, t))->base, depth + 1);
    if (tk == TY_OPTIONAL)
        return second_class_part_to_dyn(c, type_elem(c, t), depth);
    if (tk == TY_TUPLE) {
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (!second_class_part_to_dyn(c, type_list(c, t)[i], depth))
                return false;
        return true;
    }
    return false;
}

static bool second_class_to_dyn(Compiler *c, TypeId t)
{
    return second_class_to_dyn_at(c, t, 0);
}

/* A value of type `got` converted to `dyn I` or `dyn mut I` (8.6, 3.10):
 * a type that conforms to I, or a `dyn J` where J includes I. An untyped
 * constant takes its default type first. */
static bool coerce_to_dyn(Checker *k, NodeId e, TypeId got, TypeId want, bool by_ref)
{
    Compiler *c = k->c;
    TypeId iface = type_elem(c, want);
    bool want_mut = (type_get(c, want)->flags & TYF_MUT) != 0;
    if (is_var(k, got)) {
        uint8_t cls = var_class(k, got);
        if (cls == VC_ANY)
            return false;
        unify(k, got, cls == VC_FLOAT ? TY_F64 : TY_I64);
        got = find_type(k, got);
    }
    got = zonk(k, got, 0);
    if (type_kind(c, got) == TY_DYN) {
        if (want_mut && !(type_get(c, got)->flags & TYF_MUT))
            return false;
        if (!iface_includes(c, type_elem(c, got), iface))
            return false;
    } else {
        /* A view struct, a slice and a view convert, borrowing them
         * (3.10 rule 4), through their built-in methods too (8.3); other
         * second-class values, which are borrows themselves, do not. */
        TypeKind gk = type_kind(c, got);
        /* Nothing reaches through a handle (3.5, 8.6): `*s` of a
         * `shared dyn I` is the `dyn I`. */
        if (gk == TY_SHARED)
            return false;
        if (gk == TY_FORMATTER || (type_class(c, got) == TC_SECOND_CLASS && !second_class_to_dyn(c, got)))
            return false;
        if (!satisfies(c, vis_file(k), got, iface))
            return false;
        /* A `dyn mut I` borrows its value mutably, as `&mut` does (7.3),
         * and so modifies its place in pure code (14.1); a `mut` argument
         * reports that as an argument. */
        if (want_mut && !by_ref && !k->in_mut_arg) {
            if (place_status(k, e, NULL) == PS_IMMUTABLE)
                kerr(k, e, immutable_slug(k, e, "mut-of-immutable"), "a `dyn mut %s` needs a mutable place",
                     tname(k, iface));
            else
                pure_capture_write(k, e, e);
        }
        if (type_has_var(k, got))
            vec_push(&c->arena, &k->deferred, ((Deferred){ DF_DYN_METHODS, e, e }));
        else
            need_dyn_methods(k, e, got, iface);
    }
    k->t->coerce[e] = want;
    if (!k->t->type[e])
        set_type(k, e, got);
    note_value_use(k, e, MU_BORROW);         /* a `dyn` value borrows (8.6) */
    return true;
}

/* One of the conversions of 3.10 rules 2 to 5 (and a reference to its
 * target, 7.3), from `got` to `want`, recorded on e. */
static bool coerce_base(Checker *k, NodeId e, TypeId got, TypeId want);

/* Records that e converts from `got` to `want`. */
static void record_coerce(Checker *k, NodeId e, TypeId got, TypeId want)
{
    k->t->coerce[e] = want;
    if (!k->t->type[e])
        set_type(k, e, got);
}

/* Whether raw pointer type got converts implicitly to want (3.10 rule
 * 8): `*T` to `*const T`, `*c_void` and `*const c_void`, and `*const T`
 * to `*const c_void`. */
static bool ptr_converts(Compiler *c, TypeId got, TypeId want)
{
    if (type_kind(c, got) != TY_PTR || type_kind(c, want) != TY_PTR || got == want)
        return false;
    bool gc = type_get(c, got)->flags & TYF_CONST, wc = type_get(c, want)->flags & TYF_CONST;
    if (gc && !wc)
        return false;
    return type_elem(c, want) == TY_CVOID || type_elem(c, want) == type_elem(c, got);
}

/* To `want` or, when it is a `?V`, to V and wrapped (3.10 rule 1 after one
 * of rules 2 to 5). */
static bool coerce_optional(Checker *k, NodeId e, TypeId got, TypeId want)
{
    Compiler *c = k->c;
    if (type_kind(c, want) != TY_OPTIONAL)
        return coerce_base(k, e, got, want);
    if (type_kind(c, got) == TY_OPTIONAL
        && ptr_converts(c, find_type(k, type_elem(c, got)), find_type(k, type_elem(c, want)))) {
        /* Rule 8 under `?`. */
        record_coerce(k, e, got, want);
        return true;
    }
    /* A reference to a `?V` gives a copy of it (7.3). */
    TypeKind gk = type_kind(c, got);
    if ((gk == TY_BORROW || gk == TY_SHARED) && coerce_base(k, e, got, want))
        return true;
    TypeId v = find_type(k, type_elem(c, want));
    if (!unify(k, got, v) && !coerce_base(k, e, got, v))
        return false;
    record_coerce(k, e, got, want);
    return true;
}

/* The conversions of 3.10, composed in their one way: rule 7 for an
 * expected error union, then rule 1 for an expected optional, then one of
 * rules 2 to 5. */
static bool coerce_body(Checker *k, NodeId e, TypeId got, TypeId want);

bool coerce_to(Checker *k, NodeId e, TypeId got, TypeId want)
{
    NodeId site = k->site;
    if (e)
        k->site = e;
    bool ok = coerce_body(k, e, got, want);
    k->site = site;
    return ok;
}

static bool coerce_body(Checker *k, NodeId e, TypeId got, TypeId want)
{
    Compiler *c = k->c;
    got = find_type(k, got);
    want = find_type(k, want);
    if (got == TY_ERROR || want == TY_ERROR || got == TY_NEVER)
        return true;
    if (unify(k, got, want))
        return true;
    if (type_kind(c, want) != TY_ERRUNION)
        return coerce_optional(k, e, got, want);
    TypeId u = find_type(k, type_elem(c, want));
    if (!unify(k, got, u) && !coerce_optional(k, e, got, u))
        return false;
    /* A constant converted so would need an error union ConstValue, which
     * only module-level initializers would read. */
    if (!k->fn && (k->t->flags[e] & NFL_CONST)) {
        not_implemented(c, k->ast, e, "a constant of an optional or error union type");
        return true;
    }
    record_coerce(k, e, got, want);
    return true;
}

static bool coerce_base(Checker *k, NodeId e, TypeId got, TypeId want)
{
    Compiler *c = k->c;
    got = find_type(k, got);
    want = find_type(k, want);
    const Type *g = type_get(c, got), *w = type_get(c, want);
    bool ok = false;
    /* Rule 2 makes a view of an array or collection at a borrowed
     * argument, never at a `move` one, which the callee could keep. */
    if (k->move_arg && (w->kind == TY_SLICE || w->kind == TY_VIEW) && g->kind != TY_SLICE && g->kind != TY_VIEW)
        return false;
    if (g->kind == TY_FN && w->kind == TY_FN && type_fn_purity(c, got) == type_fn_purity(c, want))
        return unify(k, got, want);
    if (g->kind == TY_SHARED && w->kind == TY_SHARED) {
        /* A `shared fn` to one of another type whose clauses it fits
         * (7.5): the same representation. */
        TypeId gf = find_type(k, g->a), wf = find_type(k, w->a);
        const Type *gt = type_get(c, gf), *wt = type_get(c, wf);
        if (gt->kind == TY_FN && wt->kind == TY_FN && type_fn_purity(c, gf) >= type_fn_purity(c, wf))
            return unify(k, type_fn_with_purity(c, gf, type_fn_purity(c, wf)), wf);
    }
    if (k->borrowed_arg && (g->kind == TY_BORROW || g->kind == TY_SHARED) && w->kind == TY_SHARED
        && unify(k, find_type(k, g->a), want)) {
        /* A reference to a `shared T` or `shared fn` lends its target to a
         * borrowed parameter, as a `&u32` lends a `u32` (7.3). It comes
         * before rule 4: a `shared shared dyn I` lends its inner `shared
         * dyn I` (3.10). */
        k->t->coerce[e] = want;
        k->t->flags[e] |= NFL_DEREF;
        if (!k->t->type[e])
            set_type(k, e, got);
        return true;
    }
    if (g->kind == TY_SHARED && w->kind == TY_SHARED && type_kind(c, find_type(k, w->a)) == TY_DYN) {
        /* `shared T` to `shared dyn I`, sharing the object, and `shared
         * dyn J` to `shared dyn I` (3.10 rule 4, 8.6). */
        TypeId gt = find_type(k, g->a), wd = find_type(k, w->a);
        if (type_kind(c, gt) == TY_FN)
            return false;
        if (!coerce_to_dyn(k, e, gt, wd, true))
            return false;
        k->t->coerce[e] = want;
        return true;
    }
    if (g->kind == TY_STRUCT && w->kind == TY_STRUCT && box_target(c, got) && box_target(c, want)
        && type_kind(c, box_target(c, want)) == TY_DYN) {
        /* `Box[T]` to `Box[dyn I]`, moving the object, and `Box[dyn J]`
         * to `Box[dyn I]` (3.10 rule 4, 8.6). */
        TypeId gt = zonk(k, find_type(k, box_target(c, got)), 0), wd = box_target(c, want);
        TypeId iface = type_elem(c, wd);
        if (type_kind(c, gt) == TY_DYN) {
            if (!iface_includes(c, type_elem(c, gt), iface))
                return false;
        } else {
            if (type_kind(c, gt) == TY_FORMATTER || type_class(c, gt) == TC_SECOND_CLASS)
                return false;
            if (!satisfies(c, vis_file(k), gt, iface))
                return false;
            if (type_has_var(k, gt))
                vec_push(&c->arena, &k->deferred, ((Deferred){ DF_DYN_METHODS, e, e }));
            else
                need_dyn_methods(k, e, gt, iface);
            /* Lowering moves the value out with `into_inner`. */
            TypeId bz = zonk(k, got, 0);
            if (!type_is_open(c, bz))
                need_method(k, e, bz, intern(&c->names, "into_inner", 10));
        }
        record_coerce(k, e, got, want);
        return true;
    }
    if (w->kind == TY_SHARED && type_kind(c, find_type(k, w->a)) == TY_FN && g->kind == TY_FN) {
        /* A named function to `shared fn` (3.7): a closure literal
         * converts as it is checked (check_closure). */
        TypeId wf = find_type(k, w->a);
        if (!unify(k, got, wf)
            && !(type_fn_purity(c, got) > type_fn_purity(c, wf)
                 && unify(k, type_fn_with_purity(c, got, type_fn_purity(c, wf)), wf)))
            return false;
        Res r = k->t->res[e];
        bool lit = r.kind == RES_CLOSURE && k->body->closures.items[r.id].managed;
        if (r.kind != RES_DECL && r.kind != RES_METHOD && r.kind != RES_CONSTRAINT_METHOD && !lit)
            return false;       /* a borrowed closure value never converts (3.7) */
        k->t->coerce[e] = want;
        return true;
    }
    if (w->kind == TY_EXTFN && g->kind == TY_FN) {
        /* An `@export` function to `extern fn` (3.7, 13.5): only those
         * use the C calling convention. Its parameters are all borrowed
         * (check_export_signature). */
        Res r = k->t->res[e];
        if (r.kind != RES_DECL || !(decl_get(c, r.id)->attrs & DA_EXPORT))
            return false;
        uint32_t n = (type_list_len(c, got) - 1) / 2;
        TypeId *ps = arena_alloc(&c->arena, (n + 1) * sizeof *ps);
        for (uint32_t i = 0; i < n; i++)
            ps[i] = type_list(c, got)[1 + 2 * i];
        if (!unify(k, type_extfn(c, type_list(c, got)[0], ps, n), want))
            return false;
        k->t->coerce[e] = want;
        return true;
    }
    if ((g->kind == TY_BORROW
         || (g->kind == TY_SHARED && w->kind == TY_FN && type_kind(c, find_type(k, g->a)) == TY_FN))
        && w->kind != TY_BORROW && w->kind != TY_VAR && w->kind != TY_SHARED) {
        /* A reference takes part in its target's conversions (7.3):
         * `&mut List[T]` to `[]mut T`, `&u32` to `dyn Format`. Through a
         * `shared`, the object is not mutable (7.7). */
        TypeId target = find_type(k, g->a);
        bool mut = g->kind == TY_BORROW && (g->flags & TYF_MUT), sb;
        const Type *tt = type_get(c, target);
        if (g->kind == TY_SHARED && w->kind == TY_FN && tt->kind == TY_FN) {
            /* A `shared fn` to `fn`, borrowing the closure,
             * and from there as rule 5 converts a closure type: to a
             * weaker purity, and to clauses its own fit (3.10). */
            if (type_fn_purity(c, want) > type_fn_purity(c, target))
                return false;
            ok = unify(k, type_fn_with_purity(c, target, type_fn_purity(c, want)), want);
        } else if (k->borrowed_arg && unify(k, target, want)) {
            /* A borrowed parameter takes the target itself (7.3); nowhere
             * else is a reference copied out without `*`. */
            ok = true;
        } else if (w->kind == TY_DYN) {
            if ((w->flags & TYF_MUT) && g->kind == TY_SHARED && tt->kind == TY_DYN
                && iface_includes(c, tt->a, w->a)) {
                /* A `shared dyn I` is never given as `mut` (8.6). */
                kerr(k, e, "mut-of-immutable", "a `%s` cannot be given as `%s`: its object is never mutable",
                     tname(k, got), tname(k, want));
                return true;
            }
            if ((w->flags & TYF_MUT) && !mut)
                return false;
            /* A `shared T` conforms only to an interface without `mut
             * self` or `move self` methods (3.5). */
            if (g->kind == TY_SHARED && !satisfies(c, vis_file(k), got, type_elem(c, want)))
                return false;
            if (!coerce_to_dyn(k, e, target, want, true))
                return false;
            k->t->flags[e] |= NFL_DEREF;
            return true;
        } else if (w->kind == TY_SLICE && (mut || !(w->flags & TYF_MUT))) {
            const Type *tg = type_get(c, target);
            TypeId se = std_seq_elem(c, target, &sb);
            if (tg->kind == TY_ARRAY)
                ok = unify(k, tg->a, w->a);
            else if (tg->kind == TY_SLICE)
                ok = (!(w->flags & TYF_MUT) || (tg->flags & TYF_MUT)) && unify(k, tg->a, w->a);
            else if (se)
                ok = (!sb || !(w->flags & TYF_MUT)) && unify(k, se, w->a);
        }
        if (ok) {
            k->t->coerce[e] = want;
            k->t->flags[e] |= NFL_DEREF;
            if (!k->t->type[e])
                set_type(k, e, got);
        }
        return ok;
    }
    if (w->kind == TY_DYN) {
        if (type_is_scoped(c, got)) {
            kerr(k, e, "lexical-reference-use", "a scoped type cannot be erased to `dyn`");
            return true;
        }
        return coerce_to_dyn(k, e, got, want, false);
    }
    if (g->kind == TY_PAYLOAD && w->kind == TY_ENUM && type_decl(c, want) == (uint32_t)g->a) {
        /* A payload to its own enum (3.10 rule 9): moved when owned, so
         * never at a borrowed argument, which only lends a temporary. */
        if (k->borrowed_arg && type_class(c, got) == TC_OWNED)
            return false;
        k->t->coerce[e] = want;
        if (!k->t->type[e])
            set_type(k, e, got);
        return true;
    }
    if (ptr_converts(c, got, want)
        || (g->kind == TY_OPTIONAL && w->kind == TY_OPTIONAL
            && ptr_converts(c, find_type(k, g->a), find_type(k, w->a)))) {
        /* Rule 8, also under `?` as a base step (3.10). */
        record_coerce(k, e, got, want);
        return true;
    }
    TypeId se;
    if (w->kind == TY_SLICE && g->kind == TY_ARRAY && !(w->flags & TYF_MUT))
        ok = unify(k, g->a, w->a);
    else if (w->kind == TY_SLICE && !(w->flags & TYF_MUT) && (se = std_seq_elem(c, got, NULL)))
        ok = unify(k, se, w->a);    /* a List or StringBuilder, borrowed (3.10) */
    else if (w->kind == TY_SLICE && g->kind == TY_SLICE
             && (!(w->flags & TYF_MUT) || (g->flags & TYF_MUT))
             && g->n >= w->n && unify(k, g->a, w->a))
        ok = true;
    else if (w->kind == TY_SLICE && g->kind == TY_SLICE
             && !(w->flags & TYF_MUT) && !(g->flags & TYF_MUT)
             && w->n > g->n && unify(k, g->a, w->a) && e) {
        NodeId ue = ast_unparen(k->ast, e);
        if (k->t->res[ue].kind == RES_LOCAL) {
            IntegerInterval decl_iv = ii_domain(c, TY_I64);
            decl_iv.lo = 0;
            if (g->n > 0) decl_iv.lo = (__int128)g->n;
            IntegerInterval kl = known_length(k, k->t->res[ue].id, decl_iv);
            if (kl.lo >= (__int128)w->n)
                ok = true;
        }
    }
    else if (type_is_transparent_refinement(c, got)
             && (want == type_refinement_base(c, got)
                 || (type_is_transparent_refinement(c, want)
                     && ii_includes(type_refinement(c, want), type_refinement(c, got)))))
        ok = true;
    else if (type_is_transparent_refinement(c, want) && e) {
        IntegerInterval want_iv = type_refinement(c, want);
        NodeId ue = ast_unparen(k->ast, e);
        if (k->t->res[ue].kind == RES_LOCAL) {
            uint32_t li = k->t->res[ue].id;
            if (want_iv.base == TY_STR && type_refinement_base(c, got) == TY_STR) {
                IntegerInterval decl_iv = ii_domain(c, TY_I64);
                decl_iv.lo = 0;
                if (type_refinement(c, got).base == TY_STR) {
                    decl_iv = type_refinement(c, got);
                    decl_iv.base = TY_I64;
                }
                want_iv.base = TY_I64;
                IntegerInterval kl = known_length(k, li, decl_iv);
                if (ii_includes(want_iv, kl))
                    ok = true;
            } else if (want_iv.base != TY_NONE && want_iv.base != TY_STR
                       && type_refinement_base(c, got) == want_iv.base) {
                IntegerInterval decl_iv = type_is_transparent_refinement(c, got)
                    ? type_refinement(c, got)
                    : ii_domain(c, want_iv.base);
                IntegerInterval kb = known_bounds(k, li, decl_iv);
                if (ii_includes(want_iv, kb))
                    ok = true;
            }
        }
    }
    else if (w->kind == TY_BORROW && g->kind == TY_BORROW && (g->flags & TYF_MUT) && !(w->flags & TYF_MUT))
        ok = unify(k, g->a, w->a);
    else if (w->kind == TY_VIEW && g->kind == TY_VIEW && (g->flags & TYF_MUT) && !(w->flags & TYF_MUT))
        ok = g->n == w->n && unify(k, g->a, w->a);
    else if (w->kind == TY_FN && g->kind == TY_FN && type_fn_purity(c, got) > type_fn_purity(c, want))
        /* `pure fn(A) R` to `hermetic fn(A) R` or `fn(A) R`, and
         * `hermetic fn(A) R` to `fn(A) R` (3.7): the same representation,
         * so no conversion is recorded. */
        return unify(k, type_fn_with_purity(c, got, type_fn_purity(c, want)), want);
    else if (w->kind == TY_VIEW && g->kind == TY_ARRAY && !(w->flags & TYF_MUT)) {
        /* [M][N]T to [,]T (3.10). */
        TypeId inner = got;
        for (uint64_t i = 0; i < w->n && type_kind(c, inner) == TY_ARRAY; i++)
            inner = find_type(k, type_elem(c, inner));
        ok = nested_array_rank(c, got, NULL) >= w->n && unify(k, inner, w->a);
    }
    if (ok) {
        k->t->coerce[e] = want;
        if (!k->t->type[e])
            set_type(k, e, got);
    }
    return ok;
}

/* `*r` at node e, a parenthesis over a reference r of type t (`&T`,
 * `&mut T`, `shared T`): its target, a place (7.3), recorded as
 * r's dereference one level down (NFL_DEREF), the form in which every
 * later pass reads a reference used through. */
TypeId deref_reference(Checker *k, NodeId e, TypeId t)
{
    NodeId a = ast_node(k->ast, e)->a;
    TypeId target = type_elem(k->c, t);
    k->t->coerce[a] = target;
    k->t->flags[a] |= NFL_DEREF;
    return set_type(k, e, target);
}

TypeId auto_deref(Checker *k, NodeId e, TypeId t)
{
    Compiler *c = k->c;
    TypeId f = find_type(k, t);
    if (!e || type_kind(c, f) != TY_BORROW)
        return t;
    /* `&T` to the target (7.3). Nothing reaches through a handle (3.5):
     * `&shared T` gives the handle, whose object `*` reaches. */
    TypeId target = type_elem(c, f);
    if (!k->t->coerce[e]) {
        k->t->coerce[e] = target;
        k->t->flags[e] |= NFL_DEREF;
    }
    return target;
}

bool is_auto_deref(Checker *k, NodeId e)
{
    return k->t->coerce[e] && (k->t->flags[e] & NFL_DEREF);
}

TypeId check_expect(Checker *k, NodeId e, TypeId want)
{
    TypeId got = check_expr(k, e, want);
    if (want == TY_NONE)
        return got;
    if (!coerce_to(k, e, got, want)) {
        report_mismatch(k, e, got, want, "type-mismatch");
        return TY_ERROR;
    }
    return want;
}

void check_condition(Checker *k, NodeId e)
{
    TypeId t = check_expr(k, e, TY_BOOL);
    t = find_type(k, t);
    if (t == TY_ERROR || t == TY_NEVER)
        return;
    if (!unify(k, t, TY_BOOL))
        kerr(k, e, "condition-not-bool", "a condition must be `bool`, found `%s`", tname(k, t));
}

/* ---- Literals and names -------------------------------------------------------- */

/* A function used as a value (3.7): `f`, `m.f`, or `T.m` for a method,
 * whose receiver becomes the first parameter (4.3). */
static bool is_list_from(Compiler *c, DeclId d);

static TypeId fn_value_with(Checker *k, NodeId e, DeclId d, TypeId owner, TypeId *written);

static TypeId fn_value(Checker *k, NodeId e, DeclId d, TypeId owner)
{
    return fn_value_with(k, e, d, owner, NULL);
}

static bool constrained_static_method(Checker *k, TypeId t, Sym name, IfaceMethod *out);

/* A function that a type parameter's constraints provide, named as a
 * value: `U.mk`, or `U.mk[W]` with `written` the INDEX node (3.7). In
 * the generic declaration its type is the interface's, and naming it
 * counts as calling it through the constraint (8.4); an instance names
 * the function of its type argument (resolve_path). */
static TypeId param_fn_value(Checker *k, NodeId e, Path p, NodeId written)
{
    Compiler *c = k->c;
    if (type_kind(c, p.type) == TY_PARAM) {
        /* Which function it is depends on the type argument: it is
         * called, never named as a value (4.3, 8.1). */
        kerr(k, e, "must-be-called", "`%s.%s` is reached through a type parameter, so it is only called; "
             "write a function literal that calls it", tname(k, p.type), sym(k, (Sym)p.id));
        return bad(k, e);
    }
    IfaceMethod im;
    bool found = type_kind(c, p.type) == TY_PARAM ? param_method(k, p.type, (Sym)p.id, &im)
                                                   : constrained_static_method(k, p.type, (Sym)p.id, &im);
    if (!found || !im.decl || im.has_self) {
        not_implemented(c, k->ast, e, "this function as a value");
        return bad(k, e);
    }
    DeclId d = im.decl;
    uint32_t np = decl_get(c, d)->nprefix, nt = decl_get(c, d)->ntparams;
    TypeId *targs;
    if (nt > np) {
        if (!written) {
            kerr(k, e, "type-argument-count", "`%s` takes %u type argument%s, written after its name (8.2)",
                 sym(k, decl_get(c, d)->name), nt - np, nt - np == 1 ? "" : "s");
            return bad(k, e);
        }
        targs = arena_alloc(&c->arena, (nt + 1) * sizeof *targs);
        memcpy(targs, im.prefix, np * sizeof *targs);
        if (written) {
            ResolveEnv env;
            resolve_env(k, &env);
            bool ok = resolve_type_args(c, &env, written, d, np, targs);
            if (!ok)
                return bad(k, e);
        }
    } else {
        if (written) {
            kerr(k, written, "type-argument-count", "this function has no type parameters of its own");
            return bad(k, e);
        }
        targs = arena_alloc(&c->arena, (nt + 1) * sizeof *targs);
        memcpy(targs, im.prefix, np * sizeof *targs);
    }
    TypeId t = nt > np ? type_subst(c, im.type, d, targs, nt) : im.type;
    if (t == TY_ERROR)
        return bad(k, e);
    k->t->res[e] = (Res){ RES_CONSTRAINT_METHOD, d, 0 };
    use_generic(k, e, e, d, targs);
    k->uses.items[k->uses.len - 1].value = true;
    k->uses.items[k->uses.len - 1].written = written != 0;
    if (im.purity && type_kind(c, t) == TY_FN)
        t = type_fn_with_purity(c, t, im.purity);
    return set_type(k, e, t);
}

/* `f[T]` or `T.f[U]` as a value (3.7, 8.2): the instantiation that the
 * written type arguments name. 0 when INDEX node e is not one. */
static TypeId explicit_fn_value(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *bn = ast_node(k->ast, n->a);
    if (bn->kind != N_NAME && bn->kind != N_MEMBER)
        return 0;
    if (bn->kind == N_NAME) {
        /* Only a name that is not a local can name a function. */
        uint32_t l, ti;
        if (!(bn->flags & NF_OUTER) && (lookup_local(k, bn->a, &l) || checker_tparam(k, bn->a, &ti)))
            return 0;
    }
    Path p = resolve_path(k, n->a);
    if (p.kind == P_ERROR) {
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
            check_index_expr(k, ast_list(k->ast, n->b)[i]);
        return bad(k, e);
    }
    if (p.kind == P_PARAM_FN)
        return param_fn_value(k, e, p, e);
    if (p.kind != P_DECL || decl_get(c, p.id)->kind != DK_FN)
        return 0;
    const Decl *dp = decl_get(c, p.id);
    if (dp->ntparams == dp->nprefix) {
        kerr(k, e, "type-argument-count", "`%s` is not generic", sym(k, dp->name));
        return bad(k, e);
    }
    TypeId *args = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *args);
    ResolveEnv env;
    resolve_env(k, &env);
    if ((dp->nprefix && !owner_args(k, p.type, dp->nprefix, args))
        || !resolve_type_args(c, &env, e, p.id, dp->nprefix, args))
        return bad(k, e);
    return fn_value_with(k, e, p.id, p.type, args);
}

static TypeId fn_value_with(Checker *k, NodeId e, DeclId d, TypeId owner, TypeId *written)
{
    Compiler *c = k->c;
    Decl *dp = decl_get(c, d);
    if (is_list_from(c, d)) {
        not_implemented(c, k->ast, e, "`List.from` as a value");
        return bad(k, e);
    }
    k->t->res[e] = (Res){ RES_DECL, d, 0 };
    if (dp->type == TY_ERROR)
        return bad(k, e);
    if (dp->lexical_sig) {
        kerr(k, e, "lexical-reference-use", "a lifetime signature requires a direct call");
        return bad(k, e);
    }
    uint32_t fflags = ast_node(file_ast(c, dp->file), dp->node)->flags;
    if ((dp->attrs & DA_EXTERN) || (fflags & NF_UNSAFE)) {
        not_implemented(c, k->ast, e, "this function as a value");
        return bad(k, e);
    }
    /* A generic function: an instantiation, its arguments inferred from
     * the uses of the value (8.2). */
    TypeId *targs = written;
    TypeId t = written ? type_subst(c, dp->type, d, written, dp->ntparams) : generic_sig(k, d, owner, e, &targs);
    if (t == TY_ERROR)
        return bad(k, e);
    if (targs) {
        /* generic_finish checks the instance (value_lends_place). */
        use_generic(k, e, e, d, targs);
        k->uses.items[k->uses.len - 1].value = true;
        k->uses.items[k->uses.len - 1].written = written != NULL;
    }
    /* A `pure` or `hermetic` function is a value of that kind (3.7). */
    if (nf_purity(fflags) && type_kind(c, t) == TY_FN)
        t = type_fn_with_purity(c, t, nf_purity(fflags));
    return set_type(k, e, t);
}

/* A use of local l: each enclosing function literal that l is outside of
 * captures it (5.11), innermost first. */
void note_capture(Checker *k, uint32_t l, NodeId at)
{
    if (k->body->locals.items[l].kind == LK_CONST)
        return;
    for (uint32_t i = k->lits.len; i-- > 0;) {
        ClosureInfo *ci = &k->body->closures.items[k->lits.items[i]];
        if (l >= ci->first_local)
            return;
        if (!ci->block && type_is_block(k->c, find_type(k, k->body->locals.items[l].type))) {
            /* A block is called or passed on, never used in a function
             * literal (5.15). */
            kerr(k, at, "parameter-only-type",
                 "a block is the type of a parameter only, so `%s` cannot be used in a function literal (5.15)",
                 sym_text(&k->c->names, k->body->locals.items[l].name));
            return;
        }
        if (u32map_put(&k->c->arena, &ci->captured, l + 1, 1)) {
            vec_push(&k->c->arena, &ci->captures, l);
            vec_push(&k->c->arena, &ci->capture_at, at);
        }
    }
}

/* Whether local l is a capture of a `shared fn` literal being checked: a
 * read-only copy there (5.11). */
static bool managed_capture(Checker *k, uint32_t l)
{
    for (uint32_t i = k->lits.len; i-- > 0;) {
        const ClosureInfo *ci = &k->body->closures.items[k->lits.items[i]];
        if (l >= ci->first_local)
            return false;
        if (ci->managed)
            return true;
    }
    return false;
}

/* A `fn` function literal (5.11). With an expected function type, the
 * literal takes its parameter types, their modes and its result from it,
 * and must agree with what it writes; without one, every parameter type
 * is written and an unwritten result is inferred from the body (8.2). */
static TypeId check_fn_lit_(Checker *k, NodeId e, TypeId expected);

/* A function literal is a function of its own: the operand of an
 * enclosing `try` does not reach into it (9.3). */
static TypeId check_fn_lit(Checker *k, NodeId e, TypeId expected)
{
    TrySave ts = try_suspend(k);
    TypeId t = check_fn_lit_(k, e, expected);
    try_resume(k, ts);
    return t;
}

static TypeId check_fn_lit_(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (!k->body) {
        /* A module-level initializer or a field default, which must be
         * constant (4.6, 4.2): a function literal is not. */
        kerr(k, e, "non-constant-initializer", "a function literal is not a constant expression");
        return bad(k, e);
    }
    TypeId ft = expected ? find_type(k, expected) : 0;
    bool managed = false;
    if (ft && type_kind(c, ft) == TY_OPTIONAL) {
        /* `?fn`, `?shared fn`: the literal is a literal of that closure
         * type, wrapped (3.10), and takes its parameter types (5.11). */
        TypeId inner = find_type(k, type_elem(c, ft));
        if (type_kind(c, inner) == TY_FN || type_kind(c, inner) == TY_ONCE_FN
            || (type_kind(c, inner) == TY_SHARED && type_kind(c, find_type(k, type_elem(c, inner))) == TY_FN))
            ft = inner;
    }
    bool once = ft && type_kind(c, ft) == TY_ONCE_FN;
    if (once || (ft && type_kind(c, ft) == TY_SHARED && type_kind(c, find_type(k, type_elem(c, ft))) == TY_FN)) {
        managed = true;     /* a literal with its own capture storage (5.11) */
        ft = find_type(k, type_elem(c, ft));
    }
    if (ft && type_kind(c, ft) != TY_FN)
        ft = 0;
    /* Without an expected function type, the literal is a `shared fn`
     * (5.11). */
    bool unexpected = !ft;
    if (unexpected)
        managed = true;
    /* A literal is `pure` or `hermetic` when it is written so (5.11,
     * 14.1), and has only that word in its type: one written without it
     * is not given where a `pure fn` or `hermetic fn` type is expected
     * (`type-mismatch`, at the literal). Its body is hermetic code when
     * it is written so, or when it is part of hermetic code. */
    Purity lit_pur = nf_purity(n->flags & (NF_PURE | NF_HERMETIC));
    Purity want_pur = ft ? type_fn_purity(c, ft) : PUR_NONE;
    bool pure_lit = lit_pur != PUR_NONE || k->pure;
    uint32_t np = ast_list_len(k->ast, n->a);
    bool ok = true;
    bool pur_bad = lit_pur < want_pur;
    if (ft && type_fn_param_count(c, ft) != np) {
        kerr(k, e, "type-mismatch", "this function literal has %u parameters, but `%s` is expected",
             np, tname(k, ft));
        ok = false;
    }
    TypeId *ps = arena_alloc(&c->arena, (np + 1) * sizeof *ps);
    uint8_t *ms = arena_alloc(&c->arena, np + 1);
    Sym *names = arena_alloc(&c->arena, (np + 1) * sizeof *names);
    for (uint32_t i = 0; i < np; i++) {
        const Node *pn = ast_node(k->ast, ast_list(k->ast, n->a)[i]);
        bool typed = pn->a != 0;
        names[i] = typed ? pn->a : ast_node(k->ast, pn->b)->a;
        ms[i] = (pn->flags & NF_MUT) ? PM_MUT : (pn->flags & NF_MOVE) ? PM_MOVE : PM_BORROW;
        ps[i] = typed ? resolve_local_type(k, pn->b) : 0;
        /* A parameter-only type is read-only, except `mut dyn I` (3.6). */
        if (typed && ps[i] != TY_ERROR)
            po_param_mode(c, k->ast, pn->b, ps[i], (ParamMode)ms[i]);
        if (ft && i < type_fn_param_count(c, ft)) {
            TypeId want = type_fn_param(c, ft, i);
            uint8_t mode = (uint8_t)type_fn_param_mode(c, ft, i);
            if (!typed) {
                /* Never guessed, nor taken from a later statement: a type
                 * the call leaves open is an error (5.11, 8.2 rule 2). */
                (void)type_decidable(k, ast_list(k->ast, n->a)[i], want);
                ps[i] = want;
                ms[i] = mode;
            } else if (ps[i] != TY_ERROR && (ms[i] != mode || !unify(k, ps[i], want))) {
                kerr(k, ast_list(k->ast, n->a)[i], "type-mismatch",
                     "this parameter is `%s`, but the expected function type has `%s`",
                     tname(k, ps[i]), tname(k, want));
                ok = false;
            }
        } else if (!typed && ft) {
            ps[i] = TY_ERROR;   /* reported above */
        } else if (!typed) {
            kerr(k, ast_list(k->ast, n->a)[i], "cannot-infer-type",
                 "the type of `%s` cannot be inferred: write `%s: T`", sym(k, names[i]), sym(k, names[i]));
            ps[i] = TY_ERROR;
        }
        if (ps[i] == TY_ERROR)
            ok = false;
    }
    TypeId ret;
    if (n->b) {
        ret = resolve_local_type(k, n->b);
        if (po_check(c, k->ast, n->b, ret, false, "a result"))
            ret = TY_ERROR;
        if (ft && ret != TY_ERROR && !unify(k, ret, type_fn_ret(c, ft))) {
            kerr(k, n->b, "type-mismatch", "this function literal returns `%s`, but `%s` is expected",
                 tname(k, ret), tname(k, ft));
            ok = false;
        }
    } else if (ft) {
        ret = type_fn_ret(c, ft);
    } else {
        ret = new_type_var(k, e);
    }

    /* The body, in a function context of its own. */
    ClosureInfo ci = { .lit = e, .first_local = k->body->locals.len, .nparams = np, .managed = managed, .once = once };
    uint32_t index = k->body->closures.len;
    vec_push(&c->arena, &k->body->closures, ci);
    vec_push(&c->arena, &k->lits, index);
    TypeId saved_ret = k->ret;
    char saved_loops[sizeof k->loops];
    memcpy(saved_loops, &k->loops, sizeof k->loops);
    uint32_t saved_defer = k->defer_depth, saved_defer_loops = k->defer_loops;
    uint32_t saved_header = k->header_loops;
    memset(&k->loops, 0, sizeof k->loops);
    k->header_loops = 0;
    k->defer_depth = 0;
    k->defer_loops = 0;
    k->ret = ret;
    bool saved_pure = k->pure;
    uint32_t saved_self = k->self_local;
    /* A literal in an `assert` is pure code (14.2), and its body is a
     * function body, not the expression of the `assert`: it may assign its
     * locals and return. */
    uint8_t saved_contract = k->contract;
    k->contract = 0;
    k->pure |= pure_lit;
    scope_open(k);
    Sym self_sym = intern(&c->names, "self", 4);
    for (uint32_t i = 0; i < np; i++) {
        NodeId pnode = ast_list(k->ast, n->a)[i];
        uint32_t l = add_local(k, names[i], ps[i], pnode, ms[i] == PM_MUT ? LK_MUT_PARAM : LK_VALUE,
                               ms[i] != PM_BORROW);
        k->t->res[pnode] = (Res){ RES_LOCAL, l, 0 };
        /* Only a decorated method's forwarding body has a parameter named
         * `self`, which `self` then means (4.8, decorate.c). */
        if (names[i] == self_sym)
            k->self_local = l + 1;
        else
            declare(k, names[i], l, pnode);
    }
    uint32_t nulls_at = k->ret_nulls.len;
    if (n->flags & NF_ARROW) {
        NodeId body = n->c;
        while (ast_node(k->ast, body)->kind == N_PAREN)
            body = ast_node(k->ast, body)->a;
        TypeId rv = find_type(k, ret);
        if (ast_node(k->ast, body)->kind == N_NULL_LIT && is_var(k, rv) && var_class(k, rv) == VC_ANY)
            vec_push(&c->arena, &k->ret_nulls, body);
        else
            check_expect(k, n->c, ret);
    } else {
        check_block(k, n->c, false);
    }
    /* The `null`s returned before the result was given: checked against
     * it, or each `type-mismatch` when no value gave one (5.11). */
    for (uint32_t i = nulls_at; i < k->ret_nulls.len; i++) {
        NodeId x = k->ret_nulls.items[i];
        TypeId rv = find_type(k, ret);
        if (is_var(k, rv) && var_class(k, rv) == VC_ANY) {
            kerr(k, x, "type-mismatch", "`null` needs an expected optional type");
            bad(k, x);
        } else {
            check_expect(k, x, ret);
        }
    }
    k->ret_nulls.len = nulls_at;
    scope_close(k);
    k->pure = saved_pure;
    k->contract = saved_contract;
    k->self_local = saved_self;
    k->ret = saved_ret;
    memcpy(&k->loops, saved_loops, sizeof k->loops);
    k->defer_depth = saved_defer;
    k->defer_loops = saved_defer_loops;
    k->header_loops = saved_header;
    k->lits.len--;
    /* A result that nothing determined is `void`. */
    if (is_var(k, ret) && var_class(k, ret) == VC_ANY)
        unify(k, ret, TY_VOID);
    /* Untyped constants alone default together (5.11, 2.7): with no
     * written or expected result type, a result only constants gave is
     * `f64` when one is a float, else `i64`, not left open to a later use. */
    if (!n->b && !ft) {
        TypeId rv = find_type(k, ret);
        if (is_var(k, rv) && var_class(k, rv) != VC_ANY)
            unify(k, rv, var_class(k, rv) == VC_FLOAT ? TY_F64 : TY_I64);
    }
    /* An inferred result is never parameter-only either (3.6). */
    if (!n->b && !ft) {
        TypeId rz = zonk(k, ret, 0);
        if (!type_mentions_var(c, rz))
            po_check(c, k->ast, e, rz, false, "the result of a function literal");
    }
    k->t->res[e] = (Res){ RES_CLOSURE, index, 0 };
    if (managed || once) {
        /* An object holds the captures, so none may be scoped or
         * parameter-only (5.11, 7.10): reported at its first use in the literal. */
        const ClosureInfo *cp = &k->body->closures.items[index];
        for (uint32_t i = 0; i < cp->captures.len; i++) {
            TypeId lt0 = zonk(k, k->body->locals.items[cp->captures.items[i]].type, 0);
            if (lt0 == TY_ERROR)
                continue;
            if (type_is_scoped(c, lt0)) {
                kerr(k, cp->capture_at.items[i], "lexical-reference-use",
                     "a scoped value cannot be captured by a stored closure");
                ok = false;
                continue;
            }
            if (!managed)
                continue;
            if (type_mentions_var(c, lt0))
                vec_push(&c->arena, &k->deferred, ((Deferred){ DF_CAPTURE_SEND, cp->capture_at.items[i], lt0 }));
            if (type_po_bad(c, lt0, false)
                && po_report(c, k->ast, cp->capture_at.items[i], lt0, "stored in a closure"))
                ok = false;
            else if (!type_mentions_var(c, lt0) && !type_sendable(c, lt0)) {
                kerr(k, cp->capture_at.items[i], "capture-not-sendable",
                     "a stored closure capture must be `Send`; `%s` may contain controller authority", tname(k, lt0));
                ok = false;
            }
        }
    }
    /* A `pure` literal has no `mut` parameter and no parameter of a
     * mutable slice or view type (14.1), also one its expected type
     * gives. */
    if (lit_pur == PUR_PURE)
        for (uint32_t i = 0; i < np; i++)
            if (ps[i] && ps[i] != TY_ERROR
                && (ms[i] == PM_MUT || type_grants_mut(c, find_type(k, ps[i])))) {
                kerr(k, ast_list(k->ast, n->a)[i], "impure-operation",
                     "a `pure` function literal cannot have a parameter it could change (14.1)");
                ok = false;
            }
    if (ok && pur_bad) {
        kerr(k, e, "type-mismatch", "`%s` is expected, and this function literal is not written `%s` (5.11)",
             tname(k, ft), want_pur == PUR_PURE ? "pure fn" : "hermetic fn");
        ok = false;
    }
    if (!ok)
        return bad(k, e);
    TypeId lt = type_fn(c, ret, ps, ms, np);
    lt = set_type(k, e, lit_pur ? type_fn_with_purity(c, lt, lit_pur) : lt);
    if (managed) {
        k->t->coerce[e] = once ? type_once_fn(c, lt) : type_shared(c, lt);
        return k->t->coerce[e];
    }
    return lt;
}

static bool writer_access(Checker *k, NodeId e, TypeId t)
{
    if (!type_is_scoped_param(k->c, t)
        || (k->lexical_receiver == e && !k->lits.len && !k->defer_depth && !k->task_frames.len))
        return true;
    kerr(k, e, "lexical-reference-use",
         "a `scoped` type parameter can only be used as a method receiver or forwarded as a whole `mut`/read argument");
    return false;
}

/* Each active loan restricts the local or parameter it came from. */
static bool lexical_access(Checker *k, NodeId e, uint32_t id, bool writing)
{
    LocalInfo *local = &k->body->locals.items[id];
    for (uint32_t i = 0; i < k->lexical_loans.len; ++i) {
        LexicalLoan loan = k->lexical_loans.items[i];
        if (loan.local != id)
            continue;
        if (!loan.is_mut && !writing)
            continue;
        if (loan.field && k->lexical_field && loan.field != k->lexical_field)
            continue;
        if (local->lexical_ref)
            kerr(k, e, "lexical-borrow-conflict",
                 "`%s` is suspended by a reborrow until the reborrow's block ends",
                 sym(k, local->name));
        else {
            const char *name = k->self_local == id + 1 ? "self" : sym(k, local->name);
            kerr(k, e, "lexical-borrow-conflict",
                 loan.is_mut ? "`%s` is exclusively borrowed until the borrow's block ends"
                             : "`%s` is borrowed for reading until the borrow's block ends", name);
        }
        return false;
    }
    return true;
}

static TypeId check_name(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    Path p = resolve_path(k, e);
    switch (p.kind) {
    case P_LOCAL: {
        LocalInfo *l = &k->body->locals.items[p.id];
        k->t->res[e] = (Res){ RES_LOCAL, p.id, 0 };
        k->local_uses.items[p.id]++;
        if (k->generic && !k->subst) {
            vec_push(&c->arena, &k->local_refs, e);
            vec_push(&c->arena, &k->local_refs, p.id);
        }
        if (!writer_access(k, e, l->type))
            return bad(k, e);
        if (l->lexical_ref) {
            bool slice_ref = type_kind(c, l->type) == TY_SLICE;
            bool bad_use = slice_ref
                ? (k->defer_depth || k->task_frames.len)
                : ((k->lexical_use != e && !k->in_scoped_init) || k->lits.len || k->defer_depth || k->task_frames.len);
            if (bad_use) {
                kerr(k, e, "lexical-reference-use", slice_ref
                     ? "a local slice borrow cannot be used inside `defer` or `spawn`"
                     : "a local reference can only be dereferenced here");
                return bad(k, e);
            }
        }
        bool writing = (k->t->flags[e] & NFL_WRITE) || k->in_mut_arg || k->move_arg;
        if (!lexical_access(k, e, p.id, writing))
            return bad(k, e);
        move_note_name(k, e, p.id);
        note_capture(k, p.id, e);
        if (l->kind == LK_CONST) {
            NodeId init = k->local_init.items[p.id];
            if (!init || (k->t->flags[init] & NFL_BAD)) {
                k->t->flags[e] |= NFL_CONST | NFL_BAD;
                return set_type(k, e, l->type == TY_UNTYPED_INT || l->type == TY_UNTYPED_FLOAT
                                          ? TY_ERROR : l->type);
            }
            if (type_is_untyped(l->type)) {
                Exact v = k->t->exact[init];
                mark_untyped(k, e, v);
                return set_type(k, e, new_var(k, v.is_float ? VC_FLOAT : VC_INT));
            }
            const_done(k, e, coerced_const(k, init));
            return set_type(k, e, l->type);
        }
        return set_type(k, e, l->type);
    }
    case P_DECL: {
        Decl *d = decl_get(c, p.id);
        k->t->res[e] = (Res){ RES_DECL, p.id, 0 };
        switch (d->kind) {
        case DK_CONST: case DK_LET: case DK_VAR: case DK_ONCE_LET: case DK_TASK_LOCAL:
            check_var_access(k, e, p.id);
            return decl_value(k, p.id, e);
        case DK_FN:
            return fn_value(k, e, p.id, p.type);
        default:
            not_implemented(c, k->ast, e, "this kind of declaration as a value");
            return bad(k, e);
        }
    }
    case P_CONST_PARAM: {
        /* A constant parameter (8.2): a constant of its integer type, its
         * argument's value in an instantiation; in the declaration, a
         * constant whose value is not known. */
        set_type(k, e, p.type);
        if (!k->subst) {
            k->t->flags[e] |= NFL_CONST | NFL_BAD | NFL_TYPED;
            return p.type;
        }
        TypeId a = k->subst[p.id];
        uint64_t bits = type_get(c, a)->n;
        bool neg = type_is_signed(p.type) && (int64_t)bits < 0;
        const_done(k, e, cv_int(neg, neg ? (unsigned __int128)(0 - bits) : bits));
        return p.type;
    }
    case P_PARAM_FN:
        return param_fn_value(k, e, p, 0);
    case P_PRED_METHOD:
        not_implemented(c, k->ast, e, "this function as a value");
        return bad(k, e);
    case P_ERROR:
        return bad(k, e);
    case P_BUILTIN:
        kerr(k, e, "type-mismatch", "`%s` can only be called", sym(k, n->a));
        return bad(k, e);
    default:
        kerr(k, e, "type-mismatch", "`%s` is not a value", sym(k, n->a));
        return bad(k, e);
    }
}

/* A unit variant (or a payload variant, which needs a literal). */
static TypeId variant_value(Checker *k, NodeId e, TypeId enum_type, uint32_t v)
{
    Compiler *c = k->c;
    DeclId d = type_decl(c, enum_type);
    Variant *var = decl_variant(c, d, v);
    k->t->res[e] = (Res){ RES_VARIANT, v, 0 };
    note_member_use(c, k->ast, e, var->deprecated, decl_get(c, d)->file, var->item, var->name);
    if (var->payload) {
        kerr(k, e, "type-mismatch", var->valued ? "the variant `%s` holds a value; write `%s(value)`"
                                                : "the variant `%s` has a payload; write `%s{ ... }`",
             sym(k, var->name), sym(k, var->name));
        return bad(k, e);
    }
    if (type_c_enum_int(c, enum_type)) {
        enum_values(c, d);
        __int128 val = decl_variant(c, d, v)->value;
        const_done(k, e, cv_int(val < 0, val < 0 ? (unsigned __int128)(-(val + 1)) + 1
                                                  : (unsigned __int128)val));
    } else {
        ConstValue cv = { 0 };
        cv.kind = CV_AGGREGATE;
        cv.mag = v;
        const_done(k, e, cv);
    }
    return set_type(k, e, enum_type);
}

/* The type a shorthand `.Variant`, `.{ ... }` or `.name(...)` refers to
 * for expected type t: the success side of an error union, then the
 * value of an optional (5.8). The error side is never looked into. */
static TypeId shorthand_type(Checker *k, TypeId t)
{
    t = find_type(k, t);
    if (t && t != TY_ERROR && type_kind(k->c, t) == TY_ERRUNION)
        t = find_type(k, type_elem(k->c, t));
    if (t && t != TY_ERROR && type_kind(k->c, t) == TY_OPTIONAL)
        t = find_type(k, type_elem(k->c, t));
    return t;
}

static TypeId check_dot_name(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId t = shorthand_type(k, expected);
    if (t == TY_ERROR)
        return bad(k, e);
    if (!t) {
        kerr(k, e, "missing-expected-type", "`.%s` needs an expected enum type", sym(k, n->a));
        return bad(k, e);
    }
    if (!type_decidable(k, e, t))       /* an open expected type (8.2) */
        return bad(k, e);
    if (type_kind(c, find_type(k, t)) != TY_ENUM) {
        kerr(k, e, "type-mismatch", "`.%s` needs an expected enum type", sym(k, n->a));
        return bad(k, e);
    }
    int32_t v = decl_member_index(c, type_decl(c, t), n->a);
    if (v < 0) {
        kerr(k, e, "unknown-member", "`%s` has no variant `%s`", type_name(c, t), sym(k, n->a));
        return bad(k, e);
    }
    return variant_value(k, e, t, (uint32_t)v);
}

/* ---- Composite literals --------------------------------------------------------- */

/* The named initializers of a struct, payload or union literal (5.8),
 * against fields first..first+count (declared in module `mod`). A union
 * literal (one_field) names exactly one field and has no defaults. */
static bool check_inits(Checker *k, NodeId lit, ListId inits, uint32_t first, uint32_t count,
                        ModuleId mod, uint32_t ofile, const char *what, bool one_field, bool *calls)
{
    Compiler *c = k->c;
    bool ok = true;
    if (one_field && ast_list_len(k->ast, inits) != 1) {
        kerr(k, lit, "union-literal-fields", "a union literal names exactly one field, here %u",
             ast_list_len(k->ast, inits));
        ok = false;
    }
    bool *given = arena_alloc(&c->arena, count + 1);
    bool foreign = !file_in_module(c, k->file, mod);
    if (foreign) {
        for (uint32_t i = 0; i < count; i++)
            if (!c->prog->fields.items[first + i].pub) {
                kerr(k, lit, "private-construction",
                     "%s has private fields and cannot be constructed outside its module", what);
                ok = false;
                foreign = false;
                break;
            }
    }
    for (uint32_t i = 0; i < ast_list_len(k->ast, inits); i++) {
        NodeId in = ast_list(k->ast, inits)[i];
        const Node *ni = ast_node(k->ast, in);
        if (ni->kind != N_NAMED_INIT) {
            check_expr(k, in, TY_NONE);
            kerr(k, in, "type-mismatch", "fields are initialized by name: `name = value`");
            ok = false;
            continue;
        }
        uint32_t found = program_field_find(c, first, count, ni->a);
        int32_t fi = found == UINT32_MAX ? -1 : (int32_t)found;
        if (fi < 0) {
            check_expr(k, ni->b, TY_NONE);
            kerr(k, in, "unknown-member", "%s has no field `%s`", what, sym(k, ni->a));
            ok = false;
            continue;
        }
        if (given[fi]) {
            kerr(k, in, "duplicate-field", "the field `%s` is initialized twice (4.4)", sym(k, ni->a));
            ok = false;
        }
        given[fi] = true;
        k->t->res[in] = (Res){ RES_FIELD, (uint32_t)fi, 0 };
        Field *f = &c->prog->fields.items[first + fi];
        note_member_use(c, k->ast, in, f->deprecated, ofile, f->item, f->name);
        if (check_expect(k, ni->b, f->type) == TY_ERROR)
            ok = false;
        note_move(k, ni->b, false);
        set_type(k, in, f->type);
    }
    for (uint32_t f = 0; f < count && !one_field; f++) {
        if (given[f])
            continue;
        ConstValue v;
        Field *fd = &c->prog->fields.items[first + f];
        if (!fd->default_value) {
            kerr(k, lit, "missing-field", "the field `%s` is not initialized", sym(k, fd->name));
            return false;
        }
        if (!field_default_value(c, first + f, &v)) {
            /* A call (4.4) runs at each literal: no constant. */
            if (field_default_is_call(c, first + f))
                *calls = true;
            else {
                k->t->flags[lit] |= NFL_CONST | NFL_BAD;
                ok = false;
            }
        }
    }
    return ok;
}

static bool all_const(Checker *k, ListId l, bool named)
{
    for (uint32_t i = 0; i < ast_list_len(k->ast, l); i++) {
        NodeId x = ast_list(k->ast, l)[i];
        if (named)
            x = ast_node(k->ast, x)->b;
        if (!is_const(k, x))
            return false;
    }
    return true;
}

/* Whether callee e is `vec[...]`, `mat[...]` or `complex[...]`, also
 * written `builtin.vec[...]` (4.1), looked up without reporting anything. */
static bool is_simd_constructor(Checker *k, NodeId e)
{
    const Node *n = ast_node(k->ast, e);
    if (n->kind != N_INDEX)
        return false;
    const Node *b = ast_node(k->ast, n->a);
    Sym name, member = 0;
    if (b->kind == N_NAME)
        name = b->a;
    else if (b->kind == N_MEMBER && ast_node(k->ast, b->a)->kind == N_NAME)
        name = ast_node(k->ast, b->a)->a, member = b->b;
    else
        return false;
    uint32_t l;
    if (lookup_local(k, name, &l))
        return false;
    NameRef r = lookup_file_name(k->c, k->file, name);
    if (member) {
        if (r.kind != NK_BUILTIN_NS)
            return false;
        r = lookup_universe(k->c, member);
    }
    return r.kind == NK_BUILTIN && (r.id == BI_VEC || r.id == BI_MAT || r.id == BI_TILE || r.id == BI_COMPLEX);
}

static TypeId check_struct_lit(Checker *k, NodeId e, TypeId t, ListId inits)
{
    Compiler *c = k->c;
    TypeId u = t;
    if (is_simd_type(c, u))
        return simd_literal(k, e, t, inits);
    bool is_union = type_kind(c, u) == TY_UNION;
    if (type_kind(c, u) != TY_STRUCT && !is_union) {
        if (t == TY_CVOID)
            kerr(k, e, "opaque-type-value", "`c_void` has no values: it is only the target of a pointer");
        else
            kerr(k, e, "type-mismatch", "`%s` is not a struct", type_name(c, t));
        for (uint32_t i = 0; i < ast_list_len(k->ast, inits); i++) {
            NodeId in = ast_list(k->ast, inits)[i];
            check_expr(k, ast_node(k->ast, in)->kind == N_NAMED_INIT ? ast_node(k->ast, in)->b : in,
                       TY_NONE);
        }
        return bad(k, e);
    }
    DeclId d = type_decl(c, u);
    Decl *dp = decl_get(c, d);
    k->t->res[e] = (Res){ RES_DECL, d, 0 };
    char what[160];
    snprintf(what, sizeof what, "`%s`", sym(k, dp->name));
    bool calls = false;
    bool saved_scoped = k->in_scoped_init;
    if (type_is_scoped(c, u))
        k->in_scoped_init = true;
    bool ok = check_inits(k, e, inits, dp->first, dp->count, dp->module, dp->file, what, is_union, &calls);
    k->in_scoped_init = saved_scoped;
    set_type(k, e, t);
    /* A union literal is not a constant: ConstValue cannot say which
     * field it sets. */
    if (ok && !is_union && !calls && all_const(k, inits, true))
        mark_const(k, e);
    return ok ? t : TY_ERROR;
}

/* A variant literal is a value of its enum t, or of its payload type
 * where that type is expected, also inside an optional or an error union,
 * looking through both layers of `?T ! E` (3.3). */
static TypeId check_variant_lit(Checker *k, NodeId e, TypeId t, uint32_t v, ListId inits,
                                TypeId expected)
{
    Compiler *c = k->c;
    DeclId d = type_decl(c, t);
    if (expected)
        expected = shorthand_type(k, expected);
    if (expected == TY_ERROR)
        expected = 0;
    if (expected && type_kind(c, expected) == TY_PAYLOAD && type_get(c, expected)->a == d
        && type_get(c, expected)->n == v)
        t = expected;
    Variant *var = decl_variant(c, d, v);
    k->t->res[e] = (Res){ RES_VARIANT, v, 0 };
    note_member_use(c, k->ast, e, var->deprecated, decl_get(c, d)->file, var->item, var->name);
    if (!var->payload || var->valued) {
        for (uint32_t i = 0; i < ast_list_len(k->ast, inits); i++) {
            NodeId in = ast_list(k->ast, inits)[i];
            check_expr(k, ast_node(k->ast, in)->kind == N_NAMED_INIT ? ast_node(k->ast, in)->b : in, TY_NONE);
        }
        if (var->valued)
            kerr(k, e, "type-mismatch", "the variant `%s` holds a value; write `%s(value)`", sym(k, var->name),
                 sym(k, var->name));
        else
            kerr(k, e, "type-mismatch", "the variant `%s` has no payload", sym(k, var->name));
        return bad(k, e);
    }
    char what[160];
    snprintf(what, sizeof what, "the variant `%s`", sym(k, var->name));
    bool calls = false;
    bool ok = check_inits(k, e, inits, var->first_field, var->field_count,
                          decl_get(c, d)->module, decl_get(c, d)->file, what, false, &calls);
    set_type(k, e, t);
    /* An indirect field allocates when built (4.4): not a constant. */
    bool boxed = false;
    for (uint32_t i = 0; i < var->field_count && !boxed; i++)
        boxed = c->prog->fields.items[var->first_field + i].indirect;
    if (ok && !calls && !boxed && all_const(k, inits, true))
        mark_const(k, e);
    return ok ? t : TY_ERROR;
}

/* `E.V(x)` or `.V(x)`: a value variant (3.3, 5.8). The value has the
 * variant's type as its expected type. */
static TypeId check_variant_call(Checker *k, NodeId e, TypeId t, uint32_t v)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    DeclId d = type_decl(c, t);
    Variant *var = decl_variant(c, d, v);
    k->t->res[e] = (Res){ RES_VARIANT, v, 0 };
    note_member_use(c, k->ast, e, var->deprecated, decl_get(c, d)->file, var->item, var->name);
    uint32_t na = ast_list_len(k->ast, n->b);
    const NodeId *args = ast_list(k->ast, n->b);
    if (!var->valued) {
        for (uint32_t i = 0; i < na; i++)
            check_expr(k, ast_node(k->ast, args[i])->kind == N_MUT_ARG ? ast_node(k->ast, args[i])->a : args[i],
                       TY_NONE);
        if (var->payload)
            kerr(k, e, "type-mismatch", "the variant `%s` has a payload; write `%s{ ... }`", sym(k, var->name),
                 sym(k, var->name));
        else
            kerr(k, e, "type-mismatch", "the variant `%s` holds no value; write `%s`", sym(k, var->name),
                 sym(k, var->name));
        return bad(k, e);
    }
    Field *f = &c->prog->fields.items[var->first_field];
    if (na != 1) {
        for (uint32_t i = 0; i < na; i++) {
            NodeId arg = args[i];
            if (ast_node(k->ast, arg)->kind == N_MUT_ARG) {
                if (i == 0)
                    kerr(k, arg, "unexpected-mut-marker", "a value variant's argument is not `mut`");
                arg = ast_node(k->ast, arg)->a;
            }
            if (i == 0)
                check_expect(k, arg, f->type);
            else
                check_expr(k, arg, TY_NONE);
        }
        kerr(k, e, "type-mismatch", "the variant `%s` holds one value: write `%s(value)`", sym(k, var->name),
             sym(k, var->name));
        return bad(k, e);
    }
    NodeId value = args[0];
    if (ast_node(k->ast, value)->kind == N_MUT_ARG) {
        kerr(k, value, "unexpected-mut-marker", "a value variant's argument is not `mut`");
        value = ast_node(k->ast, value)->a;
    }
    bool ok = check_expect(k, value, f->type) != TY_ERROR;
    note_move(k, value, false);
    set_type(k, e, t);
    if (ok && !f->indirect && is_const(k, value))
        mark_const(k, e);
    return ok ? t : TY_ERROR;
}

/* A literal whose type could not be resolved: a type that is not
 * declared (`Nope{ x = y }`), or a generic written without its type
 * arguments, or with another number of them, which 8.2 reads as absent
 * and reports as `type-argument-count` alone. Also used for anonymous
 * literals whose context supplies no struct type. Each field value is still
 * checked, with no expected type, and the field names are not (the
 * struct is unknown) (docs/diagnostics.md, Compile-time errors). */
static TypeId lit_without_type(Checker *k, NodeId e, ListId inits)
{
    for (uint32_t i = 0; i < ast_list_len(k->ast, inits); i++) {
        NodeId in = ast_list(k->ast, inits)[i];
        check_expr(k, ast_node(k->ast, in)->kind == N_NAMED_INIT ? ast_node(k->ast, in)->b : in, TY_NONE);
    }
    return bad(k, e);
}

static TypeId check_composite(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *tn = ast_node(k->ast, n->a);
    if (tn->kind == N_DOT_NAME) {
        TypeId t = shorthand_type(k, expected);
        if (t == TY_ERROR)
            return bad(k, e);
        if (t && !type_decidable(k, e, t))      /* an open expected type (8.2) */
            return bad(k, e);
        if (!t || type_kind(c, t) != TY_ENUM) {
            kerr(k, e, t ? "type-mismatch" : "missing-expected-type", "`.%s{ ... }` needs an expected enum type",
                 sym(k, tn->a));
            return lit_without_type(k, e, n->b);
        }
        int32_t v = decl_member_index(c, type_decl(c, t), tn->a);
        if (v < 0) {
            kerr(k, e, "unknown-member", "`%s` has no variant `%s`", type_name(c, t), sym(k, tn->a));
            return lit_without_type(k, e, n->b);
        }
        return check_variant_lit(k, e, t, (uint32_t)v, n->b, expected);
    }
    if (tn->kind == N_NAME || tn->kind == N_MEMBER) {
        Path p = resolve_path(k, n->a);
        if (p.kind == P_ERROR)
            return lit_without_type(k, e, n->b);
        if (p.kind == P_VARIANT)
            return check_variant_lit(k, e, p.type, p.id, n->b, expected);
        if (p.kind == P_TYPE)
            return check_struct_lit(k, e, p.type, n->b);
        kerr(k, n->a, "type-mismatch", "this is not a type");
        return bad(k, e);
    }
    TypeId t = resolve_local_type(k, n->a);
    if (t == TY_ERROR)
        return lit_without_type(k, e, n->b);
    return check_struct_lit(k, e, t, n->b);
}

/* The type an expected type gives a tuple or array literal (8.2 rule 1):
 * T of an expected `?T`, `T ! E` or `?T ! E`, through both layers, else
 * the expected type itself; the literal then converts (3.10). 0 for none
 * or an open type. */
static TypeId literal_hint(Checker *k, TypeId expected)
{
    Compiler *c = k->c;
    TypeId w = expected ? find_type(k, expected) : TY_NONE;
    if (w && w != TY_ERROR && !is_var(k, w) && type_kind(c, w) == TY_ERRUNION)
        w = find_type(k, type_elem(c, w));
    if (w && w != TY_ERROR && !is_var(k, w) && type_kind(c, w) == TY_OPTIONAL)
        w = find_type(k, type_elem(c, w));
    if (!w || w == TY_ERROR || is_var(k, w))
        return TY_NONE;
    return w;
}

/* The element type an expected type gives the elements of an array
 * literal written without one (5.8, 8.2 rule 1): that of an expected
 * `[M]T`, `[]T` or `[]mut T`, also inside `?A`, `A ! E` or `?A ! E`; 0 for
 * none. */
static TypeId array_elem_hint(Checker *k, TypeId expected)
{
    Compiler *c = k->c;
    TypeId w = literal_hint(k, expected);
    if (!w)
        return TY_NONE;
    if (type_kind(c, w) != TY_ARRAY && type_kind(c, w) != TY_SLICE)
        return TY_NONE;
    TypeId t = find_type(k, type_elem(c, w));
    return t == TY_ERROR ? TY_NONE : t;
}

static bool is_blank_name(Checker *k, NodeId e)
{
    const Node *n = ast_node(k->ast, e);
    return n->kind == N_NAME && sym_len(&k->c->names, n->a) == 1 && sym(k, n->a)[0] == '_';
}

/* `[N]T{ ... }`, `[_]T{ ... }`, `[N]{ ... }` and `[_]{ ... }` (5.8). */
static TypeId check_array_lit(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId elem = n->b ? resolve_local_type(k, n->b) : TY_NONE;
    uint64_t len = 0;
    if (!n->a) {
        /* `[]T{ ... }`: only an array has a literal (5.8). */
        kerr(k, e, "type-mismatch", "a slice type has no literal: write an array literal `[N]%s{ ... }` (5.8)",
             elem == TY_ERROR ? "T" : tname(k, elem));
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->c); i++) {
            NodeId x = ast_list(k->ast, n->c)[i];
            if (ast_node(k->ast, x)->kind != N_NAMED_INIT)
                check_expr(k, x, elem == TY_ERROR ? TY_NONE : elem);
        }
        return bad(k, e);
    }
    uint32_t ne = ast_list_len(k->ast, n->c);
    bool infer_len = is_blank_name(k, n->a);
    /* An open parameter is neither an evaluation failure nor a known zero. */
    TypeId param = TY_NONE;
    if (!infer_len && k->generic && !k->subst) {
        ResolveEnv env;
        resolve_env(k, &env);
        param = array_length_param(c, &env, n->a);
    }
    bool len_ok = param != TY_ERROR;
    if (infer_len) {
        /* `[_]`: the number of elements, which may be none (5.8). */
        len = ne;
    } else if (param == TY_NONE) {
        len_ok = eval_length(k, n->a, NULL, &len);
    }
    bool ok = elem != TY_ERROR && len_ok;
    /* Without an element type: from the expected type, else the elements
     * (typed like the branches of an `if`: each without an expected type,
     * then joined, but `type-mismatch`), else later uses, through an
     * inference variable (5.8). */
    TypeId hint = n->b ? elem : array_elem_hint(k, expected);
    TypeId joined = TY_NONE;
    bool missing_type = false, typed_candidate = false;
    for (uint32_t i = 0; i < ne; i++) {
        NodeId x = ast_list(k->ast, n->c)[i];
        if (ast_node(k->ast, x)->kind == N_NAMED_INIT) {
            kerr(k, x, "type-mismatch", "array elements are not named");
            ok = false;
            continue;
        }
        if (hint || n->b) {
            if (check_expect(k, x, elem == TY_ERROR ? TY_NONE : hint) == TY_ERROR)
                ok = false;
            continue;
        }
        TypeId bt = find_type(k, check_expr(k, x, TY_NONE));
        if (!bt || bt == TY_ERROR) {
            missing_type = true;
            ok = false;
            continue;
        }
        /* A `void` element is a value too (3.2). */
        if (bt == TY_NEVER)
            continue;
        if (!is_untyped(k, x))
            typed_candidate = true;
        if (!joined) {
            joined = bt;
        } else if (!unify(k, joined, bt)) {
            kerr(k, x, "type-mismatch", "the elements have types `%s` and `%s`", tname(k, joined), tname(k, bt));
            ok = false;
        }
    }
    /* An unknown element is not a typed candidate and prevents the
     * all-constant defaulting rule (5.8). Keep independent errors, but
     * do not later range-check constants at an invented default type. */
    if (!n->b && !hint && missing_type && !typed_candidate) {
        for (uint32_t i = 0; i < ne; i++) {
            NodeId x = ast_list(k->ast, n->c)[i];
            if (is_untyped(k, x))
                bad(k, x);
        }
    }
    if (!n->b && !hint && !joined && ok) {
        /* Never from a later use (5.8). */
        kerr(k, e, "cannot-infer-type", "the element type of this array literal cannot be inferred: it has no "
             "expected type and no element; write it, `[N]T{}` (5.8)");
        return bad(k, e);
    }
    if (!n->b)
        elem = hint ? hint : joined ? joined : new_type_var(k, e);
    if (!infer_len && len_ok && ne != 0 && (param || ne != len)) {
        if (param)
            kerr(k, e, "array-literal-length", "a fixed element count cannot match every array length");
        else
            kerr(k, e, "array-literal-length", "the array has %llu elements, but %u are given",
                 (unsigned long long)len, ne);
        ok = false;
    }
    if (ok && ne == 0 && (param || len > 0)) {
        if (is_var(k, elem))
            vec_push(&c->arena, &k->deferred, ((Deferred){ DF_ZERO_VALUE, e, e }));
        else if (!has_zero_value(c, find_type(k, elem), 0)) {
            kerr(k, e, "no-zero-value", "array element type `%s` has no zero value (5.8)", tname(k, elem));
            ok = false;
        }
    }
    /* The written array type remains known after initializer errors
     * (5.8); consumers still check their own independent rules. */
    if (!ok && !(n->b && elem != TY_ERROR && len_ok))
        return bad(k, e);
    TypeId t = param ? type_array_plen(c, elem, param) : type_array(c, elem, len);
    set_type(k, e, t);
    if (ok && !param && all_const(k, n->c, false))
        mark_const(k, e);
    return t;
}

static TypeId check_tuple(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t ne = ast_list_len(k->ast, n->a);
    TypeId want = literal_hint(k, expected);
    bool hint = want && type_kind(c, want) == TY_TUPLE;
    uint32_t nw = hint ? type_list_len(c, want) : 0;
    bool wrong_count = hint && nw != ne;
    if (wrong_count)
        kerr(k, e, "type-mismatch", "the tuple has %u elements, expected %u", ne, nw);
    TypeId *el = arena_alloc(&c->arena, (ne + 1) * sizeof *el);
    bool ok = true;
    for (uint32_t i = 0; i < ne; i++) {
        NodeId x = ast_list(k->ast, n->a)[i];
        TypeId h = hint && i < nw ? type_list(c, want)[i] : TY_NONE;
        el[i] = check_expr(k, x, h);
        /* Without an expected tuple type, an untyped constant element
         * takes its default type at once, whatever the other elements
         * are (5.8, 2.7). */
        if (!h && is_var(k, el[i]) && var_class(k, el[i]) != VC_ANY) {
            unify(k, el[i], var_class(k, el[i]) == VC_FLOAT ? TY_F64 : TY_I64);
            el[i] = find_type(k, el[i]);
        }
        /* Every available slot supplies its own expectation, including
         * conversions and diagnostics, regardless of the tuple's arity.
         * Keep `never` for the value check below. */
        if (h && find_type(k, el[i]) != TY_ERROR && find_type(k, el[i]) != TY_NEVER) {
            if (coerce_to(k, x, el[i], h)) {
                el[i] = h;
            } else {
                report_mismatch(k, x, el[i], h, "type-mismatch");
                el[i] = TY_ERROR;
            }
        }
        if (find_type(k, el[i]) == TY_ERROR)
            ok = false;
        if (find_type(k, el[i]) == TY_NEVER) {
            kerr(k, ast_list(k->ast, n->a)[i], "type-mismatch", "a tuple element must be a value");
            ok = false;
        }
    }
    if (!ok || wrong_count)
        return bad(k, e);
    TypeId t = type_tuple(c, el, ne);
    set_type(k, e, t);
    if (all_const(k, n->a, false))
        mark_const(k, e);
    return t;
}

/* ---- Operators ------------------------------------------------------------------- */

static bool supports(Checker *k, BinaryOp op, TypeId t, int depth);
static DeclId user_comparison(Checker *k, BinaryOp op, TypeId t);

bool param_supports(Checker *k, BinaryOp op, TypeId t)
{
    return supports(k, op, t, 0);
}

static bool is_cmp(BinaryOp op)
{
    return op >= BOP_EQ && op <= BOP_GE;
}

static bool supports_in(Checker *k, BinaryOp op, TypeId t, int depth, U32Map *seen);

/* Whether element type t of a composite supports op: each distinct type
 * is answered once per query (seen: type -> 1 + the answer), so a type
 * built of shared parts costs its number of distinct parts, not the size
 * of its tree. */
static bool supports_elem(Checker *k, BinaryOp op, TypeId t, int depth, U32Map *seen)
{
    uint32_t v;
    if (t && u32map_get(seen, t, &v))
        return v == 2;
    bool r = supports_in(k, op, t, depth, seen);
    if (t)
        u32map_put(&k->c->arena, seen, t, r ? 2 : 1);
    return r;
}

/* Whether a resolved, non-variable type supports op (5.3, 5.4). */
static bool supports(Checker *k, BinaryOp op, TypeId t, int depth)
{
    U32Map seen = { 0 };
    return supports_in(k, op, t, depth, &seen);
}

/* Whether comparison op of distinct type t goes through an `eq` or `cmp`
 * declared for t itself (8.3). */
static bool own_comparison(Checker *k, BinaryOp op, TypeId t)
{
    Compiler *c = k->c;
    if (type_kind(c, t) != TY_DISTINCT)
        return false;
    DeclId md = user_comparison(k, op, t);
    if (!md)
        return false;
    DeclId d = type_decl(c, t);
    DeclId own = decl_get(c, d)->generic ? decl_get(c, d)->generic : d;
    return decl_get(c, md)->owner == own;
}

static bool supports_in(Checker *k, BinaryOp op, TypeId t, int depth, U32Map *seen)
{
    Compiler *c = k->c;
    if (depth > 100)
        return true;
    TypeId u = type_op_underlying(c, t);
    if (type_kind(c, u) == TY_PARAM) {
        /* What the parameter's constraints provide (8.4, 8.5). */
        switch (op) {
        case BOP_OR: case BOP_AND:
        case BOP_LANE_EQ: case BOP_LANE_NE: case BOP_LANE_LT: case BOP_LANE_LE: case BOP_LANE_GT:
        case BOP_LANE_GE:
            return false;
        case BOP_ADD: case BOP_SUB: case BOP_MUL: case BOP_DIV:
            return param_provides_pred(k, u, PI_NUMBER);
        case BOP_EQ: case BOP_NE:
            /* Under `Eq`, `eq` is called instead (8.5). */
            return param_provides_pred(k, u, PI_NUMBER);
        case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE: case BOP_REM:
            return param_provides_pred(k, u, PI_INTEGER) || param_provides_pred(k, u, PI_FLOAT);
        default:
            return param_provides_pred(k, u, PI_INTEGER);
        }
    }
    switch (op) {
    case BOP_OR: case BOP_AND:
        return u == TY_BOOL;
    case BOP_LANE_EQ: case BOP_LANE_NE: case BOP_LANE_LT: case BOP_LANE_LE: case BOP_LANE_GT:
    case BOP_LANE_GE:
        return false;   /* vectors only: simd_binary (3.3) */
    case BOP_ROTATE_LEFT: case BOP_ROTATE_RIGHT:
        return false;   /* only in KIR: the methods (3.2) */
    case BOP_ADD:
        return type_is_numeric(u) || (u == TY_STR && u == t);
    case BOP_SUB: case BOP_MUL: case BOP_DIV: case BOP_REM:
        return type_is_numeric(u);
    case BOP_ADD_WRAP: case BOP_SUB_WRAP: case BOP_MUL_WRAP:
    case BOP_BIT_AND: case BOP_BIT_OR: case BOP_BIT_XOR: case BOP_SHL: case BOP_SHR:
        return type_is_integer(u);
    case BOP_EQ: case BOP_NE: case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE: {
        /* The comparisons of built-in types only, which call no code
         * (5.4): a distinct type's over a number, `bool` or `char`. */
        bool ord = op != BOP_EQ && op != BOP_NE;
        if (type_is_numeric(u) || u == TY_CHAR)
            return true;
        if (u == TY_STR)
            return u == t;
        if (u == TY_BOOL)
            return !ord;
        if (u != t)
            return false;
        switch (type_kind(c, u)) {
        case TY_ENUM: {
            DeclId d = type_decl(c, u);
            if (ord)
                return false;
            for (uint32_t i = 0; i < decl_get(c, d)->count; i++)
                if (decl_variant(c, d, i)->payload)
                    return false;
            return true;
        }
        case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX:
            /* Eq, but not Ord (3.3). */
            return !ord;
        case TY_OPTIONAL:
            /* `==` when the element has it (5.4). */
            return !ord && supports_elem(k, op, find_type(k, type_elem(c, u)), depth + 1, seen);
        case TY_PTR: case TY_EXTFN:
            /* By address (5.4); raw pointers are ordered only at the top,
             * in `unsafe` (pointer_binary). */
            return !ord;
        case TY_VAR:
            return true;
        default:
            return false;
        }
    }
    }
    return false;
}

static const char *op_text(BinaryOp op)
{
    return bop_text(op);
}

void defer(Checker *k, uint8_t kind, NodeId node, NodeId operand)
{
    vec_push(&k->c->arena, &k->deferred, ((Deferred){ kind, node, operand }));
}

/* Folds an untyped binary operation; returns false (reported) on error. */
static bool fold_untyped(Checker *k, NodeId e, BinaryOp op, Exact a, Exact b, Exact *out)
{
    Compiler *c = k->c;
    bool ok;
    switch (op) {
    case BOP_ADD: ok = exact_add(c, a, b, out); break;
    case BOP_SUB: ok = exact_sub(c, a, b, out); break;
    case BOP_MUL: ok = exact_mul(c, a, b, out); break;
    case BOP_DIV: case BOP_REM: {
        Exact zero = exact_int(big_from_u128(c, false, 0));
        if (exact_cmp(c, b, zero) == 0 && !(a.is_float || b.is_float)) {
            kerr(k, e, "constant-overflow", "division by zero in a constant expression");
            return false;
        }
        if (exact_cmp(c, b, zero) == 0) {
            kerr(k, e, "constant-overflow", "a constant division by zero has no exact value (5.9)");
            return false;
        }
        ok = op == BOP_DIV ? exact_div(c, a, b, out) : exact_rem(c, a, b, out);
        break;
    }
    case BOP_BIT_AND: case BOP_BIT_OR: case BOP_BIT_XOR:
        ok = big_bitop(c, op == BOP_BIT_AND ? '&' : op == BOP_BIT_OR ? '|' : '^', a.num, b.num, &out->num);
        out->is_float = false;
        out->den = a.den;
        break;
    case BOP_SHL: case BOP_SHR: {
        unsigned __int128 s;
        if (b.num.neg) {
            kerr(k, e, "constant-overflow", "shift amount out of range in a constant expression");
            return false;
        }
        /* A shift past the bounds of 2.7 gives a value outside them, or,
         * to the right, 0 or -1: cap the amount so no work depends on it. */
        if (!big_to_u128(b.num, &s) || s > 2 * EXACT_INT_BITS)
            s = 2 * EXACT_INT_BITS;
        ok = op == BOP_SHL ? big_shl(c, a.num, (uint64_t)s, &out->num)
                           : big_shr(c, a.num, (uint64_t)s, &out->num);
        out->is_float = false;
        out->den = a.den;
        break;
    }
    default:
        return false;
    }
    if (!ok || !exact_within_bounds(*out)) {
        if (!k->quiet_too_large)
            kerr(k, e, "constant-too-large",
             "this value of a constant expression is outside the bounds of exact evaluation "
             "(integers below 2^512, float numerators and denominators below 2^2048)");
        return false;
    }
    return true;
}

/* Marks e untyped with value v when v lies within the bounds of 2.7
 * (constant-too-large otherwise, and e is a bad constant). */
static bool untyped_result(Checker *k, NodeId e, Exact v)
{
    if (!exact_within_bounds(v)) {
        if (!k->quiet_too_large)
            kerr(k, e, "constant-too-large",
             "this value of a constant expression is outside the bounds of exact evaluation "
             "(integers below 2^512, float numerators and denominators below 2^2048)");
        k->t->flags[e] |= NFL_CONST | NFL_BAD;
        return false;
    }
    mark_untyped(k, e, v);
    return true;
}

static bool int_only(BinaryOp op)
{
    return op == BOP_ADD_WRAP || op == BOP_SUB_WRAP || op == BOP_MUL_WRAP || op == BOP_BIT_AND
        || op == BOP_BIT_OR || op == BOP_BIT_XOR || op == BOP_SHL || op == BOP_SHR;
}

static bool is_null_lit(Checker *k, NodeId e);

static bool is_dot(Checker *k, NodeId e)
{
    /* Parentheses change nothing: `(null) == o` (2.7). */
    for (int guard = 0; guard < 1000 && ast_node(k->ast, e)->kind == N_PAREN; guard++)
        e = ast_node(k->ast, e)->a;
    uint16_t kind = ast_node(k->ast, e)->kind;
    if (kind == N_COMPOSITE || kind == N_CALL)
        return ast_node(k->ast, ast_node(k->ast, e)->a)->kind == N_DOT_NAME;
    return kind == N_DOT_NAME || kind == N_DOT_LIT || kind == N_NULL_LIT;
}

/* The `eq` (for `==` and `!=`) or `cmp` (for orderings) method through
 * which comparison op applies to nominal type t: a declared pure method
 * by which t conforms to `Eq` or `Ord` (8.5). 0 if none. */
static DeclId user_comparison(Checker *k, BinaryOp op, TypeId t)
{
    Compiler *c = k->c;
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM && tk != TY_UNION && tk != TY_DISTINCT)
        return 0;
    bool eq = op == BOP_EQ || op == BOP_NE;
    const char *name = eq ? "eq" : "cmp";
    TypeId sig;
    DeclId md = find_method(c, vis_file(k), t, intern(&c->names, name, strlen(name)), &sig);
    if (!md && tk == TY_DISTINCT) {
        /* A distinct type satisfies the predeclared interfaces of its
         * underlying type and has their methods (3.3): a struct's, an
         * enum's or a union's declared `eq` or `cmp`. */
        TypeId u = type_underlying(c, t);
        TypeKind uk = type_kind(c, u);
        if (uk == TY_STRUCT || uk == TY_ENUM || uk == TY_UNION)
            md = find_method(c, vis_file(k), u, intern(&c->names, name, strlen(name)), &sig);
    }
    if (!md || !satisfies(c, vis_file(k), t, type_iface(c, 0, eq ? PI_EQ : PI_ORD, NULL, 0)))
        return 0;
    return md;
}

/* The type whose method a comparison of values of type t calls: t, or
 * the underlying type of a distinct type that has no such method of its
 * own. */
static TypeId comparison_owner(Checker *k, BinaryOp op, TypeId t)
{
    Compiler *c = k->c;
    if (type_kind(c, t) != TY_DISTINCT || own_comparison(k, op, t))
        return t;
    TypeKind uk = type_kind(c, type_underlying(c, t));
    return uk == TY_STRUCT || uk == TY_ENUM || uk == TY_UNION ? type_underlying(c, t) : t;
}

/* Whether checked operand e names a unit variant of an enum, `.Dir` or
 * `Kind.Dir` (5.4). */
static bool unit_variant_operand(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    for (int guard = 0; guard < 1000 && ast_node(k->ast, e)->kind == N_PAREN; guard++)
        e = ast_node(k->ast, e)->a;
    if (k->t->res[e].kind != RES_VARIANT)
        return false;
    TypeId t = find_type(k, k->t->type[e]);
    if (type_kind(c, t) == TY_OPTIONAL)
        t = find_type(k, type_elem(c, t));
    if (type_kind(c, t) != TY_ENUM || k->t->res[e].id >= decl_get(c, type_decl(c, t))->count)
        return false;
    return !decl_variant(c, type_decl(c, t), k->t->res[e].id)->payload;
}

static bool is_opt_ptr(Compiler *c, TypeId t)
{
    return type_kind(c, t) == TY_OPTIONAL && type_kind(c, type_elem(c, t)) == TY_PTR;
}

/* Pointer arithmetic and ordering (13.1): `p + n`, `p - n`, `p - q`
 * and `<` `<=` `>` `>=` on raw pointers, which need `unsafe`. */
static TypeId pointer_binary(Checker *k, NodeId e, BinaryOp op, TypeId lt, TypeId rt)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (type_kind(c, lt) != TY_PTR || is_opt_ptr(c, rt)) {
        kerr(k, e, "invalid-operand-type", "`%s` does not apply to an optional pointer: unwrap it first",
             op_text(op));
        return bad(k, e);
    }
    if (k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "`%s` on raw pointers requires `unsafe`", op_text(op));
    bool cvoid = type_elem(c, lt) == TY_CVOID;
    if (op == BOP_ADD || op == BOP_SUB) {
        if (cvoid) {
            kerr(k, e, "invalid-operand-type", "`%s` has no arithmetic: `c_void` has no size", tname(k, lt));
            return bad(k, e);
        }
        if (op == BOP_SUB && (type_kind(c, rt) == TY_PTR || is_opt_ptr(c, rt))) {
            if (rt != lt) {
                kerr(k, e, "type-mismatch", "`-` takes two pointers of one type, found `%s` and `%s`",
                     tname(k, lt), tname(k, rt));
                return bad(k, e);
            }
            return set_type(k, e, TY_ISIZE);
        }
        if (!unify(k, rt, TY_USIZE)) {
            kerr(k, n->b, "type-mismatch", "a pointer moves by a `usize`, not a `%s`", tname(k, rt));
            return bad(k, e);
        }
        return set_type(k, e, lt);
    }
    if (rt != lt) {
        kerr(k, e, "type-mismatch", "`%s` orders two pointers of one type, found `%s` and `%s`", op_text(op),
             tname(k, lt), tname(k, rt));
        return bad(k, e);
    }
    return set_type(k, e, TY_BOOL);
}

/* One binary node whose left operand has type lt (already checked). */
static TypeId binary_node(Checker *k, NodeId e, TypeId lt, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    BinaryOp op = (BinaryOp)n->op;
    TypeId rt;
    bool logic = op == BOP_OR || op == BOP_AND;
    bool shift = op == BOP_SHL || op == BOP_SHR;
    /* Evaluation of a constant expression stops at its first value outside
     * the bounds of 2.7: one constant-too-large per expression. */
    bool quiet = (k->t->flags[n->a] & (NFL_CONST | NFL_BAD)) == (NFL_CONST | NFL_BAD);
    k->quiet_too_large += quiet;
    if (logic) {
        rt = check_expr(k, n->b, TY_BOOL);
    } else if (shift) {
        rt = check_expr(k, n->b, TY_NONE);
    } else {
        TypeId hint = find_type(k, lt);
        if ((op == BOP_ADD || op == BOP_SUB) && (type_kind(c, hint) == TY_PTR || is_opt_ptr(c, hint)))
            hint = TY_USIZE;        /* `p + n` (13.1) */
        rt = check_expr(k, n->b, hint == TY_ERROR ? TY_NONE : hint);
    }
    k->quiet_too_large -= quiet;
    /* Two references of one type compare their targets (5.4, 7.3); a
     * `shared T` has no operators (5.4). */
    TypeId fl = find_type(k, lt), fr = find_type(k, rt);
    if ((op == BOP_EQ || op == BOP_NE || op == BOP_LT || op == BOP_LE || op == BOP_GT || op == BOP_GE)
        && type_kind(c, fl) == TY_BORROW && fl == fr) {
        lt = auto_deref(k, n->a, lt);
        rt = auto_deref(k, n->b, rt);
    }
    note_value_use(k, n->a, MU_BORROW);      /* operators borrow their operands */
    note_value_use(k, n->b, MU_BORROW);
    lt = find_type(k, lt);
    rt = find_type(k, rt);
    if (lt == TY_ERROR || rt == TY_ERROR) {
        /* An untyped operand meets no type here; a failed constant fails
         * the constant expression around it. */
        consume(k, n->a);
        consume(k, n->b);
        if ((k->t->flags[n->a] | k->t->flags[n->b]) & NFL_BAD)
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
        return bad(k, e);
    }
    if (lt == TY_NEVER || rt == TY_NEVER) {
        kerr(k, lt == TY_NEVER ? n->a : n->b, "invalid-operand-type",
             "an expression that never completes cannot be an operand");
        return bad(k, e);
    }
    if (is_cmp(op) && !is_null_lit(k, n->a) && !is_null_lit(k, n->b)
        && (type_kind(c, lt) == TY_BORROW || type_kind(c, rt) == TY_BORROW)) {
        /* A reference and a value do not compare (5.4); two references
         * of one type compared their targets above. */
        consume(k, n->a);
        consume(k, n->b);
        kerr(k, e, "operand-type-mismatch", "`%s` and `%s` do not compare; `*` reaches the target of a "
             "reference (7.3)", tname(k, lt), tname(k, rt));
        return bad(k, e);
    }
    if ((op == BOP_ADD || op == BOP_SUB || op == BOP_LT || op == BOP_LE || op == BOP_GT || op == BOP_GE)
        && (type_kind(c, lt) == TY_PTR || is_opt_ptr(c, lt)))
        return pointer_binary(k, e, op, lt, rt);
    if (bop_lanewise(op) && !is_simd_operand(k, lt) && !is_simd_operand(k, rt)) {
        /* `.<` and the other lane-wise comparisons are defined only on
         * vectors (3.3). A variable that may still become a vector type is
         * left to a later bhopc. */
        if ((type_kind(c, lt) == TY_VAR && var_class(k, lt) == VC_ANY)
            || (type_kind(c, rt) == TY_VAR && var_class(k, rt) == VC_ANY)) {
            not_implemented(c, k->ast, e, "a lane-wise comparison of operands of unknown type");
            return bad(k, e);
        }
        kerr(k, e, "invalid-operand-type", "`%s` is defined only on vectors, found `%s`", op_text(op),
             tname(k, type_kind(c, lt) == TY_VAR ? rt : lt));
        return bad(k, e);
    }
    bool opt_eq = (op == BOP_EQ || op == BOP_NE)
                  && (type_kind(c, lt) == TY_OPTIONAL || type_kind(c, rt) == TY_OPTIONAL);
    if ((is_simd_operand(k, lt) || is_simd_operand(k, rt)) && !opt_eq) {
        /* (`?vec == vec` converts the vector to an optional below.) */
        TypeId r = simd_binary(k, e, op, n->a, n->b, lt, rt);
        if (r == TY_ERROR)
            return bad(k, e);
        set_type(k, e, r);
        if ((k->t->flags[n->a] | k->t->flags[n->b]) & NFL_BAD)
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
        else if (is_const(k, n->a) && is_const(k, n->b))
            mark_const(k, e);
        return r;
    }
    bool lv = type_kind(c, lt) == TY_VAR, rv = type_kind(c, rt) == TY_VAR;
    if (type_is_transparent_refinement(c, lt)) {
        TypeId b = type_refinement_base(c, lt);
        record_coerce(k, n->a, lt, b);
        lt = b;
    }
    if (type_is_transparent_refinement(c, rt)) {
        TypeId b = type_refinement_base(c, rt);
        record_coerce(k, n->b, rt, b);
        rt = b;
    }
    if ((op == BOP_EQ || op == BOP_NE) && !unify(k, lt, rt)) {
        /* `?T == T` and `T == ?T`: the `T` converts to `?T` (5.4). */
        if (type_kind(c, lt) == TY_OPTIONAL && coerce_to(k, n->b, rt, lt))
            rt = lt;
        else if (type_kind(c, rt) == TY_OPTIONAL && coerce_to(k, n->a, lt, rt))
            lt = rt;
        lt = find_type(k, lt);
        rt = find_type(k, rt);
        lv = type_kind(c, lt) == TY_VAR;
        rv = type_kind(c, rt) == TY_VAR;
    }
    if ((op == BOP_EQ || op == BOP_NE) && type_kind(c, lt) == TY_OPTIONAL
        && (is_null_lit(k, n->a) || is_null_lit(k, n->b))) {
        /* `x == null` tests any optional (5.4). */
        if (!unify(k, lt, rt)) {
            kerr(k, e, "operand-type-mismatch", "`%s` needs operands of the same type, found `%s` and `%s`",
                 op_text(op), tname(k, lt), tname(k, rt));
            return bad(k, e);
        }
        return set_type(k, e, TY_BOOL);
    }
    if ((op == BOP_EQ || op == BOP_NE) && (unit_variant_operand(k, n->a) || unit_variant_operand(k, n->b))) {
        /* `k == .Dir` of an enum whose variants are all unit variants,
         * which has `==`; any other enum's variant is tested with `is`
         * (5.4). */
        TypeId et = type_kind(c, lt) == TY_OPTIONAL ? find_type(k, type_elem(c, lt)) : lt;
        if (type_kind(c, et) == TY_ENUM && supports(k, op, et, 0) && unify(k, lt, rt))
            return set_type(k, e, TY_BOOL);
    }
    if (!lv && !supports(k, op, lt, 0)) {
        kerr(k, n->a, "invalid-operand-type", "`%s` is not defined for `%s`%s", op_text(op), tname(k, lt),
             deref_hint(k, lt));
        return bad(k, e);
    }
    if (!rv && !supports(k, shift ? BOP_SHL : op, rt, 0)) {
        kerr(k, n->b, "invalid-operand-type", "`%s` is not defined for `%s`%s", op_text(op), tname(k, rt),
             deref_hint(k, rt));
        return bad(k, e);
    }
    if (shift) {
        if (lv && var_class(k, lt) == VC_FLOAT) {
            kerr(k, n->a, "invalid-operand-type", "`%s` is not defined for floating-point values",
                 op_text(op));
            return bad(k, e);
        }
        if (rv && var_class(k, rt) == VC_FLOAT) {
            kerr(k, n->b, "invalid-operand-type", "a shift amount must be an integer");
            return bad(k, e);
        }
        if (lv && !is_untyped(k, n->a))
            defer(k, DF_INTEGER, e, n->a);
        if (rv && !is_untyped(k, n->b))
            defer(k, DF_INTEGER, e, n->b);
    } else {
        if (!unify(k, lt, rt)) {
            if (var_class(k, rt) == VC_FLOAT || var_class(k, lt) == VC_FLOAT)
                kerr(k, lv ? n->a : n->b, "float-constant-to-integer",
                     "a floating-point constant cannot have type `%s`", tname(k, lv ? rt : lt));
            else
                kerr(k, e, "operand-type-mismatch", "`%s` needs operands of the same type, found `%s` and `%s`",
                     op_text(op), tname(k, lt), tname(k, rt));
            return bad(k, e);
        }
        TypeId ut = find_type(k, lt);
        if (type_kind(c, ut) == TY_VAR) {
            if (int_only(op) && var_class(k, ut) == VC_FLOAT) {
                kerr(k, e, "invalid-operand-type", "`%s` is not defined for floating-point values",
                     op_text(op));
                return bad(k, e);
            }
            if (int_only(op) && !(is_untyped(k, n->a) && is_untyped(k, n->b)))
                defer(k, DF_INTEGER, e, n->a);
        } else if (!supports(k, op, ut, 0)) {
            kerr(k, e, "invalid-operand-type", "`%s` is not defined for `%s`", op_text(op), tname(k, ut));
            return bad(k, e);
        }
    }
    if (is_cmp(op))
        defer(k, op == BOP_EQ || op == BOP_NE ? DF_COMPARE : DF_COMPARE_ORD, e, n->a);
    TypeId result = is_cmp(op) ? TY_BOOL : lt;    /* `&&` on a distinct bool gives it (3.3) */
    set_type(k, e, result);
    /* Constants (5.9). An untyped operand of a failed constant operand
     * fails with it, and meets no type of its own. */
    if (((k->t->flags[n->a] & (NFL_CONST | NFL_BAD)) == (NFL_CONST | NFL_BAD) && is_untyped(k, n->b))
        || ((k->t->flags[n->b] & (NFL_CONST | NFL_BAD)) == (NFL_CONST | NFL_BAD) && is_untyped(k, n->a))) {
        consume(k, n->a);
        consume(k, n->b);
        k->t->flags[e] |= NFL_CONST | NFL_BAD;
        return result;
    }
    if (is_untyped(k, n->a) && is_untyped(k, n->b) && !is_cmp(op) && !logic
        && op != BOP_ADD_WRAP && op != BOP_SUB_WRAP && op != BOP_MUL_WRAP) {
        Exact a = k->t->exact[n->a], b = k->t->exact[n->b], r;
        if ((int_only(op)) && (a.is_float || b.is_float)) {
            kerr(k, e, "invalid-operand-type", "`%s` is not defined for floating-point values",
                 op_text(op));
            return bad(k, e);
        }
        if (!fold_untyped(k, e, op, a, b, &r)) {
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
            consume(k, n->a);
            consume(k, n->b);
            return result;
        }
        consume(k, n->a);
        consume(k, n->b);
        if (shift) {
            /* The amount's type is independent: give it no say. */
            unify(k, rt, lt);
        }
        mark_untyped(k, e, r);
        return result;
    }
    if (is_const(k, n->a) && is_const(k, n->b) && type_kind(c, find_type(k, lt)) != TY_OPTIONAL)
        mark_const(k, e);
    /* The specified exception for wrapping constants (5.9): the whole
     * typed constant expression receives its context's integer width. */
    if ((op == BOP_ADD_WRAP || op == BOP_SUB_WRAP || op == BOP_MUL_WRAP)
        && is_untyped(k, n->a) && is_untyped(k, n->b)) {
        TypeId hint = shorthand_type(k, expected);
        if (type_is_integer(hint))
            unify(k, result, hint);
    }
    if (shift && lv && var_class(k, lt) == VC_INT) {
        TypeId hint = shorthand_type(k, expected);
        if (type_is_integer(hint))
            unify(k, result, hint);
        return result;
    }
    /* This is a value, rather than an untyped constant expression (2.7,
     * 8.2). Finish its numeric type here, before an enclosing operator or
     * binding can constrain an otherwise open conditional operand. */
    default_var_of(k, result, 0);
    return result;
}

/* Binary chains: the left spine is walked iteratively (DESIGN.md 4.1). */
static TypeId check_binary(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    Vec(NodeId) spine = { 0 };
    NodeId x = e;
    while (ast_node(k->ast, x)->kind == N_BINARY) {
        vec_push(&c->arena, &spine, x);
        x = ast_node(k->ast, x)->a;
    }
    /* x is the leftmost operand. In a comparison with a `.Variant` on the
     * left, the right operand is checked first and gives the type. */
    NodeId first = spine.items[spine.len - 1];
    const Node *fn = ast_node(k->ast, first);
    TypeId lt;
    BinaryOp op0 = (BinaryOp)fn->op;
    if (!is_cmp(op0) && op0 != BOP_AND && op0 != BOP_OR && !bop_lanewise(op0) && is_dot(k, x)
        && ast_node(k->ast, x)->kind != N_DOT_LIT && ast_node(k->ast, x)->kind != N_COMPOSITE) {
        /* `.V + x`: the right operand gives `.V` its type, and the
         * operator is then what it is on that type (8.2 rule 1), which
         * has none for an enum, a struct or an optional. */
        TypeId rt = check_expr(k, fn->b, TY_NONE);
        bool both = find_type(k, rt) == TY_ERROR && is_dot(k, fn->b);
        lt = find_type(k, check_expr(k, x, both ? TY_NONE : rt));
        if (lt != TY_ERROR && find_type(k, rt) != TY_ERROR)
            kerr(k, x, "invalid-operand-type", "`%s` is not defined for `%s`", op_text(op0), tname(k, lt));
        bad(k, first);
        lt = TY_ERROR;
        spine.len--;
    } else if (is_cmp((BinaryOp)fn->op) && is_dot(k, x)) {
        TypeId rt = check_expr(k, fn->b, TY_NONE);
        /* In `.A == .B` and `null == null` neither operand gives the
         * other a type: each is reported (5.4, 2.7). */
        bool both = find_type(k, rt) == TY_ERROR && is_dot(k, fn->b);
        lt = check_expr(k, x, both ? TY_NONE : rt);
        /* Now finish `first` without checking its right side again. */
        lt = find_type(k, lt);
        rt = find_type(k, rt);
        bool null_eq = (ast_node(k->ast, x)->kind == N_NULL_LIT || unit_variant_operand(k, x))
                       && (fn->op == BOP_EQ || fn->op == BOP_NE);
        if (lt == TY_ERROR || rt == TY_ERROR) {
            bad(k, first);
        } else if (!null_eq && !supports(k, (BinaryOp)fn->op, lt, 0)) {
            kerr(k, x, "invalid-operand-type", "`%s` is not defined for `%s`",
                 op_text((BinaryOp)fn->op), tname(k, lt));
            bad(k, first);
        } else if (!unify(k, lt, rt)
                   && !(null_eq && type_kind(c, rt) == TY_OPTIONAL && coerce_to(k, x, lt, rt))) {
            /* (`.Variant == o` of an optional `o`: the variant converts
             * to the optional, 5.4.) */
            kerr(k, first, "operand-type-mismatch", "`%s` needs operands of the same type",
                 op_text((BinaryOp)fn->op));
            bad(k, first);
        } else {
            set_type(k, first, TY_BOOL);
            if (is_const(k, x) && is_const(k, fn->b) && !null_eq)
                mark_const(k, first);
        }
        lt = k->t->type[first];
        spine.len--;
    } else {
        /* The other operand supplies context; the result's surrounding
         * expectation does not flow through arithmetic (8.2). */
        TypeId hint = op0 == BOP_OR || op0 == BOP_AND ? TY_BOOL : TY_NONE;
        lt = check_expr(k, x, hint);
    }
    while (spine.len) {
        NodeId b = spine.items[--spine.len];
        lt = binary_node(k, b, lt, b == e ? expected : TY_NONE);
    }
    return lt;
}

/* Unary operators on vectors, matrices and complex numbers. */
static TypeId simd_unary_node(Checker *k, NodeId e, TypeId t)
{
    const Node *n = ast_node(k->ast, e);
    TypeId r = simd_unary(k, e, (UnaryOp)n->op, t);
    if (r == TY_ERROR)
        return bad(k, e);
    set_type(k, e, r);
    if (k->t->flags[n->a] & NFL_BAD)
        k->t->flags[e] |= NFL_CONST | NFL_BAD;
    else if (is_const(k, n->a))
        mark_const(k, e);
    return r;
}

/* Whether local l is captured by a function literal being checked (5.14). */
static bool move_captured(Checker *k, uint32_t l)
{
    if (k->lits.len && l < k->body->closures.items[k->lits.items[k->lits.len - 1]].first_local)
        return !k->body->closures.items[k->lits.items[k->lits.len - 1]].once;
    return false;
}

/* A move error the lowering's move checker would report too: held, so
 * that lowering runs and reports the other moves of the body with it
 * (diag_settle_held_late). */
static void kheld(Checker *k, NodeId at, const char *slug, const char *fmt, ...) BHOPC_PRINTF(4, 5);
static void kheld(Checker *k, NodeId at, const char *slug, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Span s = ast_span(k->ast, at);
    diag_report(k->c, SEV_HELD, slug, s.file, s.start, node_range_end(k->c, k->ast, at), s.line, s.col, "%s", buf);
}

/* Checks the operand x of `move` at node at (5.14): a place that can be
 * moved from, whatever its type. Reports `move-not-a-place` or
 * `move-out-of-place`. */
static void check_move_operand(Checker *k, NodeId at, NodeId x)
{
    Compiler *c = k->c;
    const char *why = NULL;
    for (int guard = 0; guard < 1000000; guard++) {
        const Node *n = ast_node(k->ast, x);
        if (n->kind == N_PAREN) {
            x = n->a;
            continue;
        }
        if (is_auto_deref(k, x)) {
            why = "it is reached through a reference";
            break;
        }
        if (k->t->flags[x] & NFL_UNWRAP) {
            kerr(k, at, "move-not-a-place", "`move` takes a place, and an unwrap of `try` is a value");
            return;
        }
        if (n->kind == N_MEMBER && k->t->res[x].kind == RES_FIELD) {
            TypeId bt = find_type(k, k->t->type[n->a]);
            if (bt && bt != TY_ERROR && type_drop(c, bt)) {
                why = "its value's type has a `drop` method, which must see the whole value";
                break;
            }
            x = n->a;
            continue;
        }
        if (n->kind == N_TUPLE_INDEX) {
            x = n->a;
            continue;
        }
        if (n->kind == N_UNWRAP) {
            x = n->a;               /* `move o!` moves o (5.5) */
            continue;
        }
        if (n->kind == N_INDEX) {
            why = "an element cannot be moved out";
            break;
        }
        if (n->kind == N_UNARY && n->op == UOP_DEREF) {
            why = "it is reached through a pointer";
            break;
        }
        if ((n->kind == N_NAME || n->kind == N_SELF_VALUE) && k->t->res[x].kind == RES_LOCAL) {
            uint32_t l = k->t->res[x].id;
            const LocalInfo *li = &k->body->locals.items[l];
            if (li->kind == LK_CONST) {
                kerr(k, at, "move-not-a-place", "`move` takes a place, and a `const` is a value");
                return;
            }
            if (move_captured(k, l))
                why = "a function literal captures it, and may be called again";
            else if (li->kind == LK_MUT_PARAM)
                why = "a `mut` parameter is the caller's binding";
            else if (loop_elem_local(li)) {
                /* Also of a plain type (6.5). */
                kheld(k, at, "move-out-of-place", "this place cannot be moved out of: the variable of a loop "
                     "over a place borrows its element%s", for_move_hint(c, k->ast, li->lent_by));
                return;
            }
            else if (li->is_param && borrowed_param(k, l)
                     && !(li->kind == LK_VALUE && type_is_mut_view(c, find_type(k, li->type))))
                why = "a borrowed parameter is the caller's value";
            else if (li->of_borrowed)
                why = "it is a part of a place, or a block parameter not declared `move`";
            break;
        }
        if ((n->kind == N_NAME || n->kind == N_MEMBER) && k->t->res[x].kind == RES_DECL) {
            DeclKind dk = decl_get(c, k->t->res[x].id)->kind;
            if (dk == DK_LET || dk == DK_VAR)
                why = "a module-level binding cannot be moved out";
            else
                kerr(k, at, "move-not-a-place", "`move` takes a place, not a value");
            if (why)
                break;
            return;
        }
        kerr(k, at, "move-not-a-place", "`move` takes a place; this expression already gives a value "
             "that nothing else holds");
        return;
    }
    if (why)
        kheld(k, at, "move-out-of-place", "this place cannot be moved out of: %s", why);
}

static TypeId check_unary(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (n->op == UOP_LEXICAL_MUT || n->op == UOP_LEXICAL_REF)
        return check_lexical_loan(k, e);
    if (n->op == UOP_MOVE) {
        /* `move e` (5.14): the value of the place e, which ends. */
        bool saved_move = k->move_arg;
        k->move_arg = true;
        k->keep_union = true;
        TypeId t = check_expr(k, n->a, expected);
        k->move_arg = saved_move;
        note_value_use(k, n->a, MU_MOVE);
        /* The contract forbids the written move even if its operand failed. */
        if (k->in_parallel && parallel_root_local(k, n->a) != UINT32_MAX) {
            uint32_t l = parallel_root_local(k, n->a);
            kerr(k, e, "parallel-mut-capture",
                 "a `parallel` body cannot mutate or move enclosing variable `%s`",
                 sym(k, k->body->locals.items[l].name));
            return bad(k, e);
        }
        if (k->contract) {
            kerr(k, e, "contract-side-effect", "the expression of an `assert` has no side effects: no `move`");
            return bad(k, e);
        }
        if (find_type(k, t) == TY_ERROR)
            return bad(k, e);
        check_move_operand(k, e, n->a);
        return set_type(k, e, t);
    }
    note_value_use(k, n->a, MU_BORROW);
    switch (n->op) {
    case UOP_NOT: {
        TypeId t = find_type(k, check_expr(k, n->a, TY_BOOL));
        if (t == TY_ERROR)
            return bad(k, e);
        if (is_simd_operand(k, t))
            return simd_unary_node(k, e, t);
        /* A distinct type over `bool` gives itself, as `&&` does (5.4, 3.3). */
        TypeId r = type_kind(c, t) != TY_VAR && type_op_underlying(c, t) == TY_BOOL
            ? t : TY_BOOL;
        if (r == TY_BOOL && !unify(k, t, TY_BOOL)) {
            kerr(k, e, "invalid-operand-type", "`!` needs a `bool` operand, found `%s`", tname(k, t));
            return bad(k, e);
        }
        set_type(k, e, r);
        if (is_const(k, n->a))
            mark_const(k, e);
        return r;
    }
    case UOP_NEG: case UOP_BITNOT: {
        TypeId t = find_type(k, check_expr(k, n->a, expected));
        if (t == TY_ERROR)
            return bad(k, e);
        if (is_simd_operand(k, t))
            return simd_unary_node(k, e, t);
        const char *o = n->op == UOP_NEG ? "-" : "~";
        if (type_kind(c, t) != TY_VAR) {
            TypeId u = type_op_underlying(c, t);
            bool ok = n->op == UOP_NEG ? type_is_signed(u) || type_is_float(u) : type_is_integer(u);
            /* A type parameter: `-` under Float, since Number and Integer
             * admit unsigned types; `~` under Integer (8.4). */
            if (type_kind(c, u) == TY_PARAM)
                ok = param_provides_pred(k, u, n->op == UOP_NEG ? PI_FLOAT : PI_INTEGER);
            if (!ok) {
                kerr(k, e, "invalid-operand-type", "unary `%s` is not defined for `%s`", o, tname(k, t));
                return bad(k, e);
            }
        } else if (n->op == UOP_BITNOT && var_class(k, t) == VC_FLOAT) {
            kerr(k, e, "invalid-operand-type", "`~` is not defined for floating-point values");
            return bad(k, e);
        }
        set_type(k, e, t);
        if (is_untyped(k, n->a)) {
            Exact v = k->t->exact[n->a];
            consume(k, n->a);
            if (n->op == UOP_NEG) {
                mark_untyped(k, e, exact_neg(v));
            } else {
                Exact one = exact_int(big_from_u128(c, false, 1)), r;
                exact_sub(c, exact_neg(v), one, &r);
                untyped_result(k, e, r);
            }
            return t;
        }
        if (k->t->flags[n->a] & NFL_BAD) {
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
            return t;
        }
        if (type_kind(c, t) == TY_VAR)
            defer(k, n->op == UOP_NEG ? DF_NEG_SIGNED : DF_INTEGER, e, n->a);
        if (is_const(k, n->a))
            mark_const(k, e);
        return t;
    }
    default: {
        /* Prefix `*` gives the target of a reference (7.3) or of a raw
         * pointer (5.2, 13). */
        NodeId saved = k->lexical_use;
        k->lexical_use = n->a;
        TypeId t = find_type(k, check_expr(k, n->a, TY_NONE));
        k->lexical_use = saved;
        if (t == TY_ERROR)
            return bad(k, e);
        if (type_kind(c, t) == TY_BORROW || type_kind(c, t) == TY_SHARED) {
            ast_mark_deref_paren(k->ast, e);
            TypeId r = deref_reference(k, e, t);
            if (type_kind(c, t) == TY_SHARED && k->in_mut_arg && type_kind(c, find_type(k, r)) == TY_DYN)
                /* `mut *s` of a `shared dyn I`: a `dyn mut I` of a place
                 * that is never mutable, which the argument reports (8.6). */
                r = set_type(k, e, type_dyn(c, type_elem(c, find_type(k, r)), true));
            return r;
        }
        if (box_target(c, t)) {
            /* `*b`: the boxed value, a place mutable when b is (3.4). Of
             * a `Box[dyn I]`, a `dyn mut I` when b is mutable, or as a
             * `mut` argument, whose place is checked then. */
            TypeId bt = box_target(c, t);
            if (type_kind(c, bt) == TY_DYN
                && (k->in_mut_arg || place_status(k, n->a, NULL) == PS_MUTABLE))
                bt = type_dyn(c, type_elem(c, bt), true);
            return set_type(k, e, bt);
        }
        if (type_kind(c, t) == TY_PTR) {
            if (type_elem(c, t) == TY_CVOID) {
                kerr(k, e, "invalid-operand-type", "a `%s` cannot be dereferenced: `c_void` has no values",
                     tname(k, t));
                return bad(k, e);
            }
            if (k->unsafe_depth == 0)
                kerr(k, e, "unsafe-required", "dereferencing a raw pointer requires `unsafe`");
            return set_type(k, e, type_elem(c, t));
        }
        kerr(k, e, "invalid-operand-type", "unary `*` gives the value of a `Box`, the object of a `shared` "
             "handle or the target of a raw pointer, not of `%s`", tname(k, t));
        return bad(k, e);
    }
    }
}

/* ---- Conversions (5.6) -------------------------------------------------------------- */

static bool cast_valid(Checker *k, TypeId from, TypeId to)
{
    Compiler *c = k->c;
    if (from == to)
        return true;
    if (type_kind(c, from) == TY_SLICE && type_kind(c, to) == TY_SLICE
        && (!(type_get(c, to)->flags & TYF_MUT) || (type_get(c, from)->flags & TYF_MUT))
        && unify(k, type_elem(c, from), type_elem(c, to)))
        return true;
    if (type_kind(c, from) == TY_DISTINCT && decl_get(c, type_decl(c, from))->base == to)
        return true;
    if (type_kind(c, to) == TY_DISTINCT && decl_get(c, type_decl(c, to))->base == from)
        return true;
    if (type_is_transparent_refinement(c, from))
        return cast_valid(k, type_refinement_base(c, from), to);
    if (type_is_transparent_refinement(c, to))
        return cast_valid(k, from, type_refinement_base(c, to));
    /* T converts to `distinct T` also while T is still being inferred,
     * as `List.from(a) as L` or `List.new() as L` is (5.6). */
    if (type_kind(c, to) == TY_DISTINCT && type_mentions_var(c, from)
        && unify(k, from, decl_get(c, type_decl(c, to))->base))
        return true;
    if (type_kind(c, from) == TY_DISTINCT || type_kind(c, to) == TY_DISTINCT)
        return false;
    bool fi = type_is_integer(from) || type_c_enum_int(c, from), ff = type_is_float(from);
    bool ti = type_is_integer(to), tf = type_is_float(to);
    /* In a generic body, a type parameter constrained by `Integer` or
     * `Float` converts as such a number does; each instance converts its
     * own types (5.6, 8.5). */
    TypeId pint = type_iface(c, 0, PI_INTEGER, NULL, 0), pflt = type_iface(c, 0, PI_FLOAT, NULL, 0);
    if (type_kind(c, from) == TY_PARAM
        && (satisfies(c, vis_file(k), from, pint) || satisfies(c, vis_file(k), from, pflt)))
        ff = true;
    if (type_kind(c, to) == TY_PARAM
        && (satisfies(c, vis_file(k), to, pint) || satisfies(c, vis_file(k), to, pflt)))
        tf = true;
    if (type_c_enum_int(c, to))
        return type_is_integer(from) || from == TY_CHAR || from == TY_BOOL ? type_is_integer(from) : false;
    /* A C-style enum converts to integers only (5.6). */
    if (type_c_enum_int(c, from))
        return ti;
    if (fi || ff)
        return ti || tf || (to == TY_CHAR && type_is_integer(from)) ;
    if (from == TY_BOOL)
        return ti;
    if (from == TY_CHAR)
        return ti;
    return false;
}

static TypeId check_cast(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId to = resolve_local_type(k, n->b);
    TypeId from = check_expr(k, n->a, TY_NONE);
    if (to == TY_ERROR || find_type(k, from) == TY_ERROR)
        return bad(k, e);
    set_type(k, e, to);
    from = find_type(k, from);
    if (type_kind(c, from) == TY_VAR && (k->t->flags[n->a] & NFL_UNTYPED)) {
        /* 5.6: an untyped constant operand gets no type, not even its
         * default one; its exact value is converted now, so `16777217 as
         * f32` rounds and `300 as u8` is constant-overflow. A distinct
         * target converts through its underlying type. */
        consume(k, n->a);
        TypeId u = type_underlying(c, to);
        bool is_float = k->t->exact[n->a].is_float;
        bool ok = type_is_float(u) || type_is_integer(u)
                  || (!is_float && (u == TY_CHAR || type_c_enum_int(c, u)));
        if (!ok) {
            kerr(k, e, "invalid-conversion", "an %s constant cannot be converted to `%s`",
                 is_float ? "untyped float" : "untyped integer", type_name(c, to));
            return bad(k, e);
        }
        ConstValue v;
        if (!eval_untyped_cast(k, e, k->t->exact[n->a], to, &v)) {
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
            return to;
        }
        {
            IntegerInterval iv = type_refinement(c, to);
            if (iv.base != TY_NONE && !ii_contains_exact(iv, k->t->exact[n->a])) {
                if (!k->fn) {
                    kerr(k, e, "constant-does-not-fit", "constant does not satisfy refinement of `%s`", type_name(c, to));
                    k->t->flags[e] |= NFL_CONST | NFL_BAD;
                    return to;
                }
                /* Inside a function body: do not fold an invalid refinement cast;
                 * lower it with a runtime guard so it panics with invalid-argument. */
                set_type(k, n->a, type_underlying(c, to));
                k->t->konst[n->a] = v;
                k->t->flags[n->a] |= NFL_DONE;
                k->t->res[e] = (Res){ RES_DECL, type_decl(c, to), 0 };
                return to;
            }
        }
        const_done(k, e, v);
        return to;
    }
    if (type_kind(c, from) == TY_VAR) {
        /* A non-constant operand without a type: a later use may still
         * give it one. */
        defer(k, DF_CAST, e, n->a);
    } else if ((simd_generic(k, from) || simd_generic(k, to))
               && (type_kind(c, type_elem(c, find_type(k, from))) == TY_VAR
                   || type_kind(c, type_elem(c, find_type(k, to))) == TY_VAR)) {
        not_implemented(c, k->ast, e, "a conversion of a vector whose lane type is not inferred yet");
        return bad(k, e);
    } else if (is_simd(k, from) || is_simd(k, to) ? !simd_cast_valid(k, from, to, cast_valid)
                                                  : !cast_valid(k, from, to)) {
        kerr(k, e, "invalid-conversion", "`%s` cannot be converted to `%s`", tname(k, from),
             type_name(c, to));
        return bad(k, e);
    }
    if (k->t->flags[n->a] & NFL_BAD)
        k->t->flags[e] |= NFL_CONST | NFL_BAD;
    else if (is_const(k, n->a))
        mark_const(k, e);
    {
        DeclId rd = refinement_type_decl(c, k->file, n->b);
        if (!rd && type_kind(c, to) == TY_DISTINCT && decl_get(c, type_decl(c, to))->is_refinement)
            rd = type_decl(c, to);
        if (rd)
            k->t->res[e] = (Res){ RES_DECL, rd, 0 };
    }
    return to;
}

/* The `eq` (op `==`) or `cmp` (an ordering) methods through which lowering
 * compares the elements of an array, tuple or optional of type t (its
 * compare): a generic type's method is instantiated (8.2). */
static void need_compare_in(Checker *k, NodeId at, BinaryOp op, TypeId t, int depth, U32Map *seen);

static void need_compare(Checker *k, NodeId at, BinaryOp op, TypeId t, int depth)
{
    U32Map seen = { 0 };
    need_compare_in(k, at, op, t, depth, &seen);
}

/* seen: the element types already visited in this query, each once. */
static void need_compare_in(Checker *k, NodeId at, BinaryOp op, TypeId t, int depth, U32Map *seen)
{
    Compiler *c = k->c;
    /* An open type's are the instances' own (8.4). */
    bool open = type_is_open(c, t);
    if (depth > 64 || (open && !(k->generic && !k->subst)))
        return;
    if (depth > 0 && t && !u32map_put(&c->arena, seen, t, 1))
        return;
    switch (type_kind(c, t)) {
    case TY_ARRAY: case TY_OPTIONAL: case TY_SHARED:
        /* (A reference compares what it refers to, 5.4.) */
        need_compare_in(k, at, op, type_elem(c, t), depth + 1, seen);
        return;
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            need_compare_in(k, at, op, type_list(c, t)[i], depth + 1, seen);
        return;
    case TY_STRUCT: case TY_UNION: case TY_ENUM: case TY_DISTINCT: {
        if (!depth || supports(k, op, t, 0))
            return;                     /* the operator, or method_comparison */
        if (comparison_owner(k, op, t) != t) {
            need_compare_in(k, at, op, comparison_owner(k, op, t), depth, seen);
            return;
        }
        DeclId md = user_comparison(k, op, t);
        if (!md)
            return;
        if (decl_get(c, md)->ntparams != decl_get(c, md)->nprefix) {
            not_implemented(c, k->ast, at, "this comparison through a generic method");
            return;
        }
        bool eq = op == BOP_EQ || op == BOP_NE;
        const Decl *tp = decl_get(c, type_decl(c, t));
        (void)tp;
        if (!open)
            need_method(k, at, t, intern(&c->names, eq ? "eq" : "cmp", eq ? 2 : 3));
        return;
    }
    default:
        return;
    }
}

/* The `clone` methods through which lowering clones the members of an
 * array, tuple or optional of type t (its clone_value). */
void need_clone(Checker *k, NodeId at, TypeId t, int depth, U32Map *seen)
{
    Compiler *c = k->c;
    /* An open type's are the instances' own (8.4). */
    if (depth > 64 || type_is_open(c, t) || (type_class(c, t) != TC_OWNED && !type_clone_declared(c, t)))
        return;
    if (depth > 0 && !u32map_put(&c->arena, seen, t, 1))
        return;
    switch (type_kind(c, t)) {
    case TY_ARRAY: case TY_OPTIONAL:
        need_clone(k, at, type_elem(c, t), depth + 1, seen);
        return;
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            need_clone(k, at, type_list(c, t)[i], depth + 1, seen);
        return;
    case TY_STRUCT: case TY_UNION: case TY_ENUM: case TY_DISTINCT:
        /* A distinct type has only the `clone` declared for it (3.3). */
        if (depth) {
            /* (A plain type whose arguments do not satisfy its declared
             * `clone`'s constraints is copied.) */
            TypeId sig;
            Sym clone = intern(&c->names, "clone", 5);
            if (type_class(c, t) != TC_PLAIN || find_method(c, vis_file(k), t, clone, &sig))
                need_method(k, at, t, clone);
        }
        return;
    default:
        return;
    }
}

static void kerr_end(Checker *k, NodeId node, const char *slug, const char *fmt, ...) BHOPC_PRINTF(4, 5);

/* The conformance a conversion to `dyn I` (want) needs, checked once the
 * value's type t, open at the conversion, is fixed (3.10 rule 4): what
 * coerce_to_dyn checks at once for a type without variables. A type that
 * does not conform is type-mismatch at the conversion, node. */
static bool dyn_conforms_late(Checker *k, NodeId node, TypeId t, TypeId want)
{
    Compiler *c = k->c;
    if (t == TY_ERROR || type_has_var(k, t))
        return false;                   /* reported as cannot-infer-type */
    TypeId iface = type_elem(c, want);
    TypeKind tk = type_kind(c, t);
    if (tk == TY_DYN)
        return true;                    /* decided at the conversion */
    if (tk == TY_FORMATTER || (type_class(c, t) == TC_SECOND_CLASS && !second_class_to_dyn(c, t))
        || !satisfies(c, vis_file(k), t, iface)) {
        kerr(k, node, "type-mismatch", "`%s` does not conform to `%s`, so it cannot be a `%s` (3.10)",
             tname(k, t), tname(k, iface), tname(k, want));
        return false;
    }
    return true;
}

void index_assigned(Checker *k, NodeId e)
{
    for (int guard = 0; guard < 1000 && e; guard++) {
        const Node *n = ast_node(k->ast, e);
        if (n->kind == N_INDEX) {
            uint32_t use = 0;
            u32map_get(&k->index_use, e, &use);
            u32map_put(&k->c->arena, &k->index_use, e, use | 2);
        } else if (n->kind != N_PAREN && n->kind != N_MEMBER && n->kind != N_TUPLE_INDEX) {
            return;
        }
        /* Through a reference, the place that holds it is only read. */
        if (n->kind != N_PAREN && is_auto_deref(k, n->a))
            return;
        e = n->a;
    }
}

void run_deferred(Checker *k, const Deferred *d)
{
    Compiler *c = k->c;
    if (d->kind == DF_SPAWN) {
        run_spawn_deferred(k, d);
        return;
    }
    if (d->kind == DF_SHARE_SEND || d->kind == DF_CAPTURE_SEND) {
        TypeId payload = zonk(k, (TypeId)d->operand, 0);
        if (payload == TY_ERROR || type_mentions_var(c, payload))
            return;
        if (type_po_bad(c, payload, false)) {
            po_report(c, k->ast, d->node, payload, "stored as shared data");
            return;
        }
        if (!type_sendable(c, payload))
            kerr(k, d->node, d->kind == DF_SHARE_SEND ? "shared-value-not-sendable" : "capture-not-sendable",
                 "shared data must be `Send`; `%s` may contain controller authority", tname(k, payload));
        return;
    }
    if (d->kind == DF_TO_ERROR || d->kind == DF_TO_ERROR_END) {
        TypeId from = zonk(k, (TypeId)d->operand, 0);
        if (from == TY_ERROR || type_has_var(k, from))
            return;                     /* reported as cannot-infer-type */
        if (error_converts(c, from))
            need_format(k, d->node, from, 0);
        else
            (d->kind == DF_TO_ERROR_END ? kerr_end : kerr)(k, d->node, "error-type-mismatch", "`%s` does not convert to `Error`: "
                                          "it must be sendable and conform to `Format`", tname(k, from));
        return;
    }
    TypeId t = find_type(k, k->t->type[d->operand]);
    if (t == TY_ERROR)
        return;
    if (d->kind == DF_KPRINT && type_kind(c, t) == TY_BORROW)
        t = find_type(k, type_elem(c, t));     /* printed as its target (7.3) */
    TypeId u = type_op_underlying(c, t);
    switch (d->kind) {
    case DF_NEG_SIGNED:
        if (type_kind(c, u) == TY_PARAM ? !param_provides_pred(k, u, PI_FLOAT)
                                        : !type_is_signed(u) && !type_is_float(u))
            kerr(k, d->node, "invalid-operand-type", "unary `-` is not defined for `%s`", tname(k, t));
        break;
    case DF_INTEGER:
        if (type_kind(c, u) == TY_PARAM ? !param_provides_pred(k, u, PI_INTEGER) : !type_is_integer(u))
            kerr(k, d->node, "invalid-operand-type", "this operator needs integers, found `%s`",
                 tname(k, t));
        break;
    case DF_CAST:
        if (!cast_valid(k, t, find_type(k, k->t->type[d->node])))
            kerr(k, d->node, "invalid-conversion", "`%s` cannot be converted to `%s`", tname(k, t),
                 tname(k, k->t->type[d->node]));
        break;
    case DF_KPRINT: {
        /* A plain type that conforms to `Format` (12.7). */
        if (kprint_simple(k, t, 0))
            break;
        TypeKind tk = type_kind(c, t);
        bool ok;
        if (tk == TY_PARAM)
            ok = param_provides_pred(k, t, PI_FORMAT) && param_provides_pred(k, t, PI_PLAIN);
        else
            ok = tk != TY_DYN && satisfies(c, vis_file(k), t, type_iface(c, 0, PI_PLAIN, NULL, 0))
                 && satisfies(c, vis_file(k), t, type_iface(c, 0, PI_FORMAT, NULL, 0));
        /* The `format` methods it calls, instantiated for a closed type;
         * for an open one they add no edge (8.4). */
        if (ok && tk != TY_PARAM && type_is_open(c, t))
            ;
        else if (ok && tk != TY_PARAM)
            need_format(k, d->operand, t, 0);
        else if (!ok)
            kerr(k, d->operand, "kprint-argument-not-format", "`%s` is not a plain type that conforms to `Format`",
                 tname(k, t));
        break;
    }
    case DF_DYN_METHODS: {
        /* The `dyn I` the value converts to, also inside the optional or
         * error union it is then wrapped in (3.10). */
        TypeId w = find_type(k, k->t->coerce[d->node]), z = zonk(k, t, 0);
        for (int i = 0; i < 4 && type_kind(c, w) != TY_DYN; i++) {
            if (box_target(c, w)) {
                /* `Box[T]` to `Box[dyn I]`: T's table. */
                w = box_target(c, w);
                if (box_target(c, z))
                    z = box_target(c, z);
                break;
            }
            w = find_type(k, type_elem(c, w));
        }
        if (type_kind(c, w) == TY_DYN && dyn_conforms_late(k, d->node, z, w))
            need_dyn_methods(k, d->node, z, type_elem(c, w));
        break;
    }
    case DF_INDEX_AT: {
        TypeId z = zonk(k, t, 0);
        for (int i = 0; i < 8 && (type_kind(c, z) == TY_BORROW || type_kind(c, z) == TY_SHARED); i++)
            z = type_elem(c, z);
        /* The type that declares them (seq_caps), as lowering calls them. */
        SeqCaps sc;
        seq_caps(c, vis_file(k), z, &sc);
        if (sc.index != SQ_AT)
            break;
        /* In generic code, the instances' own (8.4). */
        if (type_is_open(c, sc.as))
            break;
        /* The instances lowering may call: `at_mut` only where something
         * asked for the place to be mutable, so a read of a larger
         * instance in `at_mut` itself instantiates no `at_mut` (8.4). */
        uint32_t use = 0;
        u32map_get(&k->index_use, d->node, &use);
        need_method(k, d->node, sc.as, intern(&c->names, "at", 2));
        if (use)
            need_method(k, d->node, sc.as, intern(&c->names, "at_mut", 6));
        break;
    }
    case DF_CLONE: {
        U32Map seen = { 0 };
        need_clone(k, d->node, zonk(k, t, 0), 0, &seen);
        break;
    }
    case DF_COMPARE: case DF_COMPARE_ORD:
        need_compare(k, d->node, d->kind == DF_COMPARE ? BOP_EQ : BOP_LT, zonk(k, t, 0), 0);
        if (k->t->coerce[d->operand])
            need_compare(k, d->node, d->kind == DF_COMPARE ? BOP_EQ : BOP_LT,
                         zonk(k, k->t->coerce[d->operand], 0), 0);
        break;
    case DF_ZERO_VALUE: {
        /* `[N]{}` whose element type was inferred later (5.8). */
        TypeId at = zonk(k, k->t->type[d->node], 0);
        if (at == TY_ERROR || type_has_var(k, at) || type_kind(c, at) != TY_ARRAY)
            break;
        TypeId et = type_elem(c, at);
        if (!has_zero_value(c, et, 0))
            kerr(k, d->node, "no-zero-value", "`[%llu]{}` needs the zero value of `%s`, which has none (5.8)",
                 (unsigned long long)type_get(c, at)->n, tname(k, et));
        break;
    }
    case DF_PATTERN: case DF_TO_ERROR: case DF_TO_ERROR_END:
        break;
    }
}

/* ---- Members, indexing ---------------------------------------------------------------- */

static TypeId field_access(Checker *k, NodeId e, TypeId bt)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (type_kind(c, find_type(k, bt)) == TY_PTR) {
        /* `p.f` through a raw pointer (13.1): the pointer is
         * dereferenced, as a reference is (7.3). */
        TypeId pt = find_type(k, bt);
        if (type_elem(c, pt) == TY_CVOID) {
            kerr(k, e, "invalid-operand-type", "a `%s` has no fields: `c_void` has no values", tname(k, pt));
            return bad(k, e);
        }
        if (k->unsafe_depth == 0)
            kerr(k, e, "unsafe-required", "reaching a field through a raw pointer requires `unsafe`");
        if (!k->t->coerce[n->a]) {
            k->t->coerce[n->a] = type_elem(c, pt);
            k->t->flags[n->a] |= NFL_DEREF;
        }
        bt = type_elem(c, pt);
    }
    bt = find_type(k, auto_deref(k, n->a, bt));
    /* Which field a name finds is decided on the type as known here
     * (8.2 rule 3): an open one is cannot-infer-type. */
    if (bt == TY_ERROR || !type_decidable(k, n->a, bt))
        return bad(k, e);
    /* A distinct type's lanes and parts are reached through `as` (3.3). */
    TypeId rec_refine_ty = 0;
    if (type_kind(c, bt) == TY_DISTINCT && type_record_rules(c, bt).len > 0) {
        rec_refine_ty = bt;
        bt = type_underlying(c, bt);
    }
    TypeKind bk = type_kind(c, bt);
    if (bk == TY_VECTOR || bk == TY_COMPLEX)
        return simd_member(k, e, bt);
    uint32_t first, count, ofile;
    ModuleId mod;
    if (type_kind(c, bt) == TY_STRUCT || type_kind(c, bt) == TY_UNION) {
        Decl *dp = decl_get(c, type_decl(c, bt));
        if (type_kind(c, bt) == TY_UNION && !(k->t->flags[e] & NFL_PLAIN_WRITE) && k->unsafe_depth == 0)
            kerr(k, e, "unsafe-required", "reading a field of the union `%s` requires `unsafe`",
                 tname(k, bt));
        first = dp->first;
        count = dp->count;
        mod = dp->module;
        ofile = dp->file;
    } else if (type_kind(c, bt) == TY_PAYLOAD) {
        const Type *pt = type_get(c, bt);
        Variant *v = decl_variant(c, pt->a, (uint32_t)pt->n);
        first = v->first_field;
        count = v->field_count;
        mod = decl_get(c, pt->a)->module;
        ofile = decl_get(c, pt->a)->file;
    } else if (type_kind(c, bt) == TY_PARAM) {
        /* Interfaces have no fields (8.1, 8.4). */
        kerr(k, e, "unknown-member", "`%s` has no field `%s`: a type parameter has only the methods of its "
             "constraints", tname(k, bt), sym(k, n->b));
        return bad(k, e);
    } else {
        kerr(k, e, "unknown-member", "`%s` has no field `%s`", tname(k, bt), sym(k, n->b));
        return bad(k, e);
    }
    uint32_t i = program_field_find(c, first, count, n->b);
    if (i < count) {
        Field *f = &c->prog->fields.items[first + i];
        if (type_kind(c, f->type) == TY_BORROW && k->lexical_use != e && !k->in_scoped_init
            && !(k->t->flags[e] & NFL_PLAIN_WRITE)) {
            kerr(k, e, "lexical-reference-use", "a reference field can only be dereferenced");
            return bad(k, e);
        }
        if (!f->pub && !file_in_module(c, k->file, mod)) {
            kerr(k, e, "private-field", "the field `%s` is private", sym(k, n->b));
            return bad(k, e);
        }
        if (rec_refine_ty && ((k->t->flags[e] & NFL_WRITE) || k->in_mut_arg)
            && type_record_rule_uses_field(c, rec_refine_ty, n->b)) {
            kerr(k, e, "invalid-refinement",
                 "cannot directly mutate constrained field `%s` of refined record `%s`; use `edit`",
                 sym(k, n->b), tname(k, rec_refine_ty));
        }
        k->t->res[e] = (Res){ RES_FIELD, i, 0 };
        note_member_use(c, k->ast, e, f->deprecated, ofile, f->item, f->name);
        TypeId ft = f->type;
        set_type(k, e, ft);
        if (is_const(k, n->a) && !(k->t->flags[n->a] & NFL_BAD) && type_kind(c, bt) != TY_UNION)
            mark_const(k, e);
        return ft;
    }
    {
        /* A method named through a value without a call. */
        const char *slug = method_value_slug(k, bt, n->b);
        if (slug) {
            kerr(k, e, slug, strcmp(slug, "must-be-called") == 0
                     ? "`%s` of `Atomic[T]` is only called, since which operations exist depends on `T`"
                     : "`%s` is an operation function, called only as the whole head of a `select` arm (11.5)",
                 sym(k, n->b));
            return bad(k, e);
        }
    }
    kerr(k, e, "unknown-member", "`%s` has no field `%s`", tname(k, bt), sym(k, n->b));
    return bad(k, e);
}

static TypeId try_unwrap(Checker *k, NodeId e, TypeId t, TypeId expected, bool keep, bool force);

static TypeId check_member(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    (void)expected;
    Path p = resolve_path(k, e);
    switch (p.kind) {
    case P_ERROR:
        return bad(k, e);
    case P_VARIANT:
        return variant_value(k, e, p.type, p.id);
    case P_INT_LIMIT: {
        /* A constant of its type; through a type parameter in the generic
         * declaration, one whose value is not known (as P_CONST_PARAM). */
        set_type(k, e, p.type);
        if (type_kind(c, p.type) == TY_PARAM) {
            k->t->flags[e] |= NFL_CONST | NFL_BAD | NFL_TYPED;
            return p.type;
        }
        uint32_t bits = type_bits(p.type);
        bool sg = type_is_signed(p.type);
        unsigned __int128 one = 1;
        if (p.id)
            const_done(k, e, cv_int(false, sg ? (one << (bits - 1)) - 1 : bits == 128 ? ~(unsigned __int128)0
                                                                                    : (one << bits) - 1));
        else
            const_done(k, e, cv_int(sg, sg ? one << (bits - 1) : 0));
        return p.type;
    }
    case P_DECL: {
        Decl *d = decl_get(c, p.id);
        k->t->res[e] = (Res){ RES_DECL, p.id, 0 };
        if (d->kind == DK_CONST || d->kind == DK_LET || d->kind == DK_VAR || d->kind == DK_ONCE_LET
            || d->kind == DK_TASK_LOCAL) {
            check_var_access(k, e, p.id);
            return decl_value(k, p.id, e);
        }
        if (d->kind == DK_FN)
            return fn_value(k, e, p.id, p.type);
        not_implemented(c, k->ast, e, "this kind of declaration as a value");
        return bad(k, e);
    }
    case P_TYPE: case P_MODULE: case P_BUILTIN: case P_BUILTIN_NS:
        kerr(k, e, "type-mismatch", "this is not a value");
        return bad(k, e);
    case P_PARAM_FN:
        return param_fn_value(k, e, p, 0);
    case P_PRED_METHOD:
        not_implemented(c, k->ast, e, "this function as a value");
        return bad(k, e);
    default:
        break;
    }
    /* A value: the left spine of MEMBER nodes is walked iteratively. */
    Vec(NodeId) spine = { 0 };
    vec_push(&c->arena, &spine, e);
    NodeId x = n->a;
    while (ast_node(k->ast, x)->kind == N_MEMBER && resolve_path(k, x).kind == P_VALUE) {
        vec_push(&c->arena, &spine, x);
        x = ast_node(k->ast, x)->a;
    }
    NodeId saved_receiver = k->lexical_receiver;
    Path base = resolve_path(k, x);
    if (ast_node(k->ast, x)->kind == N_SELF_VALUE && k->self_local)
        base = (Path){ .kind = P_LOCAL, .id = k->self_local - 1 };
    if (base.kind == P_LOCAL && k->body->locals.items[base.id].is_param
        && type_is_lexical_struct(c, k->body->locals.items[base.id].type))
        k->lexical_receiver = x;
    Sym saved_field = k->lexical_field;
    if (base.kind == P_LOCAL)
        k->lexical_field = ast_node(k->ast, spine.items[spine.len - 1])->b;
    TypeId t = check_expr(k, x, TY_NONE);
    k->lexical_field = saved_field;
    k->lexical_receiver = saved_receiver;
    while (spine.len) {
        NodeId m = spine.items[--spine.len];
        t = field_access(k, m, t);
        if (spine.len) {
            /* The inner fields of the spine, as check_expr_body does for e. */
            note_value_use(k, ast_node(k->ast, m)->a, MU_BORROW);
            if (k->t->res[m].kind == RES_FIELD)
                move_note_part(k, m, ast_node(k->ast, m)->a);
        }
        /* A receiver inside `try` is unwrapped (9.3); e itself is, by
         * check_expr. */
        if (spine.len && k->try_depth && t != TY_ERROR)
            t = try_unwrap(k, m, t, TY_NONE, false, false);
    }
    return t;
}

static TypeId check_tuple_index(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId bt = find_type(k, auto_deref(k, n->a, check_expr(k, n->a, TY_NONE)));
    if (bt == TY_ERROR)
        return bad(k, e);
    if (type_kind(c, bt) != TY_TUPLE) {
        kerr(k, e, "type-mismatch", "`%s` is not a tuple", tname(k, bt));
        return bad(k, e);
    }
    unsigned __int128 i;
    const char *s = sym(k, n->b);
    if (!parse_int_literal(s, strlen(s), false, &i) || i >= type_list_len(c, bt)) {
        kerr(k, e, "tuple-index-out-of-range", "the tuple has %u elements", type_list_len(c, bt));
        return bad(k, e);
    }
    TypeId t = type_list(c, bt)[(uint32_t)i];
    k->t->res[e] = (Res){ RES_TUPLE_FIELD, (uint32_t)i, 0 };
    set_type(k, e, t);
    if (is_const(k, n->a) && !(k->t->flags[n->a] & NFL_BAD))
        mark_const(k, e);
    return t;
}

/* An index or a slice bound: i64 (5.7). */
void check_index_expr(Checker *k, NodeId i)
{
    TypeId t = find_type(k, check_expr(k, i, TY_I64));
    if (t == TY_ERROR || t == TY_NEVER)
        return;
    if (type_is_transparent_refinement(k->c, t) && type_refinement_base(k->c, t) == TY_I64) {
        record_coerce(k, i, t, TY_I64);
        return;
    }
    if (!unify(k, t, TY_I64)) {
        if (var_class(k, t) == VC_FLOAT)
            kerr(k, i, "float-constant-to-integer", "an index must be `i64`");
        else
            kerr(k, i, "index-not-i64", "an index must be `i64`, found `%s`", tname(k, t));
    }
}

static TypeId check_index(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    {
        TypeId f = explicit_fn_value(k, e);
        if (f)
            return f;
    }
    TypeId bt = find_type(k, auto_deref(k, n->a, check_expr(k, n->a, TY_NONE)));
    uint32_t na = ast_list_len(k->ast, n->b);
    if (type_kind(c, bt) == TY_VIEW)
        return check_view_index(k, e, bt);
    if (na != 1) {
        for (uint32_t i = 0; i < na; i++) {
            const Node *an = ast_node(k->ast, ast_list(k->ast, n->b)[i]);
            if (an->kind == N_RANGE) {
                if (an->a)
                    check_index_expr(k, an->a);
                if (an->b)
                    check_index_expr(k, an->b);
            } else {
                check_index_expr(k, ast_list(k->ast, n->b)[i]);
            }
        }
        if (bt != TY_ERROR)
            kerr(k, e, "index-arity", "only an N-dimensional view takes more than one index");
        return bad(k, e);
    }
    NodeId arg = ast_list(k->ast, n->b)[0];
    const Node *an = ast_node(k->ast, arg);
    bool slice = an->kind == N_RANGE;
    if (slice) {
        if (an->a)
            check_index_expr(k, an->a);
        if (an->b)
            check_index_expr(k, an->b);
    } else {
        check_index_expr(k, arg);
    }
    if (bt == TY_ERROR)
        return bad(k, e);
    if (type_kind(c, bt) != TY_DISTINCT && is_simd_type(c, bt) && type_kind(c, bt) != TY_COMPLEX) {
        /* `v[i]`, a lane, and `m[c]`, a column (3.3). A distinct type's
         * lanes are reached through `as` (3.3). */
        if (slice) {
            kerr(k, e, "invalid-operand-type", "`%s` cannot be sliced", tname(k, bt));
            return bad(k, e);
        }
        set_type(k, e, simd_index_type(k, bt));
        /* A lane or column of a constant, with a constant index, is a
         * constant (5.9). */
        if (is_const(k, n->a) && !(k->t->flags[n->a] & NFL_BAD) && is_const(k, arg)
            && !(k->t->flags[arg] & NFL_BAD))
            mark_const(k, e);
        return k->t->type[e];
    }
    /* One answer for every kind of base (seq_caps): a built-in
     * sequence, a type with `at` (Index[T]), a type parameter under
     * Index[T], or a distinct type over any of these (3.3). */
    SeqCaps sc;
    seq_caps(c, vis_file(k), bt, &sc);
    if (slice) {
        /* A distinct type over an array or a slice slices as the type
         * it is over, to a slice of its elements (3.3). */
        if (!sc.slices) {
            kerr(k, e, "invalid-operand-type", "`%s` cannot be sliced", tname(k, bt));
            return bad(k, e);
        }
        return set_type(k, e, sc.index == SQ_STR ? TY_STR : type_slice(c, sc.elem, false));
    }
    TypeId elem = sc.elem;
    switch (sc.index) {
    case SQ_NONE: case SQ_AT: case SQ_PARAM:
        /* Only the built-in sequences are indexed (5.7): a declared type
         * gives its elements through its own methods. */
        kerr(k, e, "invalid-operand-type", "`%s` cannot be indexed: only arrays, slices, `List`s, views, "
             "vectors and `str` are (5.7)", tname(k, bt));
        return bad(k, e);
    case SQ_ARRAY: case SQ_LIST: case SQ_BUILDER:
        break;
    default:
        break;
    }
    return set_type(k, e, elem);
}

/* ---- Calls ------------------------------------------------------------------------------- */

/* coerce_to for the argument e of a `mut` parameter: a reference is lent
 * as its target, as at a borrowed one (7.3). */
bool mut_arg_coerce(Checker *k, NodeId e, TypeId got, TypeId want)
{
    bool ba = k->borrowed_arg, ma = k->move_arg;
    k->borrowed_arg = true;
    k->move_arg = false;
    bool ok = coerce_to(k, e, got, want);
    k->borrowed_arg = ba;
    k->move_arg = ma;
    return ok;
}

static void check_arg0(Checker *k, NodeId a, TypeId pt, ParamMode mode, bool strict, TypeId declared);

/* Checks argument `a` for a parameter of type pt and mode mode; `declared`
 * is the parameter's type as its declaration writes it, before type
 * arguments are substituted, or 0 when pt is that type. */
void check_arg(Checker *k, NodeId a, TypeId pt, ParamMode mode, bool strict, TypeId declared)
{
    bool was = k->in_mut_arg;
    k->in_mut_arg = ast_node(k->ast, a)->kind == N_MUT_ARG;
    check_arg0(k, a, pt, mode, strict, declared);
    k->in_mut_arg = was;
}

/* Whether e is written as a view expression (3.6): a slice, block or
 * line `a[...]` with a range, or `reshape`, `reshape_col_major`, `strided`
 * or `transpose` called on something, in parentheses or not. */
static bool mut_view_syntax(Checker *k, NodeId e)
{
    while (ast_node(k->ast, e)->kind == N_PAREN)
        e = ast_node(k->ast, e)->a;
    const Node *n = ast_node(k->ast, e);
    if (n->kind == N_INDEX) {
        for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++)
            if (ast_node(k->ast, ast_list(k->ast, n->b)[i])->kind == N_RANGE)
                return true;
        return false;
    }
    if (n->kind != N_CALL || ast_node(k->ast, n->a)->kind != N_MEMBER)
        return false;
    const char *m = sym_text(&k->c->names, ast_node(k->ast, n->a)->b);
    return !strcmp(m, "reshape") || !strcmp(m, "reshape_col_major") || !strcmp(m, "strided")
           || !strcmp(m, "transpose");
}

static void check_arg0(Checker *k, NodeId a, TypeId pt, ParamMode mode, bool strict, TypeId declared)
{
    Compiler *c = k->c;
    const Node *an = ast_node(k->ast, a);
    if (mode != PM_MOVE)
        note_value_use(k, an->kind == N_MUT_ARG ? an->a : a, MU_BORROW);
    bool want_out = mode == PM_OUT;
    bool is_out_arg = an->kind == N_MUT_ARG && (an->flags & NF_OUT) != 0;
    if (want_out || is_out_arg) {
        NodeId inner = an->kind == N_MUT_ARG ? an->a : a;
        if (want_out && !is_out_arg) {
            kerr(k, a, "missing-out-marker", "an `out` parameter needs `out` at the call site");
            check_expect(k, inner, pt);
            set_type(k, a, pt);
            return;
        }
        if (!want_out && is_out_arg) {
            kerr(k, a, "unexpected-out-marker", "this parameter is not `out`");
            check_expect(k, inner, pt);
            set_type(k, a, pt);
            return;
        }
        if (k->contract)
            kerr(k, a, "contract-side-effect", "the expression of an `assert` has no side effects: no `out` arguments");
        TypeId g = find_type(k, check_expr(k, inner, pt));
        if (g != TY_ERROR && g != TY_NEVER && !unify(k, g, find_type(k, pt)))
            kerr(k, inner, "type-mismatch", "expected `%s`, found `%s`", tname(k, pt), tname(k, g));
        if (g != TY_ERROR && place_status(k, inner, NULL) != PS_MUTABLE)
            kerr(k, a, immutable_slug(k, inner, "mut-of-immutable"), "`out` argument requires a mutable place");
        set_type(k, a, pt);
        return;
    }
    bool want_mut = mode == PM_MUT || type_grants_mut(c, pt);
    /* A decorator forwards a parameter of a mutable-view type with the
     * marker its parameter takes (4.8). */
    bool forward = an->kind == N_NAME && (an->flags & NF_FORWARD) && want_mut;
    /* An argument without the `mut` its parameter needs is that error,
     * and is checked as it would be with the marker, with no check of
     * whether its place is mutable (diagnostics.md). */
    bool missing = want_mut && an->kind != N_MUT_ARG && !forward;
    if (missing)
        kerr(k, a, "missing-mut-marker", "a `mut` parameter needs `mut` at the call site");
    if (an->kind == N_MUT_ARG || forward || missing) {
        NodeId inner = an->kind == N_MUT_ARG ? an->a : a;
        if (!missing && chain_target(k, inner, a)) {
            set_type(k, a, pt);
            return;
        }
        if (!missing && k->contract)
            kerr(k, a, "contract-side-effect", "the expression of an `assert` has no side effects: no `mut` arguments");
        if (!want_mut) {
            check_expect(k, inner, pt);
            set_type(k, a, pt);
            kerr(k, a, "unexpected-mut-marker", "this parameter is not `mut`");
            return;
        }
        const Node *in = ast_node(k->ast, inner);
        TypeId t = TY_ERROR;
        if (mode == PM_MUT) {
            /* The callee writes to the caller's place, so it is never
             * converted into a temporary: the argument is a place of the
             * parameter's type, or a reference to one. A `d: mut dyn I`
             * also takes a value by rule 4, since `d` can be rebound only
             * to what it already holds (3.10, 7.5). */
            NodeId saved_receiver = k->lexical_receiver;
            if (an->kind == N_MUT_ARG && (in->kind == N_NAME || in->kind == N_SELF_VALUE))
                k->lexical_receiver = inner;
            TypeId g = find_type(k, check_expr(k, inner, pt)), pk = find_type(k, pt);
            k->lexical_receiver = saved_receiver;
            if (type_is_scoped_param(c, g)) {
                if (an->kind != N_MUT_ARG || !unify(k, g, pt))
                    kerr(k, inner, "lexical-reference-use", "a `scoped` type parameter can only be forwarded as its own type");
                return (void)set_type(k, a, pt);
            }
            TypeKind gk = type_kind(c, g);
            bool ref = gk == TY_BORROW || gk == TY_SHARED;
            /* A `&mut T` is passed as its target, and so matches as its
             * target does, also where the parameter's type is still being
             * inferred (7.3, 8.2 rule 2); a `shared T` or `&T` as itself. */
            bool mutref = gk == TY_BORROW && (type_get(c, g)->flags & TYF_MUT);
            /* An argument with no type is not checked for being a
             * mutable place (docs/diagnostics.md, Compile-time errors). */
            if (g == TY_ERROR)
                ;
            else if (g == TY_NEVER || (!mutref && unify(k, g, pk)))
                t = pt;
            /* A `&mut T` converts to `dyn mut I` as its target does
             * (3.10 rule 4, 8.6); coerce_to refuses a `&T` and a
             * `shared T`. */
            else if (((ref && unify(k, find_type(k, type_elem(c, g)), pk)) || type_kind(c, pk) == TY_DYN)
                     && mut_arg_coerce(k, inner, g, pt))
                t = pt;
            else
                report_mismatch(k, inner, g, pt, "type-mismatch");
        } else if (mut_view_syntax(k, inner)) {
            /* `mut e` of a view expression: mutable when its source is
             * (3.6), which is checked in place of e. */
            t = find_type(k, check_expr(k, inner, TY_NONE));
            NodeId src = t != TY_ERROR ? view_expr_source(k, inner) : 0;
            if (t != TY_ERROR && src && (type_kind(c, t) == TY_VIEW || type_kind(c, t) == TY_SLICE)) {
                t = type_kind(c, t) == TY_VIEW ? type_view(c, type_elem(c, t), (uint32_t)type_get(c, t)->n, true)
                                               : type_slice(c, type_elem(c, t), true);
                set_type(k, inner, t);
                if (!coerce_to(k, inner, t, pt)) {
                    report_mismatch(k, inner, t, pt, "type-mismatch");
                } else if (!missing) {
                    PlaceStatus ps = view_source_status(k, src, NULL);
                    if (ps == PS_IMMUTABLE || ps == PS_NOT_PLACE)
                        kerr(k, a, immutable_slug(k, src, "mut-of-immutable"),
                             "this view's source is not mutable, so `mut` cannot make it mutable (3.6)");
                    else if (ps == PS_CALL_RESULT)
                        kerr(k, a, "assign-to-call-result", "cannot borrow a part of a call result as mutable");
                    else if (type_kind(c, find_type(k, k->t->type[src])) != TY_SLICE
                             && type_kind(c, find_type(k, k->t->type[src])) != TY_VIEW)
                        pure_capture_write(k, src, a);
                }
            } else if (t != TY_ERROR && !unify(k, t, pt) && !coerce_to(k, inner, t, pt)) {
                report_mismatch(k, inner, t, pt, "type-mismatch");
            }
            set_type(k, a, pt);
            return;
        } else if (in->kind == N_INDEX && (ast_list_len(k->ast, in->b) > 1
                                           || ast_node(k->ast, ast_list(k->ast, in->b)[0])->kind == N_RANGE)
                   && type_kind(c, find_type(k, (t = check_expr(k, inner, TY_NONE), k->t->type[in->a]))) == TY_VIEW) {
            /* `mut v[r0, r1]`, `mut v[i, ..]`: a mutable block or line of
             * a mutable view (5.7). */
            t = find_type(k, t);
            if (t != TY_ERROR && (type_kind(c, t) == TY_VIEW || type_kind(c, t) == TY_SLICE)) {
                t = type_kind(c, t) == TY_VIEW ? type_view(c, type_elem(c, t), (uint32_t)type_get(c, t)->n, true)
                                               : type_slice(c, type_elem(c, t), true);
                set_type(k, inner, t);
                if (!coerce_to(k, inner, t, pt))
                    report_mismatch(k, inner, t, pt, "type-mismatch");
                TypeId bt = find_type(k, k->t->type[in->a]);
                if (!missing && !(type_get(c, bt)->flags & TYF_MUT))
                    kerr(k, a, "mut-of-immutable", "cannot borrow a read-only view as mutable");
            } else if (t != TY_ERROR) {
                report_mismatch(k, inner, t, pt, "type-mismatch");
            }
            set_type(k, a, pt);
            return;
        } else if (in->kind == N_INDEX && ast_list_len(k->ast, in->b) == 1
                   && ast_node(k->ast, ast_list(k->ast, in->b)[0])->kind == N_RANGE) {
            /* `mut a[i..j]`: a mutable slice of a mutable place (checked
             * above). */
            t = find_type(k, t);
            if (t != TY_ERROR) {
                t = type_slice(c, type_elem(c, t), true);
                set_type(k, inner, t);
                if (!coerce_to(k, inner, t, pt))
                    report_mismatch(k, inner, t, pt, "type-mismatch");
                /* Of a distinct type, as of the array or slice it is
                 * over (3.3). */
                SeqCaps sc;
                seq_caps(c, vis_file(k), find_type(k, k->t->type[in->a]), &sc);
                if (missing)
                    ;
                else if (sc.index == SQ_ARRAY && place_status(k, in->a, NULL) != PS_MUTABLE)
                    kerr(k, a, "mut-of-immutable", "cannot borrow an immutable value as mutable");
                else
                    pure_capture_write(k, in->a, a);
                if (!missing && sc.index == SQ_SLICE && !sc.index_mut)
                    kerr(k, a, "mut-of-immutable", "cannot borrow a read-only slice as mutable");
            }
            set_type(k, a, pt);
            return;
        } else {
            t = find_type(k, check_expr(k, inner, TY_NONE));
            /* A reference to `dyn mut I` converts as its target does,
             * and a `&T` does not (3.10 rule 4): coerce_to decides. */
            if (type_kind(c, t) == TY_BORROW && type_kind(c, find_type(k, pt)) != TY_BORROW
                && type_kind(c, find_type(k, pt)) != TY_DYN)
                t = find_type(k, auto_deref(k, inner, t));
            if (t != TY_ERROR) {
                TypeId pk = find_type(k, pt);
                bool sb;
                TypeId se = std_seq_elem(c, t, &sb);
                if (sb)
                    se = 0;                 /* its bytes are read-only */
                TypeId ae;
                if ((type_kind(c, t) == TY_ARRAY || se) && type_kind(c, pk) == TY_SLICE && mode != PM_MOVE
                    && unify(k, se ? se : type_elem(c, t), type_elem(c, pk))) {
                    /* Rule 2, never at a `move` argument (3.10). */
                    k->t->coerce[inner] = pt;
                } else if (type_kind(c, pk) == TY_DYN && type_kind(c, t) != TY_DYN) {
                    /* Rule 4 to `dyn mut I`, borrowing the place (3.10). */
                    if (!unify(k, t, pt) && !coerce_to(k, inner, t, pt)) {
                        report_mismatch(k, inner, t, pt, "type-mismatch");
                        t = TY_ERROR;
                    }
                } else if (type_kind(c, t) == TY_VIEW && type_kind(c, pk) == TY_VIEW && is_view_maker(k, inner)) {
                    /* `mut a.reshape(h, w)`: a mutable view of a mutable
                     * array or List (3.6), or of a `[]mut T`. */
                    NodeId recv = ast_node(k->ast, ast_node(k->ast, inner)->a)->a;
                    /* `mut a[i..j].reshape(h, w)`: the view is of the
                     * place the slice is of, as mutable as it is (3.6). */
                    for (;;) {
                        while (ast_node(k->ast, recv)->kind == N_PAREN)
                            recv = ast_node(k->ast, recv)->a;
                        const Node *rn = ast_node(k->ast, recv);
                        if (!(rn->kind == N_INDEX && ast_list_len(k->ast, rn->b) == 1
                              && ast_node(k->ast, ast_list(k->ast, rn->b)[0])->kind == N_RANGE))
                            break;
                        recv = rn->a;
                    }
                    TypeId rt = find_type(k, k->t->type[recv]);
                    t = type_view(c, type_elem(c, t), (uint32_t)type_get(c, t)->n, true);
                    set_type(k, inner, t);
                    if (!unify(k, t, pt)) {
                        report_mismatch(k, inner, t, pt, "type-mismatch");
                    } else if (missing) {
                    } else if (type_kind(c, rt) == TY_SLICE) {
                        if (!(type_get(c, rt)->flags & TYF_MUT))
                            kerr(k, a, "mut-of-immutable", "cannot borrow a read-only slice as mutable");
                    } else {
                        NodeId mv = 0;
                        PlaceStatus ps = place_status(k, recv, &mv);
                        if (ps == PS_IMMUTABLE || ps == PS_NOT_PLACE)
                            kerr(k, a, immutable_slug(k, recv, "mut-of-immutable"),
                                 "cannot borrow an immutable value as mutable");
                        else if (ps == PS_CALL_RESULT)
                            kerr(k, a, "assign-to-call-result", "cannot borrow a part of a call result as mutable");
                        else
                            pure_capture_write(k, recv, a);
                    }
                    set_type(k, a, pt);
                    return;
                } else if (type_kind(c, t) == TY_ARRAY && type_kind(c, pk) == TY_VIEW && mode != PM_MOVE
                           && nested_array_rank(c, t, &ae) >= type_get(c, pk)->n) {
                    /* [M][N]T to [,]mut T (3.10). */
                    TypeId inner_t = t;
                    for (uint64_t i = 0; i < type_get(c, pk)->n; i++)
                        inner_t = find_type(k, type_elem(c, inner_t));
                    if (unify(k, inner_t, type_elem(c, pk))) {
                        k->t->coerce[inner] = pt;
                    } else {
                        report_mismatch(k, inner, t, pt, "type-mismatch");
                        t = TY_ERROR;
                    }
                } else if ((type_kind(c, t) == TY_SLICE || type_kind(c, t) == TY_VIEW)
                           && type_kind(c, pk) == type_kind(c, t) && !(type_get(c, t)->flags & TYF_MUT)
                           && (type_get(c, pk)->flags & TYF_MUT) && type_get(c, pk)->n == type_get(c, t)->n
                           && unify(k, type_elem(c, t), type_elem(c, pk))) {
                    /* A read-only slice or view is not a mutable place
                     * (3.10 rule 3 goes one way, 4.2). */
                    if (!missing)
                        kerr(k, a, "mut-of-immutable", "cannot borrow a read-only %s as mutable",
                             type_kind(c, t) == TY_SLICE ? "slice" : "view");
                    t = TY_ERROR;
                } else if (!unify(k, t, pt)) {
                    report_mismatch(k, inner, t, pt, "type-mismatch");
                    t = TY_ERROR;
                }
            }
            if (t != TY_ERROR && type_is_mut_view(c, find_type(k, t))) {
                /* A mutable view lent again to a parameter that cannot
                 * rebind it: any binding of that type, a `let` or a
                 * borrowed parameter included (4.2, 7.3). */
                set_type(k, a, pt);
                return;
            }
        }
        set_type(k, a, pt);
        if (t == TY_ERROR || missing)
            return;
        NodeId mv = 0;
        PlaceStatus ps = place_status(k, inner, &mv);
        if (ps == PS_IMMUTABLE)
            kerr(k, a, immutable_slug(k, inner, "mut-of-immutable"), "cannot borrow an immutable value as mutable");
        else if (ps == PS_CALL_RESULT)
            kerr(k, a, "assign-to-call-result", "cannot borrow a part of a call result as mutable");
        else if (ps == PS_NOT_PLACE)
            kerr(k, a, immutable_slug(k, inner, "mut-of-immutable"), "only a variable can be borrowed as mutable");
        else
            pure_capture_write(k, inner, a);
        return;
    }
    (void)declared;
    k->lend_branches = mode != PM_MOVE;
    TypeId t = check_expr(k, a, pt);
    if (strict) {
        /* Inferring a type argument (8.2): a structural match, where only
         * an array matches a slice as the slice it converts to. */
        TypeId f = find_type(k, t), pk = find_type(k, pt);
        if (f == TY_ERROR)
            return;
        TypeId se = std_seq_elem(c, f, NULL);
        TypeId pr = type_kind(c, pk) == TY_OPTIONAL ? find_type(k, type_elem(c, pk)) : pk;
        if ((type_kind(c, f) == TY_ARRAY || se) && type_kind(c, pk) == TY_SLICE) {
            if (unify(k, se ? se : type_elem(c, f), type_elem(c, pk)) && coerce_to(k, a, t, pt))
                return;
        } else if ((type_kind(c, f) == TY_FN && type_kind(c, pr) == TY_FN)
                   || (type_kind(c, f) == TY_SHARED && type_kind(c, pr) == TY_SHARED
                       && type_kind(c, find_type(k, type_elem(c, f))) == TY_FN
                       && type_kind(c, find_type(k, type_elem(c, pr))) == TY_FN)) {
            /* A function value: its shape inferred, its clauses fitted
             * (7.5). */
            if (coerce_to(k, a, t, pt))
                return;
        } else if (type_kind(c, f) == TY_FN && type_kind(c, pr) == TY_SHARED
                   && type_kind(c, find_type(k, type_elem(c, pr))) == TY_FN) {
            /* A named function or a `shared fn` literal for a `shared fn`
             * parameter (3.7), its result a type argument inferred. */
            if (coerce_to(k, a, t, pt))
                return;
        } else if (is_untyped(k, a) && type_kind(c, pk) == TY_OPTIONAL && coerce_optional(k, a, t, pt)) {
            return;
        } else if (unify(k, t, pt)) {
            return;
        }
        report_mismatch(k, a, t, pt, "type-mismatch");
        return;
    }
    bool ba = k->borrowed_arg, ma = k->move_arg;
    k->borrowed_arg = mode != PM_MOVE;
    k->move_arg = mode == PM_MOVE;
    bool ok = coerce_to(k, a, t, pt);
    k->borrowed_arg = ba;
    k->move_arg = ma;
    if (!ok)
        report_mismatch(k, a, t, pt, "type-mismatch");
}

/* Whether method or associated function d has a receiver. */
static bool has_self(Compiler *c, DeclId d)
{
    Decl *dp = decl_get(c, d);
    return dp->count && decl_param(c, d, 0)->is_self;
}

/* Visibility of method or associated function d called at callee node
 * `at` (4.5): one that is not visible is `not-public` when its call fits
 * it (diagnostics.md), which check_call_to reports. */
static void call_visible(Checker *k, NodeId at, DeclId d)
{
    Decl *dp = decl_get(k->c, d);
    if (dp->pub || private_method_visible(k->c, k->file, dp->module) || k->subst)
        return;
    k->priv_at = at;
    k->priv_d = d;
}

/* An argument `..e` (rule 13 of A.8). */
bool is_spread(Checker *k, NodeId a)
{
    const Node *n = ast_node(k->ast, a);
    return n->kind == N_RANGE && !n->a && n->b && !(n->flags & NF_INCLUSIVE);
}

/* Checks the arguments of a call that failed, for their own errors. */
TypeId bad_call(Checker *k, NodeId e)
{
    const Node *n = ast_node(k->ast, e);
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++) {
        NodeId a = ast_list(k->ast, n->b)[i];
        if (k->t->type[a])
            continue;                   /* checked already */
        if (is_spread(k, a))
            a = ast_node(k->ast, a)->b;
        check_expr(k, ast_node(k->ast, a)->kind == N_MUT_ARG ? ast_node(k->ast, a)->a : a, TY_NONE);
    }
    return bad(k, e);
}

/* No method signature supplies bracket-argument kinds or constraints.
 * Type-only syntax and names that denote types still obey 3.6; name
 * lookup errors are independent of method selection (A.8 rule 16). */
static TypeId bad_unresolved_method_call(Checker *k, NodeId e, NodeId targs_at)
{
    if (targs_at) {
        const Node *tn = ast_node(k->ast, targs_at);
        for (uint32_t i = 0; i < ast_list_len(k->ast, tn->b); i++) {
            NodeId a = ast_list(k->ast, tn->b)[i];
            const Node *an = ast_node(k->ast, a);
            TypeId t = TY_NONE;
            if (an->kind >= N_TYPE_OPTIONAL && an->kind <= N_TYPE_BLOCK)
                t = resolve_local_type(k, a);
            else if (an->kind == N_NAME || an->kind == N_MEMBER) {
                Path p = resolve_path(k, a);
                if (p.kind == P_TYPE)
                    t = p.type;
            } else if (an->kind == N_INDEX && index_names_generic(k, a))
                t = resolve_local_type(k, a);
            if (t && t != TY_ERROR)
                po_check(k->c, k->ast, a, t, false, "a type argument");
        }
    }
    return bad_call(k, e);
}

/* Checks the arguments of call e with another number of arguments than
 * the parameters of sig: the first `nfixed` after `off` against their
 * parameters' types, those beyond with no expected type (diagnostics.md).
 * The call has no type. */
static TypeId bad_count_call(Checker *k, NodeId e, TypeId sig, uint32_t off, uint32_t nfixed)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    for (uint32_t i = 0; i < ast_list_len(k->ast, n->b) && i < nfixed; i++) {
        NodeId a = ast_list(k->ast, n->b)[i];
        if (k->t->type[a] || is_spread(k, a))
            continue;
        check_arg(k, a, type_fn_param(c, sig, i + off), type_fn_param_mode(c, sig, i + off), false, 0);
    }
    return bad_call(k, e);
}

/* What every call of function d needs at call e: purity and `unsafe`. */
static void call_effects(Checker *k, NodeId e, DeclId d)
{
    Compiler *c = k->c;
    Decl *dp = decl_get(c, d);
    uint32_t fflags = ast_node(file_ast(c, dp->file), dp->node)->flags;
    purity_call(k, e, fflags);
    if ((dp->attrs & DA_EXTERN) && k->unsafe_depth == 0
        && !((fflags & NF_KERNEL) && (k->in_kernel_callback || (k->fn && decl_is_kernel(c, k->fn)))))
        kerr(k, e, "unsafe-required", "calling the C function `%s` requires `unsafe`", sym(k, dp->name));
    else if ((fflags & NF_UNSAFE) && k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "calling the unsafe function `%s` requires `unsafe`", sym(k, dp->name));
    else if (dp->target_features != 0 && k->unsafe_depth == 0) {
        uint64_t caller_tf = k->fn ? decl_get(c, k->fn)->target_features : 0;
        if ((dp->target_features & ~caller_tf) != 0)
            kerr(k, e, "unsafe-required", "calling `@target_feature` function `%s` requires `unsafe` or matching `@target_feature`",
                 sym(k, dp->name));
    }
    if (dp->attrs & DA_INLINE_ALWAYS) {
        if (k->fn == d) {
            dp->inline_always_recursive = true;
            kerr(k, e, "inline-always-unsatisfied", "recursive `@inline(always)` function `%s` cannot be inlined", sym(k, dp->name));
        } else if (dp->inline_always_recursive) {
            kerr(k, e, "inline-always-unsatisfied", "recursive `@inline(always)` function `%s` cannot be inlined", sym(k, dp->name));
        }
    }
}

/* A call e of function d (0 for a function an interface provides to a
 * type parameter, named `name`, pure when `pure`), whose signature is sig
 * with a generic function's arguments `targs` substituted (generic_sig).
 * `recv`: for a method called on a value, the receiver, which is passed
 * in the mode of `self` without a marker: a `mut self` method needs a
 * mutable place, or a temporary such as a call result (4.3). */

static void infer_call_args(Checker *k, NodeId call, CallTo *ct)
{
    const Decl *dp = decl_get(k->c, ct->d);
    for (uint32_t i = dp->nprefix; i < dp->ntparams; i++)
        ct->targs[i] = new_type_var(k, call);
    ct->infer = true;
}

static void call_signature(Checker *k, NodeId call, TypeId owner, CallTo *ct)
{
    Compiler *c = k->c;
    const Decl *dp = decl_get(c, ct->d);
    if (dp->ntparams == dp->nprefix || dp->type == TY_ERROR || decorator_targs(c, k->file, call)) {
        ct->sig = generic_sig(k, ct->d, owner, call, &ct->targs);
        return;
    }
    ct->targs = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *ct->targs);
    if (!owner_args(k, owner, dp->nprefix, ct->targs)) {
        ct->sig = TY_ERROR;
        return;
    }
    infer_call_args(k, call, ct);
    ct->sig = type_subst(c, dp->type, ct->d, ct->targs, dp->ntparams);
}

/* Instantiate a constraint's declared generic method exactly as an
 * ordinary generic function. Its receiver/interface prefix is already
 * known; no concrete implementation is consulted in the generic body. */
static TypeId check_constraint_call(Checker *k, NodeId e, const IfaceMethod *im, Sym name,
                                    NodeId recv, NodeId written, TypeId expected)
{
    (void)expected;
    Compiler *c = k->c;
    DeclId d = im->decl;
    const Node *n = ast_node(k->ast, e);
    CallTo ct = { .d = d, .name = name, .purity = im->purity,
                  .sig = im->type, .recv = recv, .constraint = true };
    if (d && decl_get(c, d)->ntparams > decl_get(c, d)->nprefix) {
        uint32_t np = decl_get(c, d)->nprefix;
        ct.targs = arena_alloc(&c->arena, (decl_get(c, d)->ntparams + 1) * sizeof *ct.targs);
        memcpy(ct.targs, im->prefix, np * sizeof *ct.targs);
        if (written) {
            ResolveEnv env;
            resolve_env(k, &env);
            env.writer_call_args = written;
            bool ok = resolve_type_args(c, &env, written, d, np, ct.targs);
            if (!ok)
                return bad_call(k, e);
            ct.written = true;
        } else {
            infer_call_args(k, e, &ct);
        }
        ct.sig = type_subst(c, im->type, d, ct.targs, decl_get(c, d)->ntparams);
    } else if (written) {
        kerr(k, written, "type-argument-count", "this method has no type parameters of its own");
        return bad_call(k, e);
    }
    /* Record the signature for generic ownership lowering, never a vtable
     * slot or a concrete callee. Concrete instances use normal lookup. */
    k->t->res[n->a] = (Res){ RES_CONSTRAINT_METHOD, d, 0 };
    return check_call_to(k, e, &ct);
}

/* Whether argument a is an untyped constant (2.7), from its form, before
 * it is checked: a numeric literal, a local `const` or module-level one
 * without a type, or an operation on such constants. 0 if not, else
 * VC_INT or VC_FLOAT, its class. */
static uint8_t untyped_const_arg(Checker *k, NodeId a, int depth)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, a);
    if (depth > 64)
        return 0;
    switch (n->kind) {
    case N_INT_LIT:
        return VC_INT;
    case N_FLOAT_LIT:
        return VC_FLOAT;
    case N_PAREN:
        return untyped_const_arg(k, n->a, depth + 1);
    case N_UNARY:
        return n->op == UOP_NEG || n->op == UOP_BITNOT ? untyped_const_arg(k, n->a, depth + 1) : 0;
    case N_BINARY: {
        if (n->op < BOP_BIT_OR || n->op > BOP_MUL_WRAP)
            return 0;
        uint8_t l = untyped_const_arg(k, n->a, depth + 1), r = l ? untyped_const_arg(k, n->b, depth + 1) : 0;
        return !r ? 0 : l == VC_FLOAT || r == VC_FLOAT ? VC_FLOAT : VC_INT;
    }
    case N_NAME: {
        uint32_t l;
        if (n->flags & NF_OUTER)
            return 0;
        if (lookup_local(k, n->a, &l)) {
            const LocalInfo *li = &k->body->locals.items[l];
            if (li->kind != LK_CONST || !type_is_untyped(li->type))
                return 0;
            return li->type == TY_UNTYPED_FLOAT ? VC_FLOAT : VC_INT;
        }
        uint32_t ti;
        if (checker_tparam(k, n->a, &ti))
            return 0;
        NameRef r = lookup_file_name(c, k->file, n->a);
        if (r.kind != NK_DECL || decl_get(c, r.id)->kind != DK_CONST)
            return 0;
        TypeId t = decl_get(c, r.id)->type;
        return !type_is_untyped(t) ? 0 : t == TY_UNTYPED_FLOAT ? VC_FLOAT : VC_INT;
    }
    default:
        return 0;
    }
}

/* A variadic argument of a C function (13.4): never promoted, so of a
 * C-compatible type that C's default argument promotions leave alone. */
static void check_variadic_arg(Checker *k, NodeId a)
{
    Compiler *c = k->c;
    if (ast_node(k->ast, a)->kind == N_MUT_ARG) {
        kerr(k, a, "unexpected-mut-marker", "a variadic argument of a C function is not `mut`");
        check_expr(k, ast_node(k->ast, a)->a, TY_NONE);
        return;
    }
    if (untyped_const_arg(k, a, 0)) {
        check_expr(k, a, TY_NONE);
        kerr(k, a, "not-c-compatible", "an untyped constant has no C type to pass as a variadic argument; "
             "convert it with `as`, such as `as c_int`");
        return;
    }
    TypeId t = find_type(k, check_expr(k, a, TY_NONE));
    if (t == TY_ERROR)
        return;
    t = zonk(k, t, 0);
    TypeId p = type_kind(c, t) == TY_OPTIONAL ? type_elem(c, t) : t;
    TypeKind pk = type_kind(c, p);
    bool ok = pk == TY_PTR || pk == TY_CSTR || pk == TY_EXTFN;
    if (p == t)
        ok = ok || t == TY_I32 || t == TY_U32 || t == TY_I64 || t == TY_U64 || t == TY_ISIZE || t == TY_USIZE
             || t == TY_F64;
    if (!ok)
        kerr(k, a, "not-c-compatible", "a variadic argument of a C function cannot be a `%s`: it must be a C type "
             "that C's argument promotions leave alone, as BunnyHopper does not promote", tname(k, t));
}

/* Whether e is `*s` of a `shared T`, in parentheses or not. */
static bool deref_of_handle(Checker *k, NodeId e)
{
    /* The checked `*s` is a paren whose operand is dereferenced
     * (ast_mark_deref_paren). */
    while (ast_node(k->ast, e)->kind == N_PAREN) {
        e = ast_node(k->ast, e)->a;
        if (is_auto_deref(k, e) && type_kind(k->c, find_type(k, k->t->type[e])) == TY_SHARED)
            return true;
    }
    return false;
}

static void check_call_visibility(Checker *k, NodeId name, DeclId d)
{
    if (!d)
        return;
    Compiler *c = k->c;
    const Decl *dp = decl_get(c, d);
    if (dp->owner) {
        kerr(k, name, "not-public", "`%s.%s` is not public", sym(k, decl_get(c, dp->owner)->name),
             sym(k, dp->name));
    } else {
        Sym module = module_get(c, dp->module)->path;
        kerr(k, name, "not-public", "`%s` is not public in module `%s`", sym(k, dp->name),
             module ? sym(k, module) : "the root module");
    }
}

TypeId check_call_to(Checker *k, NodeId e, const CallTo *ct)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId sig = ct->sig;
    uint32_t na = ast_list_len(k->ast, n->b);
    if (sig == TY_ERROR)
        return bad_call(k, e);
    uint32_t off = ct->recv ? 1 : 0, np = type_fn_param_count(c, sig);
    TypeId rt = type_fn_ret(c, sig);
    bool lexical = ct->d && decl_get(c, ct->d)->lexical_sig;
    if (lexical && ((e != k->lexical_init && e != k->ret_operand) || n->c)) {
        kerr(k, e, "lexical-reference-use", "a call returning a scoped value must directly initialize a local binding or return");
        return bad(k, e);
    }
    /* A block argument (5.15) goes to the last parameter, a block type;
     * without one, a block parameter takes a block parameter passed on as
     * the last argument. */
    NodeId blk = n->c;
    TypeId blk_type = np > off && type_is_block(c, type_fn_param(c, sig, np - 1)) ? type_fn_param(c, sig, np - 1) : 0;
    if (blk && k->contract)
        kerr(k, blk, "contract-leaves-clause", "a block argument cannot be given in an `assert`: its body could "
             "leave it (14.2)");
    if (blk) {
        if (!blk_type) {
            kerr(k, blk, "type-mismatch", "`%s` has no block parameter to take this block", sym(k, ct->name));
            k->t->res[blk] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
        } else {
            np--;
        }
    }
    if (ct->recv && np && type_fn_param_mode(c, sig, 0) == PM_MOVE)
        note_value_use(k, ct->recv, MU_MOVE);
    if (ct->recv && !ct->dyn && np && type_fn_param_mode(c, sig, 0) == PM_MOVE
        && deref_of_handle(k, ct->recv)
        && type_kind(c, find_type(k, type_fn_param(c, sig, 0))) != TY_SHARED)
        /* Nothing is moved out through a handle (3.5): `(*s).consume()`. */
        kerr(k, e, "mut-of-immutable", "`%s` takes its receiver by `move`, which a `shared` handle does not give",
             sym(k, ct->name));
    if (ct->recv && ct->dyn && np && type_fn_param_mode(c, sig, 0) == PM_MUT) {
        if (k->contract)
            kerr(k, e, "contract-side-effect", "the expression of an `assert` has no side effects: no `mut self` calls");
    }
    if (ct->recv && !ct->dyn && np && type_fn_param_mode(c, sig, 0) == PM_MUT) {
        if (k->contract)
            kerr(k, e, "contract-side-effect", "the expression of an `assert` has no side effects: no `mut self` calls");
        PlaceStatus ps = place_status(k, ct->recv, NULL);
        /* This is independent of receiver mutability and argument errors.
         * Lowering also checks references, but skips bodies with earlier
         * errors; report a known misaligned receiver here as well (4.7). */
        uint64_t self_size, self_align;
        if (type_layout(c, type_fn_param(c, sig, 0), &self_size, &self_align)
            && self_align > 1 && expr_packed_align(k, ct->recv) < self_align)
            kerr(k, ct->recv, "packed-field-reference",
                 "this borrows a place inside a @packed struct, which may not be aligned for its type; "
                 "read or assign it by value, or copy it into a local first (4.7)");
        if (ps == PS_IMMUTABLE)
            kerr(k, e, immutable_slug(k, ct->recv, "mut-of-immutable"), "`%s` changes its receiver, which is not mutable",
                 sym(k, ct->name));
        else if (ps != PS_CALL_RESULT)   /* a part of a temporary may be one (4.3) */
            pure_capture_write(k, ct->recv, e);
        /* A `mut self` call mutates the receiver: reject if it has an active read loan (7.10). */
        NodeId rr = ct->recv;
        while (ast_node(k->ast, rr)->kind == N_PAREN || ast_node(k->ast, rr)->kind == N_MEMBER
               || ast_node(k->ast, rr)->kind == N_TUPLE_INDEX || ast_node(k->ast, rr)->kind == N_INDEX)
            rr = ast_node(k->ast, rr)->a;
        if (k->t->res[rr].kind == RES_LOCAL)
            lexical_access(k, ct->recv, k->t->res[rr].id, true);
    }
    /* A `self` or `mut self` method returning a scoped type borrows its
     * receiver for the caller's enclosing lexical block (7.10). */
    if (ct->recv && np && rt != TY_ERROR && type_is_scoped(c, rt)
        && type_fn_param_mode(c, sig, 0) != PM_MOVE) {
        NodeId rr = ct->recv;
        bool deref_recv = false;
        for (int guard = 0; guard < 128; guard++) {
            const Node *rn = ast_node(k->ast, rr);
            if (rn->kind == N_PAREN || rn->kind == N_MEMBER
                || rn->kind == N_TUPLE_INDEX || rn->kind == N_INDEX || rn->kind == N_UNWRAP) {
                rr = rn->a;
                continue;
            }
            if (!deref_recv && rn->kind == N_UNARY && rn->op == UOP_DEREF) {
                deref_recv = true;
                rr = rn->a;
                continue;
            }
            if (rn->kind == N_CALL && ast_list_len(k->ast, rn->b) >= 1) {
                const Node *cn = ast_node(k->ast, rn->a);
                if (cn->kind == N_MEMBER) {
                    const char *mn = sym(k, cn->b);
                    if (strcmp(mn, "buf_slice") == 0 || strcmp(mn, "buf_slice_mut") == 0) {
                        rr = ast_list(k->ast, rn->b)[0];
                        continue;
                    }
                }
            }
            break;
        }
        bool ok_local = k->t->res[rr].kind == RES_LOCAL;
        if (ok_local && deref_recv) {
            LocalInfo owner = k->body->locals.items[k->t->res[rr].id];
            if (!owner.lexical_ref && !type_is_scoped(c, owner.type))
                ok_local = false;
        }
        if (!ok_local) {
            kerr(k, ct->recv, "lexical-reference-use",
                 "cannot borrow a temporary in a call returning a scoped value; bind it to a local first");
            return bad(k, e);
        }
        bool is_mut = type_fn_param_mode(c, sig, 0) == PM_MUT;
        if (!is_mut)
            lexical_access(k, ct->recv, k->t->res[rr].id, false);
        vec_push(&c->arena, &k->lexical_loans,
                 ((LexicalLoan){ .local = k->t->res[rr].id, .depth = k->scope_ids.len, .is_mut = is_mut }));
    }
    /* An argument pack `..dyn I` (4.2): the last parameter takes the
     * remaining arguments, or one spread `..e` as its sole argument. */
    bool pack = ct->pack || (ct->d && decl_get(c, ct->d)->count == np && np
                             && decl_param(c, ct->d, np - 1)->pack);
    const uint32_t *args = ast_list(k->ast, n->b);
    bool spread_ok = false;
    NodeId fmt_node = 0;
    const uint32_t *fmt_args = NULL;
    uint32_t fmt_n = 0;
    for (uint32_t i = 0; i < na; i++) {
        if (!is_spread(k, args[i]))
            continue;
        if (pack && i + 1 == na && i + off + 1 == np) {
            spread_ok = true;
            continue;
        }
        kerr(k, args[i], "invalid-spread", pack ? "a spread must be the only argument of the pack"
             : "a spread passes an argument pack on, but `%s` has none", sym(k, ct->name));
        bad_call(k, e);
        return set_type(k, e, rt);
    }
    if (pack && na + off + 1 >= np) {
        TypeId elem = type_elem(c, type_fn_param(c, sig, np - 1));
        TypeId iface = type_elem(c, elem);
        uint32_t nfixed = np - 1 - off;
        for (uint32_t i = nfixed; i < na; i++) {
            NodeId a = args[i];
            const Node *an = ast_node(k->ast, a);
            if (spread_ok) {
                TypeId t = find_type(k, check_expr(k, an->b, TY_NONE));
                if (t == TY_ERROR)
                    continue;
                t = zonk(k, t, 0);
                TypeId el = type_kind(c, t) == TY_SLICE ? type_elem(c, t) : TY_ERROR;
                if (el == TY_ERROR || type_kind(c, el) != TY_DYN || !iface_includes(c, type_elem(c, el), iface))
                    kerr(k, an->b, "type-mismatch", "a spread passes on a `[]%s`, found `%s`", tname(k, elem),
                         tname(k, t));
                set_type(k, a, t);
            } else if (an->kind == N_MUT_ARG) {
                kerr(k, a, "unexpected-mut-marker", "the arguments of a pack are not `mut`");
                check_expr(k, an->a, TY_NONE);
            } else {
                check_expect(k, a, elem);
            }
        }
        /* Literal format calls (std.md 5.2). Transitional exact-name
         * recognition preserves pkg/log's checks after its move from std;
         * ordinary user str-plus-pack functions need not interpret formats.
         * This selects diagnostics only, not std builtin or body privileges. */
        bool format_api = ct->fmt;
        if (ct->d) {
            const Decl *fd = decl_get(c, ct->d);
            const Module *fm = c->prog->modules.items[fd->module];
            format_api |= file_in_std(c, fd->file)
                || strcmp(sym_text(&c->names, fm->path), "pkg/log") == 0;
        }
        if (format_api && nfixed && iface == type_iface(c, 0, PI_FORMAT, NULL, 0)
            && type_fn_param(c, sig, np - 2) == TY_STR) {
            fmt_node = args[nfixed - 1];
            fmt_args = spread_ok ? NULL : args + nfixed;
            fmt_n = spread_ok ? 0 : na - nfixed;
        }
        na = nfixed;
        np = nfixed + off;
    } else if (pack) {
        /* A call with another number of arguments has no type, and
         * reports no `impure-call` or `unsafe-required` (diagnostics.md). */
        TypeId r = bad_count_call(k, e, sig, off, np - 1 - off);
        kerr(k, e, "type-mismatch", "`%s` takes at least %u argument%s, but %u %s given", sym(k, ct->name),
             np - 1 - off, np - 1 - off == 1 ? "" : "s", na, na == 1 ? "is" : "are");
        return r;
    }
    if (na + off > np && ct->d && (decl_get(c, ct->d)->attrs & DA_EXTERN)
        && (ast_node(file_ast(c, decl_get(c, ct->d)->file), decl_get(c, ct->d)->node)->flags & NF_VARIADIC)) {
        /* A C variadic function's variadic arguments (13.4). */
        for (uint32_t i = np - off; i < na; i++)
            check_variadic_arg(k, args[i]);
        na = np - off;
    }
    if (na + off != np) {
        TypeId r = bad_count_call(k, e, sig, off, np - off);
        kerr(k, e, "type-mismatch", "`%s` takes %u argument%s, but %u %s given", sym(k, ct->name),
             np - off, np - off == 1 ? "" : "s", na, na == 1 ? "is" : "are");
        return r;
    }
    /* Explicit type arguments wrap the named callee in an INDEX node;
     * visibility belongs to the name, for both `recv.m[U]` and `T.m[U]`. */
    NodeId named_callee = n->a;
    if (ast_node(k->ast, named_callee)->kind == N_INDEX)
        named_callee = ast_node(k->ast, named_callee)->a;
    DeclId private_decl = k->priv_at == named_callee ? k->priv_d : 0;
    k->priv_at = 0;
    if (!ct->infer) {
        check_call_visibility(k, named_callee, private_decl);
        if (ct->d)
            call_effects(k, e, ct->d);
        else
            purity_call(k, e, purity_nf(ct->purity));
        if (ct->targs) {
            use_generic(k, e, n->a, ct->d, ct->targs);
            k->uses.items[k->uses.len - 1].written = ct->written;
        }
    }
    /* Give arguments their parameter context and bind unresolved
     * variables before the caller can supply any result context.
     * Defer bare integer literals whose parameter is an unconstrained type
     * variable until concrete arguments have constrained it. */
    uint32_t deferred_ints[32];
    uint32_t n_deferred_ints = 0;
    for (uint32_t i = 0; i < na; i++) {
        NodeId a = ast_list(k->ast, n->b)[i];
        ParamMode mode = type_fn_param_mode(c, sig, i + off);
        TypeId pt = type_fn_param(c, sig, i + off);
        if (ct->infer && mode == PM_BORROW && type_kind(c, find_type(k, pt)) == TY_VAR
            && ast_node(k->ast, ast_unparen(k->ast, a))->kind == N_INT_LIT && n_deferred_ints < 32) {
            deferred_ints[n_deferred_ints++] = i;
            continue;
        }
        if (type_kind(c, pt) == TY_BORROW) {
            const Node *an = ast_node(k->ast, a);
            bool explicit_borrow = an->kind == N_UNARY && (an->op == UOP_LEXICAL_MUT || an->op == UOP_LEXICAL_REF);
            if (!explicit_borrow) {
                bool saved_scoped = k->in_scoped_init;
                k->in_scoped_init = true;
                TypeId got = find_type(k, check_expr(k, a, pt));
                k->in_scoped_init = saved_scoped;
                if (got == TY_ERROR)
                    return bad(k, e);
                if (type_kind(c, got) != TY_BORROW) {
                    kerr(k, a, "lexical-reference-use", "expected an explicit `&` or `&mut` borrow");
                    return bad(k, e);
                }
                if (got != pt) {
                    kerr(k, a, "type-mismatch", "expected `%s`, found `%s`", tname(k, pt), tname(k, got));
                    return bad(k, e);
                }
                continue;
            }
            uint32_t loans = k->lexical_loans.len;
            TypeId got = check_lexical_loan(k, a);
            if (got == TY_ERROR)
                return bad(k, e);
            if (got != pt) {
                k->lexical_loans.len = loans;
                kerr(k, a, "type-mismatch", "expected `%s`, found `%s`", tname(k, pt), tname(k, got));
                return bad(k, e);
            }
            continue;
        }
        bool infer = ct->infer && type_has_var(k, pt);
        if (ct->infer && !infer)
            pt = zonk(k, pt, 0);
        bool outer_callback = k->in_kernel_callback;
        if (ct->d && decl_is_kernel(c, ct->d) && ast_node(k->ast, ast_unparen(k->ast, a))->kind == N_FN_LIT
            && type_kind(c, pt) == TY_FN)
            k->in_kernel_callback = true;
        check_arg(k, a, pt, mode, infer,
                  ct->d && decl_get(c, ct->d)->kind == DK_FN && i + off < decl_get(c, ct->d)->count
                      ? decl_param(c, ct->d, i + off)->type : 0);
        k->in_kernel_callback = outer_callback;
        if (lexical && type_is_scoped(c, pt) && (mode == PM_MUT || mode == PM_BORROW)) {
            NodeId inner = ast_node(k->ast, a)->kind == N_MUT_ARG ? ast_node(k->ast, a)->a : a;
            while (ast_node(k->ast, inner)->kind == N_PAREN)
                inner = ast_node(k->ast, inner)->a;
            while (ast_node(k->ast, inner)->kind == N_MEMBER || ast_node(k->ast, inner)->kind == N_TUPLE_INDEX)
                inner = ast_node(k->ast, inner)->a;
            Res r = k->t->res[inner];
            if (r.kind != RES_LOCAL) {
                kerr(k, a, "lexical-reference-use",
                     "cannot borrow a temporary in a call returning a scoped value; bind it to a local first");
                return bad(k, e);
            }
            vec_push(&c->arena, &k->lexical_loans,
                     ((LexicalLoan){ .local = r.id, .depth = k->scope_ids.len, .is_mut = mode == PM_MUT }));
        }
        if (mode == PM_MOVE)
            note_move(k, a, false);
    }
    for (uint32_t di = 0; di < n_deferred_ints; di++) {
        uint32_t i = deferred_ints[di];
        NodeId a = ast_list(k->ast, n->b)[i];
        ParamMode mode = type_fn_param_mode(c, sig, i + off);
        TypeId pt = type_fn_param(c, sig, i + off);
        bool infer = ct->infer && type_has_var(k, pt);
        if (ct->infer && !infer)
            pt = zonk(k, pt, 0);
        check_arg(k, a, pt, mode, infer,
                  ct->d && decl_get(c, ct->d)->kind == DK_FN && i + off < decl_get(c, ct->d)->count
                      ? decl_param(c, ct->d, i + off)->type : 0);
    }
    if (ct->infer) {
        const Decl *d = decl_get(c, ct->d);
        for (uint32_t i = d->nprefix; i < d->ntparams; i++) {
            ct->targs[i] = finish_call_type(k, ct->targs[i]);
            if (type_has_var(k, ct->targs[i])) {
                kerr(k, e, "type-argument-count", "cannot infer the type arguments of `%s`: write them after its name",
                     sym(k, ct->name));
                return bad(k, e);
            }
        }
        rt = zonk(k, rt, 0);
        if (blk_type)
            blk_type = zonk(k, blk_type, 0);
        check_call_visibility(k, named_callee, private_decl);
        call_effects(k, e, ct->d);
        use_generic(k, e, n->a, ct->d, ct->targs);
    }
    /* A kernel function specialized for the closures passed (12.2). */
    if (ct->d && k->body && kernel_specializes(c, ct->d)) {
        vec_push(&c->arena, &k->kspecs, e);
        vec_push(&c->arena, &k->kspecs, n->a);
        vec_push(&c->arena, &k->kspecs, ct->d);
    }
    if (fmt_node)
        check_format_args(k, e, fmt_node, fmt_args, fmt_n);
    if (blk && blk_type) {
        const Node *bn = ast_node(k->ast, blk);
        uint32_t ci = check_block_body(k, blk, bn->b, blk_type, ast_list(k->ast, bn->a), ast_list_len(k->ast, bn->a),
                                       false);
        k->t->res[blk] = (Res){ RES_CLOSURE, ci, 0 };
    }
    return set_type(k, e, rt);
}

/* Whether d is `List[T].from`, which bhopc replaces by `from_array` or
 * `from_slice` at each call (DESIGN.md 5.6). */
static bool is_list_from(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    return c->prog->list_decl && dp->owner == c->prog->list_decl
           && strcmp(sym_text(&c->names, dp->name), "from") == 0;
}

/* `List.from(a)` (std.md 3): `from_array` for an array, which is moved
 * in, and `from_slice` for anything else, borrowed as a slice, whose
 * element type must conform to Clone. owner: the List type the call is
 * reached through. */
static TypeId check_list_from(Checker *k, NodeId e, TypeId owner, TypeId expected)
{
    (void)expected;
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (ast_list_len(k->ast, n->b) != 1) {
        bad_call(k, e);
        kerr(k, e, "type-mismatch", "`List.from` takes 1 argument, but %u are given", ast_list_len(k->ast, n->b));
        return bad(k, e);
    }
    NodeId a = ast_list(k->ast, n->b)[0];
    if (ast_node(k->ast, a)->kind == N_MUT_ARG) {
        kerr(k, a, "unexpected-mut-marker", "this parameter is not `mut`");
        check_expr(k, ast_node(k->ast, a)->a, TY_NONE);
        return bad(k, e);
    }
    if (is_spread(k, a)) {
        kerr(k, a, "invalid-spread", "a spread passes an argument pack on, but `from` has none");
        return bad_call(k, e);
    }
    TypeId t = find_type(k, check_expr(k, a, TY_NONE));
    if (t == TY_ERROR)
        return bad(k, e);
    bool arr = type_kind(c, t) == TY_ARRAY;
    const char *name = arr ? "from_array" : "from_slice";
    DeclId d = lookup_method(c, c->prog->list_decl, intern(&c->names, name, strlen(name)));
    if (!d) {
        not_implemented(c, k->ast, e, "this `List.from`");
        return bad(k, e);
    }
    k->t->res[n->a] = (Res){ RES_DECL, d, 0 };
    CallTo ct = { .d = d, .name = decl_get(c, d)->name };
    ct.sig = generic_sig(k, d, owner, e, &ct.targs);
    if (ct.sig == TY_ERROR || !ct.targs)
        return bad(k, e);
    TypeId rt = type_fn_ret(c, ct.sig);
    use_generic(k, e, n->a, d, ct.targs);   /* 8.2 rule 4: before the argument */
    TypeId pt = type_fn_param(c, ct.sig, 0);
    if (arr) {
        if (!unify(k, t, pt))
            report_mismatch(k, a, t, pt, "type-mismatch");
        note_move(k, a, false);
    } else {
        note_value_use(k, a, MU_BORROW);
        TypeId se = std_seq_elem(c, t, NULL);
        bool ok;
        if (se)
            ok = unify(k, se, type_elem(c, pt)) && coerce_to(k, a, t, pt);
        else
            ok = coerce_to(k, a, t, pt);
        if (!ok)
            report_mismatch(k, a, t, pt, "type-mismatch");
    }
    return set_type(k, e, rt);
}

/* A call of function d, reached through type `owner` (a method or
 * associated function `T.f`, 4.3) or 0. */
static TypeId check_fn_call(Checker *k, NodeId e, DeclId d, TypeId owner, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    if (is_list_from(c, d))
        return check_list_from(k, e, owner, expected);
    k->t->res[n->a] = (Res){ RES_DECL, d, 0 };
    CallTo ct = { .d = d, .name = decl_get(c, d)->name };
    call_signature(k, e, owner, &ct);
    return check_call_to(k, e, &ct);
}

/* `recv.m(args)`: method d of the receiver's type bt (4.3); with explicit
 * type arguments for the method's own parameters at INDEX node `targs_at`. */
static TypeId check_method_call(Checker *k, NodeId e, DeclId d, TypeId bt, NodeId recv, NodeId targs_at,
                                TypeId expected)
{
    (void)expected;
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    k->t->res[n->a] = (Res){ RES_METHOD, d, 0 };
    note_use(c, k->ast, n->a, d);
    CallTo ct = { .d = d, .name = decl_get(c, d)->name, .recv = recv };
    if (targs_at) {
        const Decl *dp = decl_get(c, d);
        if (dp->ntparams == dp->nprefix) {
            kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters of its own", sym(k, dp->name));
            /* Read unwanted own arguments as absent (8.2), retaining
             * the receiver's substitutions and the ordinary call. */
            ct.sig = generic_sig(k, d, bt, e, &ct.targs);
            return check_call_to(k, e, &ct);
        }
        TypeId *args = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *args);
        ResolveEnv env;
        resolve_env(k, &env);
        env.writer_call_args = targs_at;
        if (!owner_args(k, bt, dp->nprefix, args)
            || !resolve_type_args(c, &env, targs_at, d, dp->nprefix, args))
            return bad_call(k, e);
        ct.targs = args;
        ct.written = true;
        ct.sig = type_subst(c, decl_get(c, d)->type, d, args, decl_get(c, d)->ntparams);
    } else {
        call_signature(k, e, bt, &ct);
    }
    return check_call_to(k, e, &ct);
}

/* `x.m(args)` of a method of builtin.c's table: `len`, `contains` and
 * `split_at` of arrays and slices (5.7), the methods of ranges (5.13) and
 * of views (3.6). The arguments are checked against the signature that
 * conformance counts too (8.3, builtin_call_sig); then what the method
 * itself requires. */
static TypeId check_table_method(Checker *k, NodeId e, NodeId callee, TypeId bt, const BuiltinSig *bs,
                                 NodeId targs_at)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *cn = ast_node(k->ast, callee);
    if (type_is_transparent_refinement(c, bt)) {
        TypeId b = type_refinement_base(c, bt);
        record_coerce(k, cn->a, bt, b);
        bt = b;
    }
    const char *m = sym(k, cn->b);
    k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, bs->bm, 0 };
    if (targs_at) {
        kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", m);
        /* 8.2 reads unwanted type arguments as absent. */
    }
    uint32_t na = ast_list_len(k->ast, n->b), np = type_fn_param_count(c, bs->sig) - 1;
    const NodeId *args = ast_list(k->ast, n->b);
    if (na != np) {
        bad_call(k, e);
        kerr(k, e, "type-mismatch", "`%s` takes %s", m, np == 0 ? "no arguments" : np == 1 ? "one argument" : "two arguments");
        return bad(k, e);
    }
    for (uint32_t i = 0; i < na; i++) {
        if (ast_node(k->ast, args[i])->kind == N_MUT_ARG) {
            kerr(k, args[i], "unexpected-mut-marker", "`%s` takes no `mut` arguments", m);
            return bad_call(k, e);
        }
        if (check_expect(k, args[i], type_fn_param(c, bs->sig, i + 1)) == TY_ERROR)
            return bad_call(k, e);
    }
    TypeId rt = type_fn_ret(c, bs->sig);
    switch (bs->bm) {
    case BM_LEN: {
        if (type_kind(c, bt) != TY_ARRAY)
            break;
        set_type(k, e, rt);
        NodeId base = cn->a;
        while (ast_node(k->ast, base)->kind == N_PAREN)
            base = ast_node(k->ast, base)->a;
        /* The length of a named array is a constant, unless the array is
         * owned: asking for it then uses the array, which must not have
         * been moved (7.2). A length that is a constant parameter or
         * computed from one has a value only in an instantiation. */
        TypeId zt = zonk(k, bt, 0);
        if (type_kind(c, zt) == TY_ARRAY && !(type_get(c, zt)->flags & TYF_PLEN)
            && ast_node(k->ast, base)->kind == N_NAME && type_class(c, zt) != TC_OWNED)
            const_done(k, e, cv_int(false, type_get(c, zt)->n));
        return rt;
    }
    case BM_CONTAINS:
        /* 5.7: whether some element equals x by `==`. */
        if (!bs->needs_eq)
            break;
        if (!supports(k, BOP_EQ, find_type(k, bs->needs_eq), 1)) {
            kerr(k, e, "invalid-operand-type", "`==` is not defined for `%s`", tname(k, bs->needs_eq));
            return bad(k, e);
        }
        defer(k, DF_COMPARE, e, cn->a);
        break;
    case BM_RANGE_NEXT:
        /* `Iterator[T]`'s `next` (5.13): advances the range in place. */
        if (k->contract)
            kerr(k, e, "contract-side-effect", "the expression of an `assert` has no side effects: no `next` on a range");
        else if (place_status(k, cn->a, NULL) == PS_IMMUTABLE)
            kerr(k, cn->a, immutable_slug(k, cn->a, "mut-of-immutable"),
                 "`next` advances this range, which is not mutable");
        break;
    default:
        break;
    }
    return set_type(k, e, rt);
}

/* A call of a function value of type ft (3.7, 5.11). */
static TypeId check_value_call(Checker *k, NodeId e, TypeId ft)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    ft = find_type(k, ft);
    if (ft == TY_ERROR)
        return bad_call(k, e);
    {
        /* A call dereferences a borrow, and calls a `shared fn` as the `fn`
         * of the same representation (3.7). */
        TypeId f = ft;
        if (type_kind(c, f) == TY_BORROW)
            f = find_type(k, type_elem(c, f));
        if (type_kind(c, ft) == TY_ONCE_FN || type_shared_indirect(c, f))
            f = find_type(k, type_elem(c, f));
        if (f != ft && type_kind(c, f) == TY_FN) {
            if (!k->t->coerce[n->a]) {
                k->t->coerce[n->a] = f;
                k->t->flags[n->a] |= NFL_DEREF;
            }
            ft = f;
        }
    }
    bool ext = type_kind(c, ft) == TY_EXTFN;
    if (type_kind(c, ft) != TY_FN && !ext) {
        kerr(k, n->a, "type-mismatch", "`%s` is not a function", tname(k, ft));
        return bad_call(k, e);
    }
    /* C code may run behind an `extern fn`, even when it holds an
     * exported function (13.1). */
    uint32_t na = ast_list_len(k->ast, n->b), np = type_fn_param_count(c, ft);
    if (na != np) {
        /* No type, and no `impure-call` or `unsafe-required` (diagnostics.md). */
        TypeId r = bad_count_call(k, e, ft, 0, np);
        kerr(k, e, "type-mismatch", "the function takes %u argument%s, but %u %s given", np,
             np == 1 ? "" : "s", na, na == 1 ? "is" : "are");
        return r;
    }
    if (ext && k->unsafe_depth == 0)
        kerr(k, e, "unsafe-required", "calling an `extern fn` value requires `unsafe`");
    /* Hermetic code calls only `pure fn` and `hermetic fn` values (3.7,
     * 14.1). */
    /* Calling a block parameter is allowed in hermetic code (14.1). */
    purity_call(k, e, purity_nf(type_is_block(c, ft) ? PUR_HERMETIC : type_fn_purity(c, ft)));
    for (uint32_t i = 0; i < na; i++)
        check_arg(k, ast_list(k->ast, n->b)[i], type_fn_param(c, ft, i), type_fn_param_mode(c, ft, i), false, 0);
    return set_type(k, e, type_fn_ret(c, ft));
}

/* `.name(args)`: the associated function `name` of the expected type T,
 * or of T when the expected type is `?T`, returning T or ?T (5.8). */
static TypeId check_dot_call(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    Sym name = ast_node(k->ast, n->a)->a;
    TypeId t = expected ? zonk(k, expected, 0) : TY_NONE;
    if (t == TY_ERROR)
        return bad_call(k, e);
    if (!t) {
        kerr(k, e, "missing-expected-type", "`.%s(...)` needs an expected type", sym(k, name));
        return bad_call(k, e);
    }
    /* The type it names is a decision on the expected type, through `!`
     * and `?`: an open one is cannot-infer-type (8.2). */
    if (!type_decidable(k, e, t))
        return bad_call(k, e);
    if (type_kind(c, t) == TY_ERRUNION) {     /* the success side (5.8) */
        t = zonk(k, type_elem(c, t), 0);
        if (t == TY_ERROR || !type_decidable(k, e, t))
            return bad_call(k, e);
    }
    if (type_kind(c, t) == TY_OPTIONAL && !type_decidable(k, e, type_elem(c, t)))
        return bad_call(k, e);
    TypeId base = type_kind(c, t) == TY_OPTIONAL ? type_elem(c, t) : t;
    TypeKind bk = type_kind(c, base);
    if (bk == TY_ENUM) {
        int32_t v = decl_member_index(c, type_decl(c, base), name);
        if (v >= 0)
            return check_variant_call(k, e, base, (uint32_t)v);
    }
    DeclId md = bk >= TY_STRUCT && bk <= TY_DISTINCT ? lookup_method(c, type_decl(c, base), name) : 0;
    if (!md || has_self(c, md)) {
        kerr(k, n->a, "unknown-member", "`%s` has no associated function `%s`", tname(k, base), sym(k, name));
        return bad_call(k, e);
    }
    call_visible(k, n->a, md);
    note_use(c, k->ast, n->a, md);
    if (is_list_from(c, md))
        return check_list_from(k, e, base, expected);
    k->t->res[n->a] = (Res){ RES_DECL, md, 0 };
    CallTo ct = { .d = md, .name = name };
    call_signature(k, e, base, &ct);
    TypeId rt = ct.infer ? check_call_to(k, e, &ct)
                         : ct.sig == TY_ERROR ? TY_ERROR : type_fn_ret(c, ct.sig);
    bool same = rt == base || (t != base && rt == t);
    if (!same && ct.targs) {
        /* 8.2 rule 1, in one step: T, or ?T for a result that is an
         * optional. */
        TypeId x = t != base && type_kind(c, find_type(k, rt)) == TY_OPTIONAL ? t : base;
        same = unify(k, rt, x);
    }
    if (rt != TY_ERROR && !same) {
        kerr(k, e, "type-mismatch", "`.%s(...)` must return `%s`, but `%s.%s` returns `%s`", sym(k, name),
             tname(k, t), tname(k, base), sym(k, name), tname(k, rt));
        if (!ct.infer)
            bad_call(k, e);
        return bad(k, e);
    }
    return ct.infer ? rt : check_call_to(k, e, &ct);
}

/* Whether nominal type t has method `name` from a predeclared interface
 * it satisfies (8.5): a derived or built-in method. */
static bool pred_provides(Checker *k, TypeId t, Sym name)
{
    static const PredIface pis[] = { PI_EQ, PI_ORD, PI_CLONE, PI_HASH, PI_FORMAT, PI_ENCODE, PI_DECODE };
    const char *nm = sym(k, name);
    static const char *const names[] = { "eq", "cmp", "clone", "hash", "format", "encode", "decode" };
    for (uint32_t i = 0; i < sizeof pis / sizeof pis[0]; i++)
        if (strcmp(nm, names[i]) == 0
            && satisfies(k->c, vis_file(k), t, type_iface(k->c, 0, pis[i], NULL, 0)))
            return true;
    return false;
}

/* `x.hash(...)` of a generated or built-in `hash` in a program without
 * std/hash: `hash` takes a `Hasher` (8.5), which only std/hash declares,
 * so no call can pass one. A `type-mismatch` at the call, not a missing
 * method. */
static bool hash_without_hasher(Checker *k, Sym name)
{
    return !k->c->prog->hasher_decl && strcmp(sym(k, name), "hash") == 0;
}


/* Names other languages give lazy views and iterators of a collection. */
static bool is_view_chain_name(const char *n)
{
    static const char *const names[] = {"filter", "map", "where", "iter", "iter_mut",
                                        "values_mut", "filter_map", "take_while", "skip"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strcmp(n, names[i]) == 0)
            return true;
    return false;
}

/* `T has no method m`, saying when `m` is `hash` that std/hash, which
 * declares the `Hasher` it takes, is not imported (8.5). */
void no_method(Checker *k, NodeId at, TypeId t, Sym name)
{
    if (hash_without_hasher(k, name))
        kerr(k, at, "unknown-member", "`%s` has no method `hash`: `hash` takes the `Hasher` that std/hash "
             "declares, and no module of this program imports std/hash", tname(k, t));
    else if (is_view_chain_name(sym(k, name)))
        /* A chained view of a collection cannot be returned (7.6): point to
         * the loop that changes the entries in place (item 19). */
        kerr(k, at, "unknown-member", "`%s` has no method `%s`: a method cannot return a view of "
             "its receiver (7.6); loop over it instead, `for (mut v in xs) { if (...) { ... } }`, "
             "or `for (k, mut v in m)` for a map", tname(k, t), sym(k, name));
    else
        kerr(k, at, "unknown-member", "`%s` has no method `%s`", tname(k, t), sym(k, name));
}
static TypeId bad_hash_call(Checker *k, NodeId e)
{
    bad_call(k, e);
    kerr(k, e, "type-mismatch", "`hash` takes one argument, the `Hasher` to write into, which std/hash "
         "declares; no module of this program imports std/hash");
    return bad(k, e);
}

static TypeId check_method_on(Checker *k, NodeId e, NodeId callee, TypeId raw, TypeId bt, NodeId targs_at,
                              TypeId expected);

static TypeId check_value_method(Checker *k, NodeId e, NodeId callee, NodeId targs_at, TypeId expected)
{
    Compiler *c = k->c;
    const Node *cn = ast_node(k->ast, callee);
    {
        NodeId saved_receiver = k->lexical_receiver;
        k->lexical_receiver = cn->a;
        TypeId raw = find_type(k, check_expr(k, cn->a, TY_NONE));
        k->lexical_receiver = saved_receiver;
        note_value_use(k, cn->a, MU_BORROW);  /* a receiver: unless `move self` (check_call_to) */
        if (raw == TY_ERROR)
            return bad_call(k, e);
        {
            TypeId r = check_reference_method(k, e, callee, raw, targs_at);
            if (r)
                return r;
        }
        /* Nothing reaches through a box or a handle (3.4, 3.5): a method
         * of the value is called on `*b`. */
        TypeId bt = find_type(k, auto_deref(k, cn->a, raw));
        if (type_kind(c, bt) == TY_VAR && (is_untyped(k, cn->a) || var_class(k, bt) != VC_ANY)) {
            /* An untyped constant receiver takes its default type (2.7):
             * `3.cmp(4)` is i64's, `1.5.eq(x)` f64's. So does a value
             * whose type is still only an untyped literal's, such as a
             * local `let a = 1.5;` no earlier use has typed, for the uses
             * after the call too. */
            unify(k, bt, var_class(k, bt) == VC_FLOAT ? TY_F64 : TY_I64);
            bt = find_type(k, bt);
        }
        /* Which method a name finds is decided on the receiver's type as
         * known here (8.2 rule 3): an open one is cannot-infer-type. */
        if (!type_decidable(k, cn->a, bt))
            return bad(k, e);
        return check_method_on(k, e, callee, raw, bt, targs_at, expected);
    }
}

/* The method call e, `recv.m(args)`, on a receiver of type bt (raw before
 * auto-deref): of a distinct type, also through bt's underlying type when
 * the method is one of a predeclared interface of it (3.3). */
static TypeId check_method_on(Checker *k, NodeId e, NodeId callee, TypeId raw, TypeId bt, NodeId targs_at,
                              TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *cn = ast_node(k->ast, callee);
    if (type_is_transparent_refinement(c, bt)) {
        TypeId b = type_refinement_base(c, bt);
        record_coerce(k, cn->a, bt, b);
        bt = b;
    }
    {
        {
            BuiltinSig bs;
            bool integer = type_kind(c, bt) == TY_PARAM && param_provides_pred(k, bt, PI_INTEGER);
            if (builtin_call_sig_of(c, bt, cn->b, integer, &bs))
                return check_table_method(k, e, callee, bt, &bs, targs_at);
        }
        {
            TypeId r = check_ptr_method(k, e, callee, bt, targs_at);
            if (!r)
                r = check_to_array(k, e, callee, bt, targs_at, expected);
            if (!r && type_kind(c, type_underlying(c, bt)) == TY_VECTOR
                && strcmp(sym(k, cn->b), "store") == 0) {
                uint32_t na = ast_list_len(k->ast, n->b);
                const uint32_t *args = ast_list(k->ast, n->b);
                TypeId u = type_underlying(c, bt);
                TypeId lane = type_elem(c, u);
                if (na != 2) {
                    kerr(k, e, "type-mismatch", "`store` takes 2 arguments");
                    return bad_call(k, e);
                }
                if (ast_node(k->ast, args[0])->kind != N_MUT_ARG) {
                    kerr(k, args[0], "missing-mut-marker", "`store` requires `mut` on its slice argument");
                    check_expr(k, args[0], TY_NONE);
                } else {
                    NodeId inner = ast_node(k->ast, args[0])->a;
                    bool saved_mut = k->in_mut_arg;
                    k->in_mut_arg = true;
                    TypeId st = find_type(k, check_expr(k, inner, type_slice(c, lane, true)));
                    k->in_mut_arg = saved_mut;
                    if (st != TY_ERROR && type_kind(c, st) == TY_SLICE
                        && !(type_get(c, st)->flags & TYF_MUT)
                        && ast_node(k->ast, inner)->kind == N_INDEX) {
                        st = type_slice(c, type_elem(c, st), true);
                        set_type(k, inner, st);
                    }
                    if (st != TY_ERROR && !coerce_to(k, inner, st, type_slice(c, lane, true)))
                        report_mismatch(k, inner, st, type_slice(c, lane, true), "type-mismatch");
                }
                check_expect(k, args[1], TY_I64);
                k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, BM_VEC_STORE, 0 };
                return set_type(k, e, TY_VOID);
            }
            if (r)
                return r;
        }
        if (type_kind(c, bt) == TY_RANGE || type_kind(c, bt) == TY_VIEW) {
            no_method(k, callee, bt, cn->b);
            return bad_unresolved_method_call(k, e, targs_at);
        }
        {
            TypeId r = check_view_maker(k, e, callee, bt, expected, targs_at);
            if (r)
                return r;
        }
        if (type_kind(c, bt) == TY_FORMATTER)
            return check_formatter_method(k, e, callee, targs_at, expected);
        if (bt == TY_ANYERROR && strcmp(sym(k, cn->b), "holds") == 0) {
            /* `e.holds[E]()` (9.5): whether the original error has type E. */
            if (!targs_at || ast_list_len(k->ast, ast_node(k->ast, targs_at)->b) != 1) {
                kerr(k, e, "type-argument-count", "`holds` takes one type argument: `holds[E]()`");
                return bad_call(k, e);
            }
            NodeId target = ast_list(k->ast, ast_node(k->ast, targs_at)->b)[0];
            TypeId et = resolve_local_type(k, target);
            po_check(c, k->ast, target, et, false, "a type argument");
            if (ast_list_len(k->ast, n->b) != 0) {
                kerr(k, e, "type-mismatch", "`holds` takes no arguments");
                return bad_call(k, e);
            }
            if (et == TY_ERROR)
                return bad(k, e);
            k->t->res[n->a] = (Res){ RES_BUILTIN_METHOD, BM_ERROR_IS, et };
            return set_type(k, e, TY_BOOL);
        }
        if (strcmp(sym(k, cn->b), "format") == 0 && builtin_format(k, bt))
            return check_builtin_format(k, e, callee, bt, targs_at);
        {
            /* The methods of `str` and `[]u8` (std.md 3), which std/prelude
             * declares on its aliases `Str` and `Bytes`. */
            DeclId owner = builtin_method_owner(c, bt, cn->b);
            if (!owner && type_kind(c, bt) == TY_SLICE && find_type(k, type_elem(c, bt)) == TY_U8)
                owner = c->prog->bytes_owner;
            DeclId md = owner ? lookup_method(c, owner, cn->b) : 0;
            if (md && has_self(c, md)) {
                call_visible(k, callee, md);
                return check_method_call(k, e, md, bt, cn->a, targs_at, expected);
            }
        }
        if (type_kind(c, bt) == TY_SLICE) {
            no_method(k, callee, bt, cn->b);
            return bad_unresolved_method_call(k, e, targs_at);
        }
        TypeKind bk = type_kind(c, bt);
        if (type_is_integer(bt) || bt == TY_CHAR || bt == TY_BOOL || type_is_float(bt) || bt == TY_STR
            || bt == TY_VOID) {
            TypeId r = builtin_pred_method(k, e, callee, bt, targs_at);
            if (r)
                return r;
        }
        if ((bk == TY_ARRAY || bk == TY_TUPLE) && pred_provides(k, bt, cn->b)) {
            /* Arrays and tuples conform to Eq, Ord, Clone by their
             * elements (8.5). */
            const char *m = sym(k, cn->b);
            if (strcmp(m, "hash") == 0 && c->prog->hasher_decl) {
                /* `x.hash(mut h)`: each element's hash in order (8.5). */
                if (targs_at) {
                    kerr(k, targs_at, "type-argument-count", "`hash` has no type parameters");
                    return bad_call(k, e);
                }
                k->t->res[callee] = (Res){ RES_BUILTIN_METHOD, BM_HASH, 0 };
                if (ast_list_len(k->ast, n->b) != 1) {
                    bad_call(k, e);
                    kerr(k, e, "type-mismatch", "`hash` takes one argument, the `Hasher`");
                    return bad(k, e);
                }
                purity_call(k, e, NF_PURE);
                check_arg(k, ast_list(k->ast, n->b)[0], decl_get(c, c->prog->hasher_decl)->type, PM_MUT, false, 0);
                return set_type(k, e, TY_VOID);
            }
            bool cmp = strcmp(m, "cmp") == 0;
            bool ok = strcmp(m, "clone") == 0 ? true
                    : strcmp(m, "eq") == 0 || cmp ? supports(k, cmp ? BOP_LT : BOP_EQ, bt, 1) : false;
            TypeId r = ok ? builtin_pred_method(k, e, callee, bt, targs_at) : 0;
            if (r) {
                defer(k, strcmp(m, "clone") == 0 ? DF_CLONE : cmp ? DF_COMPARE_ORD : DF_COMPARE, e, cn->a);
                return r;
            }
            if (hash_without_hasher(k, cn->b))
                return bad_hash_call(k, e);
            not_implemented(c, k->ast, e, "this method of an array or tuple of these elements");
            return bad(k, e);
        }
        if ((bk == TY_VECTOR || bk == TY_MATRIX || bk == TY_COMPLEX || bk == TY_OPTIONAL)
            && pred_provides(k, bt, cn->b)) {
            /* `eq` (and `clone` of plain values) of vectors, matrices,
             * complex numbers and optionals (8.5): part by part with each
             * part's `eq`. */
            const char *m = sym(k, cn->b);
            bool ok = strcmp(m, "clone") == 0 ? bk == TY_OPTIONAL || type_class(c, bt) == TC_PLAIN
                                              : strcmp(m, "eq") == 0;
            TypeId r = ok ? builtin_pred_method(k, e, callee, bt, targs_at) : 0;
            if (r) {
                if (bk == TY_OPTIONAL && strcmp(m, "eq") == 0)
                    defer(k, DF_COMPARE, e, cn->a);
                if (bk == TY_OPTIONAL && strcmp(m, "clone") == 0)
                    defer(k, DF_CLONE, e, cn->a);
                return r;
            }
            if (hash_without_hasher(k, cn->b))
                return bad_hash_call(k, e);
            not_implemented(c, k->ast, e, "this method of an optional");
            return bad(k, e);
        }
        if (bk == TY_TILE)
            return check_tile_method(k, e, callee, bt, cn->b, targs_at);
        if (bk == TY_DYN) {
            /* A method of the interface, through its table (8.6). */
            IfaceMethod im;
            if (!iface_method(c, type_elem(c, bt), bt, cn->b, &im) || !im.has_self) {
                no_method(k, callee, bt, cn->b);
                return bad_call(k, e);
            }
            if (targs_at) {
                kerr(k, targs_at, "type-argument-count", "`%s` has no type parameters", sym(k, cn->b));
                return bad_call(k, e);
            }
            if (type_fn_param_mode(c, im.type, 0) == PM_MUT && !(type_get(c, bt)->flags & TYF_MUT))
                kerr(k, e, "mut-of-immutable", "`%s` changes its receiver, which `%s` cannot: only a "
                     "`dyn mut` value can", sym(k, cn->b), tname(k, bt));
            k->t->res[n->a] = (Res){ RES_DYN_METHOD, cn->b, 0 };
            CallTo ct = { .name = cn->b, .purity = im.purity, .sig = im.type, .recv = cn->a, .dyn = true };
            return check_call_to(k, e, &ct);
        }
        if (bk == TY_PARAM) {
            /* A method that the parameter's constraints provide (8.4). */
            IfaceMethod im;
            if (!param_method(k, bt, cn->b, &im) || !im.has_self) {
                if (hash_without_hasher(k, cn->b))
                    kerr(k, callee, "unknown-member", "`%s` has no method `hash`: `hash` takes the `Hasher` that "
                         "std/hash declares, and no module of this program imports std/hash", tname(k, bt));
                else
                    kerr(k, callee, "unknown-member", "`%s` has no method `%s`: its constraints do not provide one",
                         tname(k, bt), sym(k, cn->b));
                return bad_call(k, e);
            }
            return check_constraint_call(k, e, &im, cn->b, cn->a, targs_at, expected);
        }
        if (bk == TY_STRUCT || bk == TY_ENUM || bk == TY_UNION || bk == TY_DISTINCT) {
            DeclId owner = type_decl(c, bt);
            if (decl_get(c, owner)->generic)
                owner = decl_get(c, owner)->generic;
            DeclId md = lookup_method(c, owner, cn->b);
            if (md && md == decl_get(c, owner)->drop) {
                kerr(k, callee, "drop-called-directly", "`drop` is called only by the compiler: it cannot be called directly");
                return bad_call(k, e);
            }
            if (md && owner == c->prog->map_decl && !strcmp(sym(k, cn->b), "get") && bk == TY_STRUCT) {
                const Decl *inst = decl_get(c, type_decl(c, bt));
                if (inst->targs && type_class(c, find_type(k, inst->targs[1])) >= TC_OWNED) {
                    kerr(k, callee, "move-out-of-place", "`Map.get` requires a copyable value type (plain, `str`, or `shared`); for owned values use `get_ref` or `with`");
                    return bad_call(k, e);
                }
            }
            if (md && has_self(c, md)) {
                call_visible(k, callee, md);
                program_resolve_decl(c, md);
                /* Visibility was recorded above; test only the prefix here,
                 * so a private generic method is not mistaken for a missing
                 * one (or replaced by Plain's built-in clone). */
                bool lacks = decl_get(c, md)->nprefix
                    && method_signature(c, vis_file(k), bt, md) == TY_ERROR;
                if (lacks && cn->b == intern(&c->names, "clone", 5) && type_class(c, bt) == TC_PLAIN) {
                    /* A Plain type whose arguments do not satisfy the
                     * constraints of its declared `clone` does not
                     * declare one: it is copied (8.5). Open, an instance
                     * may have the method, and lowering decides
                     * (clone_method). */
                    TypeId r = builtin_pred_method(k, e, callee, bt, targs_at);
                    if (r) {
                        if (type_is_open(c, bt))
                            purity_call(k, e, 0);
                        return r;
                    }
                }
                if (lacks) {
                    /* A constrained method (4.3) that this instantiation lacks. */
                    kerr(k, callee, "unknown-member", "`%s` has no method `%s`: its type arguments do not "
                         "satisfy the method's constraints", tname(k, bt), sym(k, cn->b));
                    return bad_call(k, e);
                }
                return check_method_call(k, e, md, bt, cn->a, targs_at, expected);
            }
            TypeId ft = md ? 0 : closure_field(k, bt, cn->b);
            if (ft) {
                /* `e.f(args)` calls the closure in field f (5.8). */
                return check_value_call(k, e, field_access(k, callee, raw));
            }
            if (md) {
                note_use(c, k->ast, callee, md);
                kerr(k, callee, "unknown-member", "`%s` is an associated function of `%s`: call it as `%s.%s()`",
                     sym(k, cn->b), tname(k, bt), tname(k, bt), sym(k, cn->b));
            } else if (pred_provides(k, bt, cn->b)) {
                bool builtin = bk == TY_DISTINCT || strcmp(sym(k, cn->b), "clone") == 0
                               || (strcmp(sym(k, cn->b), "eq") == 0 && bk == TY_ENUM);
                TypeId r = builtin ? builtin_pred_method(k, e, callee, bt, targs_at) : 0;
                if (r && bk == TY_DISTINCT && strcmp(sym(k, cn->b), "clone") == 0)
                    defer(k, DF_CLONE, e, cn->a);
                if (r)
                    return r;
                if (hash_without_hasher(k, cn->b))
                    return bad_hash_call(k, e);
                not_implemented(c, k->ast, e, "derived and built-in methods");
                return bad(k, e);
            } else
                no_method(k, callee, bt, cn->b);
            return bad_unresolved_method_call(k, e, targs_at);
        }
        if (pred_provides(k, bt, cn->b)) {
            if (hash_without_hasher(k, cn->b))
                return bad_hash_call(k, e);
            not_implemented(c, k->ast, e, "this built-in method");
            return bad(k, e);
        }
        /* A primitive, `str`, array, tuple, vector, ... without the method
         * (4.3). */
        no_method(k, callee, bt, cn->b);
        return bad_unresolved_method_call(k, e, targs_at);
    }
}

/* Whether d is std/math's `truncate` or `try_as`, which take one written
 * type argument, the target, and infer the operand's (std.md 13.3). */
static bool math_target_fn(Checker *k, DeclId d)
{
    Compiler *c = k->c;
    const Decl *dp = decl_get(c, d);
    if (dp->kind != DK_FN || dp->owner || dp->ntparams != 2 || !file_in_std(c, dp->file))
        return false;
    const char *s = sym(k, dp->name);
    return !strcmp(s, "truncate") || !strcmp(s, "try_as");
}

/* `math.truncate[T](x)` or `math.try_as[T](x)`: T written, x's type
 * inferred; try_as needs `x as T` to be valid (5.6). */
static TypeId check_target_call(Checker *k, NodeId e, DeclId d, TypeId expected)
{
    (void)expected;
    Compiler *c = k->c;
    const Node *cn = ast_node(k->ast, ast_node(k->ast, e)->a);
    TypeId to = resolve_local_type(k, ast_list(k->ast, cn->b)[0]);
    if (to == TY_ERROR)
        return bad_call(k, e);
    /* The source type is the argument's (5.6): the argument is checked
     * first, an untyped constant taking `i64` or `f64`. */
    const Node *n = ast_node(k->ast, e);
    if (ast_list_len(k->ast, n->b) != 1 || ast_node(k->ast, ast_list(k->ast, n->b)[0])->kind == N_MUT_ARG) {
        bad_call(k, e);
        kerr(k, e, "type-mismatch", "`%s` takes 1 argument", sym(k, decl_get(c, d)->name));
        return bad(k, e);
    }
    NodeId a = ast_list(k->ast, n->b)[0];
    uint8_t uc = untyped_const_arg(k, a, 0);
    TypeId xt = uc ? (uc == VC_FLOAT ? TY_F64 : TY_I64) : 0;
    if (xt)
        check_expect(k, a, xt);
    else
        xt = zonk(k, find_type(k, check_expr(k, a, TY_NONE)), 0);
    if (xt == TY_ERROR)
        return bad(k, e);
    note_value_use(k, a, MU_BORROW);
    CallTo ct = { .d = d, .name = decl_get(c, d)->name, .written = true };
    ct.targs = arena_alloc(&c->arena, 3 * sizeof *ct.targs);
    ct.targs[0] = to;
    ct.targs[1] = xt;
    ct.sig = type_subst(c, decl_get(c, d)->type, d, ct.targs, 2);
    call_effects(k, e, d);
    use_generic(k, e, n->a, d, ct.targs);
    k->uses.items[k->uses.len - 1].written = true;
    TypeId rt = set_type(k, e, type_fn_ret(c, ct.sig));
    if (!strcmp(sym(k, ct.name), "try_as") && rt != TY_ERROR) {
        TypeId from = find_type(k, ct.targs[1]);
        if (type_kind(c, from) == TY_VAR)
            from = zonk(k, from, 0);
        if (type_kind(c, from) != TY_VAR && from != TY_ERROR && !cast_valid(k, from, to)) {
            kerr(k, e, "invalid-conversion", "`%s` cannot be converted to `%s`", tname(k, from), type_name(c, to));
            return bad(k, e);
        }
    }
    return rt;
}

/* `f[T](args)`, `T.f[U](args)` or `recv.m[T](args)`: explicit type
 * arguments (8.2). */
static TypeId check_index_call(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    NodeId callee = n->a;
    const Node *cn = ast_node(k->ast, callee);
    const Node *bn = ast_node(k->ast, cn->a);
    if (bn->kind != N_NAME && bn->kind != N_MEMBER)
        return check_value_call(k, e, check_expr(k, callee, TY_NONE));
    Path p = resolve_path(k, cn->a);
    switch (p.kind) {
    case P_ERROR:
        return bad_call(k, e);
    case P_VALUE:
        if (bn->kind == N_MEMBER)
            return check_value_method(k, e, cn->a, callee, expected);
        break;
    case P_BUILTIN:
        if (p.id == BI_TAKE || p.id == BI_REPLACE || p.id == BI_SWAP || p.id == BI_SHARE || p.id == BI_UNSHARE
            || p.id == BI_VOLATILE_LOAD || p.id == BI_VOLATILE_STORE) {
            /* They take their type from their first argument (5.10). */
            kerr(k, callee, "type-argument-count", "this builtin takes its type from its first argument, and no "
                 "type argument is written for it (5.10)");
            return bad_call(k, e);
        }
        if (p.id == BI_INT_TO_PTR || p.id == BI_PTR_CAST || p.id == BI_BITCAST) {
            /* `int_to_ptr[T](n)` and the like (13.1); a pointer's target
             * may be `c_void`, not bitcast's. */
            TypeId targ = TY_ERROR;
            if (ast_list_len(k->ast, cn->b) == 1)
                targ = p.id == BI_BITCAST ? resolve_local_type(k, ast_list(k->ast, cn->b)[0])
                                          : resolve_local_target(k, ast_list(k->ast, cn->b)[0]);
            else
                kerr(k, callee, "type-argument-count", "this builtin takes one type argument");
            return check_ptr_builtin(k, e, (Builtin)p.id, targ);
        }
        if (p.id == BI_SHARED_FROM_RAW || p.id == BI_SHARED_PEEK_RAW || p.id == BI_SHARED_INTO_RAW) {
            /* `shared_from_raw[T](p)`, `shared_into_raw[T](s)` (13.6). */
            TypeId targ = TY_ERROR;
            if (ast_list_len(k->ast, cn->b) == 1)
                targ = resolve_local_type(k, ast_list(k->ast, cn->b)[0]);
            else
                kerr(k, callee, "type-argument-count", "this builtin takes one type argument");
            return check_raw_ref_builtin(k, e, (Builtin)p.id, targ);
        }
        break;
    case P_PARAM_FN: {
        IfaceMethod im;
        constrained_static_method(k, p.type, p.id, &im);
        k->t->type[bn->a] = p.type;
        return check_constraint_call(k, e, &im, (Sym)p.id, 0, callee, expected);
    }
    case P_DECL: {
        const Decl *dp = decl_get(c, p.id);
        if (dp->kind != DK_FN)
            break;
        k->t->res[callee] = (Res){ RES_DECL, p.id, 0 };
        if (dp->ntparams == dp->nprefix) {
            kerr(k, callee, "type-argument-count", "`%s` is not generic", sym(k, dp->name));
            /* 8.2 reads unwanted type arguments as absent. Keep the
             * parameter context, result type and other call diagnostics. */
            CallTo ct = { .d = p.id, .name = dp->name };
            ct.sig = generic_sig(k, p.id, p.type, e, &ct.targs);
            return check_call_to(k, e, &ct);
        }
        if (math_target_fn(k, p.id)) {
            if (ast_list_len(k->ast, cn->b) == 1)
                return check_target_call(k, e, p.id, expected);
            /* The source type is the argument's, never written (5.6). */
            kerr(k, callee, "type-argument-count", "`%s` takes one type argument, its target: `%s[T](x)`",
                 sym(k, dp->name), sym(k, dp->name));
            return bad_call(k, e);
        }
        TypeId *args = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *args);
        ResolveEnv env;
        resolve_env(k, &env);
        env.writer_call_args = callee;
        if ((dp->nprefix && !owner_args(k, p.type, dp->nprefix, args))
            || !resolve_type_args(c, &env, callee, p.id, dp->nprefix, args))
            return bad_call(k, e);
        CallTo ct = { .d = p.id, .name = dp->name, .targs = args, .written = true };
        ct.sig = type_subst(c, decl_get(c, p.id)->type, p.id, args, decl_get(c, p.id)->ntparams);
        return check_call_to(k, e, &ct);
    }
    default:
        break;
    }
    /* `G[args](...)` and the like: a value call, reported there. */
    return check_value_call(k, e, check_expr(k, callee, TY_NONE));
}

static TypeId check_call_(Checker *k, NodeId e, TypeId expected);

/* Collection select (11.5) uses the visible method pair, not the module
 * that implements it. As for a normal call, a bound or a dyn interface
 * supplies the signatures when no concrete receiver is known. */
static TypeId select_method(Checker *k, TypeId recv, const char *name)
{
    Compiler *c = k->c;
    Sym member = intern(&c->names, name, strlen(name));
    TypeKind kind = type_kind(c, recv);
    TypeId sig;
    DeclId d;
    if (kind == TY_PARAM || kind == TY_DYN) {
        IfaceMethod im;
        bool found = kind == TY_PARAM ? param_method(k, recv, member, &im)
                     : iface_method(c, type_elem(c, recv), recv, member, &im);
        if (!found || !im.has_self)
            return TY_ERROR;
        sig = im.type;
        d = im.decl;
    } else {
        d = find_method(c, vis_file(k), recv, member, &sig);
        if (!d || !has_self(c, d))
            return TY_ERROR;
    }
    if (d && decl_get(c, d)->ntparams != decl_get(c, d)->nprefix)
        return TY_ERROR;
    return sig;
}

static bool select_std_type(Checker *k, TypeId t, TypeKind kind, const char *module, const char *name)
{
    if (type_kind(k->c, t) != kind)
        return false;
    const Decl *d = decl_get(k->c, type_decl(k->c, t));
    return !strcmp(sym(k, d->name), name) && !strcmp(sym(k, module_get(k->c, d->module)->path), module);
}

static bool selectable(Checker *k, TypeId recv)
{
    Compiler *c = k->c;
    TypeId plain = select_method(k, recv, "wait_event");
    TypeId timed = select_method(k, recv, "wait_for_event");
    if (plain == TY_ERROR || timed == TY_ERROR || type_fn_param_count(c, plain) != 1
        || type_fn_param_count(c, timed) != 2 || type_fn_param_mode(c, plain, 0) != PM_MUT
        || type_fn_param_mode(c, timed, 0) != PM_MUT || type_fn_param_mode(c, timed, 1) != PM_BORROW
        || !select_std_type(k, type_fn_param(c, timed, 1), TY_DISTINCT, "std/time", "Duration"))
        return false;
    TypeId result = type_fn_ret(c, plain), poll = type_fn_ret(c, timed);
    return type_kind(c, result) == TY_ERRUNION && type_kind(c, poll) == TY_ERRUNION
           && select_std_type(k, type_err(c, result), TY_STRUCT, "std/runtime", "Cancelled")
           && type_err(c, poll) == type_err(c, result)
           && type_kind(c, type_elem(c, poll)) == TY_OPTIONAL
           && type_elem(c, type_elem(c, poll)) == type_elem(c, result);
}

/* A call; its block argument (5.15) goes to the callee's block parameter
 * (check_call_to), and any other callee has none: `type-mismatch` at
 * `do`, and nothing about the block's parameters. */
static TypeId check_call(Checker *k, NodeId e, TypeId expected)
{
    TypeId t = check_call_(k, e, expected);
    const Node *call = ast_node(k->ast, e);
    if ((call->flags & NF_SELECT_EXPR) && find_type(k, t) != TY_ERROR) {
        Res r = k->t->res[call->a];
        NodeId receiver = ast_node(k->ast, call->a)->a;
        if ((r.kind != RES_METHOD && r.kind != RES_CONSTRAINT_METHOD && r.kind != RES_DYN_METHOD)
            || !selectable(k, zonk(k, k->t->type[receiver], 0)))
            kerr(k, e, "type-mismatch", "select requires mutable wait_event() and wait_for_event(time.Duration) "
                 "methods returning T ! runtime.Cancelled and ?T ! runtime.Cancelled");
    }
    NodeId blk = ast_node(k->ast, e)->c;
    if (blk && k->t->res[blk].kind != RES_CLOSURE) {
        if (find_type(k, t) != TY_ERROR)
            kerr(k, blk, "type-mismatch", "this callee has no block parameter to take this block");
        k->t->res[blk] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
    }
    return t;
}

static TypeId check_refine_check(Checker *k, NodeId e, DeclId rd)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    Decl *dp = decl_get(c, rd);
    uint32_t na = ast_list_len(k->ast, n->b);
    if (na != 1 || n->c) {
        for (uint32_t i = 0; i < na; i++) {
            NodeId a = ast_list(k->ast, n->b)[i];
            check_expr(k, ast_node(k->ast, a)->kind == N_MUT_ARG ? ast_node(k->ast, a)->a : a, TY_NONE);
        }
        kerr(k, e, "type-mismatch", "refinement `check` requires one base value");
        return bad(k, e);
    }
    NodeId arg = ast_list(k->ast, n->b)[0];
    if (ast_node(k->ast, arg)->kind == N_MUT_ARG) {
        kerr(k, arg, "type-mismatch", "refinement `check` requires a by-value argument");
        return bad(k, e);
    }
    TypeId base = type_kind(c, dp->type) == TY_SLICE
        ? type_slice(c, type_elem(c, dp->type), (type_get(c, dp->type)->flags & TYF_MUT) != 0)
        : type_underlying(c, dp->type);
    check_expect(k, arg, base);
    k->t->res[n->a] = (Res){ RES_BUILTIN, BI_REFINE_CHECK, rd };
    return set_type(k, e, type_optional(c, dp->type));
}

static TypeId check_refine_edit(Checker *k, NodeId e, bool recoverable)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *blk = ast_node(k->ast, n->c);
    uint32_t na = ast_list_len(k->ast, n->b);
    uint32_t np = ast_list_len(k->ast, blk->a);
    if (na != 1 || np != 1) {
        kerr(k, e, "invalid-edit", "`edit` requires one `mut` refined place and one `do (mut draft)` parameter");
        k->t->res[n->c] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
        return bad(k, e);
    }
    NodeId arg = ast_list(k->ast, n->b)[0];
    const Node *an = ast_node(k->ast, arg);
    NodeId dp_node = ast_list(k->ast, blk->a)[0];
    const Node *dp = ast_node(k->ast, dp_node);
    Sym dname = dp->a ? dp->a : (dp->b && ast_node(k->ast, dp->b)->kind == N_NAME ? ast_node(k->ast, dp->b)->a : 0);
    if (an->kind != N_MUT_ARG || !(dp->flags & NF_MUT) || !dname) {
        kerr(k, e, "invalid-edit", "`edit` requires `edit(mut target) do (mut draft) { ... }`");
        k->t->res[n->c] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
        return bad(k, e);
    }
    bool saved_mut = k->in_mut_arg;
    k->in_mut_arg = true;
    TypeId ty = find_type(k, check_expr(k, an->a, TY_NONE));
    k->in_mut_arg = saved_mut;
    if (ty == TY_ERROR) {
        k->t->res[n->c] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
        return bad(k, e);
    }
    if (type_kind(c, ty) != TY_DISTINCT || !decl_get(c, type_decl(c, ty))->is_refinement) {
        kerr(k, an->a, "invalid-edit", "`edit` target must be a refined integer or struct place");
        k->t->res[n->c] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
        return bad(k, e);
    }
    if (place_status(k, an->a, NULL) != PS_MUTABLE) {
        kerr(k, an->a, "assign-to-immutable", "cannot edit an immutable place");
    }
    TypeId draft_ty = type_underlying(c, ty);
    scope_open(k);
    uint32_t draft_id = add_local(k, dname, draft_ty, dp_node, LK_VALUE, true);
    declare(k, dname, draft_id, dp_node);
    k->t->res[dp_node] = (Res){ RES_LOCAL, draft_id, 0 };
    k->t->type[dp_node] = draft_ty;
    check_block(k, blk->b, false);
    scope_close(k);
    k->t->res[n->a] = (Res){ RES_BUILTIN, recoverable ? BI_REFINE_TRY_EDIT : BI_REFINE_EDIT, type_decl(c, ty) };
    k->t->res[e] = (Res){ RES_LOCAL, draft_id, 0 };
    k->t->res[n->c] = (Res){ RES_CLOSURE, UINT32_MAX, 0 };
    return set_type(k, e, recoverable ? TY_BOOL : TY_VOID);
}

static TypeId check_call_(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    const Node *cn = ast_node(k->ast, n->a);
    k->priv_at = 0;
    if (n->c && cn->kind == N_NAME) {
        const char *nm = sym(k, cn->a);
        uint32_t dummy_l;
        if ((!strcmp(nm, "edit") || !strcmp(nm, "try_edit")) && !lookup_local(k, cn->a, &dummy_l)) {
            NameRef nr = lookup_file_name(c, k->file, cn->a);
            if (nr.kind == NK_NONE)
                return check_refine_edit(k, e, nm[0] == 't');
        }
    }
    if (is_simd_constructor(k, n->a)) {
        TypeId t = resolve_local_type(k, n->a);
        if (t == TY_ERROR) {
            for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++) {
                NodeId a = ast_list(k->ast, n->b)[i];
                check_expr(k, ast_node(k->ast, a)->kind == N_MUT_ARG ? ast_node(k->ast, a)->a : a, TY_NONE);
            }
            return bad(k, e);
        }
        return simd_broadcast(k, e, t);
    }
    if (cn->kind == N_NAME || cn->kind == N_MEMBER) {
        NodeId saved = k->callee_path;
        k->callee_path = n->a;
        Path p = resolve_path(k, n->a);
        k->callee_path = saved;
        switch (p.kind) {
        case P_ERROR:
            for (uint32_t i = 0; i < ast_list_len(k->ast, n->b); i++) {
                NodeId a = ast_list(k->ast, n->b)[i];
                check_expr(k, ast_node(k->ast, a)->kind == N_MUT_ARG ? ast_node(k->ast, a)->a : a, TY_NONE);
            }
            return bad(k, e);
        case P_BUILTIN:
            if (p.id == BI_REFINE_CHECK)
                return check_refine_check(k, e, (DeclId)p.type);
            if (p.id == BI_VEC_FROM_ARRAY || p.id == BI_VEC_LOAD || p.id == BI_VEC_STORE
                || p.id == BI_VEC_ZIP_LO || p.id == BI_VEC_ZIP_HI
                || p.id == BI_VEC_SQRT || p.id == BI_VEC_ABS || p.id == BI_VEC_FLOOR
                || p.id == BI_VEC_MIN || p.id == BI_VEC_MAX)
                return simd_vec_ctor(k, e, (Builtin)p.id, p.type);
            if (p.id == BI_TILE_ZERO || p.id == BI_TILE_FILL || p.id == BI_TILE_LOAD
                || p.id == BI_TILE_LOAD_T || p.id == BI_TILE_LOAD_OR || p.id == BI_TILE_LOAD_T_OR
                || p.id == BI_TILE_LOAD_PACKED || p.id == BI_TILE_LOAD_T_PACKED)
                return check_tile_ctor(k, e, (Builtin)p.id, p.type);
            return check_builtin_call(k, e, (Builtin)p.id, expected);
        case P_DECL:
            if (decl_get(c, p.id)->kind == DK_FN)
                return check_fn_call(k, e, p.id, p.type, expected);
            if (decl_get(c, p.id)->kind == DK_LET || decl_get(c, p.id)->kind == DK_VAR
                || decl_get(c, p.id)->kind == DK_ONCE_LET || decl_get(c, p.id)->kind == DK_TASK_LOCAL)
                return check_value_call(k, e, check_expr(k, n->a, TY_NONE));   /* a function value */
            kerr(k, n->a, "type-mismatch", "this is not a function");
            return bad(k, e);
        case P_PARAM_FN: {
            IfaceMethod im;
            constrained_static_method(k, p.type, p.id, &im);
            k->t->type[cn->a] = p.type;
            return check_constraint_call(k, e, &im, (Sym)p.id, 0, 0, expected);
        }
        case P_PRED_METHOD:
            return check_pred_path_call(k, e, p.type, (Sym)p.id);
        case P_LOCAL:
            return check_value_call(k, e, check_expr(k, n->a, TY_NONE));
        case P_VALUE:
            break;
        case P_VARIANT:
            return check_variant_call(k, e, p.type, p.id);
        case P_TYPE:
            if (is_simd_type(c, p.type))
                return simd_broadcast(k, e, p.type);    /* 3.3: `f32x3(0)` */
            kerr(k, n->a, "type-mismatch", "this is not a function");
            return bad(k, e);
        default:
            kerr(k, n->a, "type-mismatch", "this is not a function");
            return bad(k, e);
        }
    }
    if (cn->kind == N_INDEX)
        return check_index_call(k, e, expected);
    if (cn->kind == N_MEMBER)
        return check_value_method(k, e, n->a, 0, expected);
    if (cn->kind == N_DOT_NAME)
        return check_dot_call(k, e, expected);
    return check_value_call(k, e, check_expr(k, n->a, TY_NONE));
}

/* ---- if expressions ------------------------------------------------------------------------- */


/* Joins the arms of a `match` expression without an expected type (5.12):
 * the first arm whose type is not `never` and that is not an untyped
 * constant gives the type, and each other arm of another type is
 * `branch-type-mismatch`: at that arm, or, for constants before it that
 * cannot take the type, once at the arm that gives it. */
static TypeId join_arms(Checker *k, const NodeId *br, uint32_t nb)
{
    int gi = -1;
    for (uint32_t i = 0; i < nb && gi < 0; i++) {
        TypeId bt = find_type(k, k->t->type[br[i]]);
        if (bt && bt != TY_ERROR && bt != TY_NEVER && !is_untyped(k, br[i]))
            gi = (int)i;
    }
    if (gi < 0)
        return 0;
    TypeId t = find_type(k, k->t->type[br[gi]]);
    bool err = false, pre = false;
    for (uint32_t i = 0; i < nb; i++) {
        TypeId bt = find_type(k, k->t->type[br[i]]);
        if ((int)i == gi || bt == TY_NEVER)
            continue;
        if (!bt || bt == TY_ERROR) {
            err = true;
        } else if ((int)i < gi) {
            if (!unify(k, bt, t) && !coerce_optional(k, br[i], bt, t))
                pre = err = true;
        } else if (!unify(k, t, bt) && !coerce_optional(k, br[i], bt, t)) {
            kerr(k, br[i], "branch-type-mismatch", "the branches have types `%s` and `%s`", tname(k, t),
                 tname(k, bt));
            err = true;
        }
    }
    if (pre)
        kerr(k, br[gi], "branch-type-mismatch", "a constant arm cannot take the type `%s`", tname(k, t));
    return err ? TY_ERROR : t;
}

/* Joins branch types without an expected type (5.12). */
TypeId join_branches(Checker *k, const NodeId *br, uint32_t nb, TypeId expected, NodeId at)
{
    TypeId t = 0;
    bool err = false;
    TypeId alt = k->coalesce_alt;
    k->coalesce_alt = 0;
    if (alt && expected) {
        /* `o ?? (if (c) p else q)` with `p, q: ?T`: a `?T` (5.5). */
        bool all = true, any = false;
        for (uint32_t i = 0; i < nb && all; i++) {
            TypeId bt = find_type(k, k->t->type[br[i]]);
            if (bt == TY_NEVER)
                continue;
            if (!bt || bt == TY_ERROR || type_kind(k->c, bt) == TY_VAR || !unify(k, bt, alt))
                all = false;
            else
                any = true;
        }
        if (all && any)
            return alt;
    }
    if (!expected) {
        TypeId j = join_arms(k, br, nb);
        if (j)
            return j;
    }
    for (uint32_t i = 0; i < nb; i++) {
        TypeId bt = find_type(k, k->t->type[br[i]]);
        if (!bt || bt == TY_ERROR) {
            err = true;
            continue;
        }
        if (bt == TY_NEVER)
            continue;
        if (expected) {
            if (!coerce_to(k, br[i], bt, expected)) {
                report_mismatch(k, br[i], bt, expected, "type-mismatch");
                err = true;
            } else if (is_untyped(k, br[i])) {
                /* A value-fit failure makes the conditional typeless too
                 * (5.12). Keep the literal's existing deferred diagnostic
                 * at its own span, but suppress dependent conversions now. */
                TypeId ct = find_type(k, bt);
                ConstValue cv;
                if (type_kind(k->c, ct) != TY_VAR && !exact_to_cv(k, k->t->exact[br[i]], ct, &cv))
                    err = true;
            }
            continue;
        }
        if (!t) {
            t = bt;
        } else if (!unify(k, t, bt)) {
            kerr(k, br[i], "branch-type-mismatch", "the branches have types `%s` and `%s`", tname(k, t),
                 tname(k, bt));
            err = true;
        }
    }
    (void)at;
    if (err)
        return TY_ERROR;
    if (expected)
        return expected;
    return t ? t : TY_NEVER;
}

/* join_branches with an expected type, for the branches of an `if` or
 * `match` expression that is a borrowed argument when `lend`: a branch
 * that is a reference is lent as its target, as it would be there alone
 * (5.12, 7.3). */
TypeId join_lent_branches(Checker *k, const NodeId *br, uint32_t nb, TypeId expected, NodeId at, bool lend)
{
    bool ba = k->borrowed_arg, ma = k->move_arg;
    if (lend) {
        k->borrowed_arg = true;
        k->move_arg = false;
    }
    TypeId t = join_branches(k, br, nb, expected, at);
    k->borrowed_arg = ba;
    k->move_arg = ma;
    return t;
}

/* The value of condition n of an untyped `if` (5.9), into *out: true
 * when n is built only from literals, untyped `const`s and operators, so
 * that its value is known while the `if` is checked. */
static bool untyped_cond(Checker *k, NodeId n, bool *out, int depth)
{
    Compiler *c = k->c;
    const Node *nd = ast_node(k->ast, n);
    uint16_t f = k->t->flags[n];
    if (depth > 200 || !(f & NFL_CONST) || (f & NFL_BAD))
        return false;
    switch (nd->kind) {
    case N_PAREN:
        return untyped_cond(k, nd->a, out, depth + 1);
    case N_BOOL_LIT:
        *out = nd->op != 0;
        return true;
    case N_UNARY:
        if (nd->op != UOP_NOT || !untyped_cond(k, nd->a, out, depth + 1))
            return false;
        *out = !*out;
        return true;
    case N_NAME: case N_MEMBER: {
        /* A `const` without a type whose value is a `bool`. */
        Res r = k->t->res[n];
        if (r.kind != RES_DECL || !(f & NFL_DONE) || k->t->konst[n].kind != CV_BOOL)
            return false;
        const Decl *dp = decl_get(c, r.id);
        if (dp->kind != DK_CONST || dp->whole || ast_node(file_ast(c, dp->file), dp->node)->b)
            return false;
        *out = k->t->konst[n].mag != 0;
        return true;
    }
    case N_BINARY: {
        BinaryOp op = (BinaryOp)nd->op;
        bool a, b;
        if (op == BOP_AND || op == BOP_OR || ((op == BOP_EQ || op == BOP_NE)
                                              && untyped_cond(k, nd->a, &a, depth + 1))) {
            if (!untyped_cond(k, nd->a, &a, depth + 1) || !untyped_cond(k, nd->b, &b, depth + 1))
                return false;
            *out = op == BOP_AND ? a && b : op == BOP_OR ? a || b : op == BOP_EQ ? a == b : a != b;
            return true;
        }
        if (!is_cmp(op) || !is_untyped(k, nd->a) || !is_untyped(k, nd->b))
            return false;
        int r = exact_cmp(c, k->t->exact[nd->a], k->t->exact[nd->b]);
        *out = op == BOP_EQ ? r == 0 : op == BOP_NE ? r != 0 : op == BOP_LT ? r < 0
             : op == BOP_LE ? r <= 0 : op == BOP_GT ? r > 0 : r >= 0;
        return true;
    }
    default:
        return false;
    }
}

/* Joins the branches of an `if` chain without an expected type (5.12).
 * An `if` that is the `else` branch is one branch with the type of its
 * own branches, so the chain is joined from its end, two branches at a
 * time, and a mismatch with an inner `if` is reported once, at its `if`. */
static TypeId join_if_chain(Checker *k, NodeId e, const NodeId *br, uint32_t na)
{
    const Node *n = ast_node(k->ast, e);
    TypeId t = find_type(k, k->t->type[br[na]]);
    NodeId at = br[na];
    for (uint32_t i = na; i-- > 0;) {
        TypeId bt = find_type(k, k->t->type[br[i]]);
        if (!bt || bt == TY_ERROR || !t || t == TY_ERROR) {
            t = TY_ERROR;
        } else if (bt == TY_NEVER) {
            /* t stays the type of the rest */
        } else if (t == TY_NEVER) {
            t = bt;
        } else if (unify(k, bt, t)) {
            t = find_type(k, bt);
        } else if (coerce_optional(k, br[i], bt, t)) {
            /* t stays ?U */
        } else if (coerce_optional(k, br[i + 1], t, bt)) {
            t = bt;
        } else {
            kerr(k, at, "branch-type-mismatch", "the branches have types `%s` and `%s`", tname(k, bt),
                 tname(k, t));
            t = TY_ERROR;
        }
        at = ast_list(k->ast, n->a)[i];
    }
    return t;
}

static bool is_bare_null(const Ast *ast, NodeId e)
{
    while (ast_node(ast, e)->kind == N_PAREN)
        e = ast_node(ast, e)->a;
    return ast_node(ast, e)->kind == N_NULL_LIT;
}

static TypeId check_if_expr(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    uint32_t na = ast_list_len(k->ast, n->a);
    NodeId *br = arena_alloc(&c->arena, (na + 2) * sizeof *br);
    bool *deferred_null = arena_alloc(&c->arena, (na + 2) * sizeof *deferred_null);
    memset(deferred_null, 0, (na + 2) * sizeof *deferred_null);
    bool cnst = true, lend = k->lend_branches;
    k->lend_branches = false;
    TypeId alt = k->coalesce_alt;
    k->coalesce_alt = 0;
    TypeId want = expected ? find_type(k, expected) : TY_NONE;
    if (want == TY_ERROR)
        want = TY_NONE;
    TypeId first_ty = TY_NONE;
    for (uint32_t i = 0; i < na; i++) {
        NodeId arm = ast_list(k->ast, n->a)[i];
        const Node *an = ast_node(k->ast, arm);
        if (an->flags & NF_LET) {
            struct ArmBinds *ab = if_let_open(k, arm, 0, false);
            k->lend_branches = lend;
            if (!want && is_bare_null(k->ast, an->b)) {
                if (first_ty)
                    check_expr(k, an->b, first_ty);
                else
                    deferred_null[i] = true;
            } else {
                check_expr(k, an->b, want);
                if (!want && !first_ty) {
                    TypeId bt = find_type(k, k->t->type[an->b]);
                    if (bt && bt != TY_ERROR && bt != TY_NEVER && !is_untyped(k, an->b))
                        first_ty = bt;
                }
            }
            if_let_close(k, ab);
            br[i] = an->b;
            cnst = false;
            continue;
        }
        check_condition(k, an->a);
        k->lend_branches = lend;
        if (!want && is_bare_null(k->ast, an->b)) {
            if (first_ty)
                check_expr(k, an->b, first_ty);
            else
                deferred_null[i] = true;
        } else {
            check_expr(k, an->b, want);
            if (!want && !first_ty) {
                TypeId bt = find_type(k, k->t->type[an->b]);
                if (bt && bt != TY_ERROR && bt != TY_NEVER && !is_untyped(k, an->b))
                    first_ty = bt;
            }
        }
        br[i] = an->b;
        cnst &= is_const(k, an->a) && is_const(k, an->b);
    }
    k->lend_branches = lend;
    if (!want && is_bare_null(k->ast, n->b)) {
        if (first_ty)
            check_expr(k, n->b, first_ty);
        else
            deferred_null[na] = true;
    } else {
        check_expr(k, n->b, want);
        if (!want && !first_ty) {
            TypeId bt = find_type(k, k->t->type[n->b]);
            if (bt && bt != TY_ERROR && bt != TY_NEVER && !is_untyped(k, n->b))
                first_ty = bt;
        }
    }
    br[na] = n->b;
    cnst &= is_const(k, n->b);
    if (!want) {
        for (uint32_t i = 0; i <= na; i++) {
            if (deferred_null[i]) {
                k->lend_branches = lend;
                check_expr(k, br[i], first_ty);
                cnst = false;
            }
        }
    }
    if (cnst) {
        /* Untyped (5.9): the conditions are known and every branch is
         * untyped; the value is the chosen branch's, typed by the use. */
        int chosen = -1;
        bool untyped = true;
        for (uint32_t i = 0; i <= na && untyped; i++)
            untyped = is_untyped(k, br[i]);
        for (uint32_t i = 0; i < na && untyped && chosen < 0; i++) {
            bool v;
            NodeId cond = ast_node(k->ast, ast_list(k->ast, n->a)[i])->a;
            if (!untyped_cond(k, cond, &v, 0))
                untyped = false;
            else if (v)
                chosen = (int)i;
        }
        if (untyped) {
            Exact v = k->t->exact[br[chosen < 0 ? na : (uint32_t)chosen]];
            for (uint32_t i = 0; i <= na; i++)
                consume(k, br[i]);
            TypeId t = new_var(k, v.is_float ? VC_FLOAT : VC_INT);
            if (want && !unify(k, t, want)) {
                kerr(k, e, "type-mismatch", "expected `%s`, found a constant", tname(k, want));
                return bad(k, e);
            }
            set_type(k, e, t);
            mark_untyped(k, e, v);
            return t;
        }
    }
    k->coalesce_alt = alt;
    TypeId t = want ? join_lent_branches(k, br, na + 1, want, e, lend) : join_if_chain(k, e, br, na);
    k->coalesce_alt = 0;
    set_type(k, e, t);
    if (t != TY_ERROR && cnst)
        mark_const(k, e);
    return t;
}

/* ---- Optionals and errors (5.5, chapter 9) ----------------------------------------- */

/* `null`: a value of the expected optional type, or of the optional
 * success type of an expected error union (3.10 rule 7 then applies). */
static TypeId check_null(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    TypeId want = expected ? find_type(k, expected) : TY_NONE;
    if (want == TY_ERROR)
        return bad(k, e);
    if (want && type_kind(c, want) == TY_ERRUNION) {
        TypeId s = find_type(k, type_elem(c, want));
        if (type_kind(c, s) == TY_OPTIONAL || type_kind(c, s) == TY_VAR)
            want = s;
    }
    /* What `null` stands for is a decision on the expected type, through
     * `!`: an open one is cannot-infer-type (8.2). */
    if (want && !type_decidable(k, e, want))
        return bad(k, e);
    want = want ? find_type(k, want) : TY_NONE;
    if (!want || type_kind(c, want) != TY_OPTIONAL) {
        if (want)
            kerr(k, e, "type-mismatch", "`null` is a value of optional types, not of `%s`", tname(k, want));
        else
            kerr(k, e, "type-mismatch", "`null` needs an expected optional type");
        return bad(k, e);
    }
    ConstValue v = { 0 };
    v.kind = CV_AGGREGATE;      /* the zero value: absent */
    const_done(k, e, v);
    return set_type(k, e, want);
}

/* Whether e is the literal `null`, in parentheses or not. */
static bool is_null_lit(Checker *k, NodeId e)
{
    for (int guard = 0; guard < 1000 && ast_node(k->ast, e)->kind == N_PAREN; guard++)
        e = ast_node(k->ast, e)->a;
    return ast_node(k->ast, e)->kind == N_NULL_LIT;
}

/* `a ?? b` (5.5): a must be a `?T`; b is a `T`, giving a `T`, or a `?T`,
 * giving a `?T`. */
static TypeId check_coalesce(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    TypeId lt = check_expr(k, n->a, TY_NONE);
    if (!type_decidable(k, n->a, lt))
        bad(k, n->a);
    lt = find_type(k, lt);
    if (lt == TY_ERROR) {
        check_expr(k, n->b, TY_NONE);
        return bad(k, e);
    }
    if (type_kind(c, lt) != TY_OPTIONAL) {
        kerr(k, e, "coalesce-not-optional", "the left operand of `??` must be an optional, found `%s`%s",
             tname(k, lt), type_kind(c, lt) == TY_ERRUNION ? "; handle an error union with `catch`" : "");
        check_expr(k, n->b, TY_NONE);
        return bad(k, e);
    }
    TypeId inner = type_elem(c, lt);
    NodeId bx = n->b;
    for (int g = 0; g < 1000 && ast_node(k->ast, bx)->kind == N_PAREN; g++)
        bx = ast_node(k->ast, bx)->a;
    uint16_t bk = ast_node(k->ast, bx)->kind;
    k->coalesce_alt = bk == N_IF_EXPR || bk == N_MATCH_EXPR ? lt : 0;
    TypeId rt = check_expr(k, n->b, inner);
    k->coalesce_alt = 0;
    TypeId frt = find_type(k, rt);
    if (frt == TY_ERROR)
        return bad(k, e);
    if (frt == TY_NEVER || coerce_to(k, n->b, rt, inner))
        return set_type(k, e, inner);
    if (unify(k, rt, lt))
        return set_type(k, e, lt);
    report_mismatch(k, n->b, rt, inner, "type-mismatch");
    return bad(k, e);
}

/* Reports `exit-from-defer` for a `return`, `fail` or `try` inside a
 * deferred statement (6.8). */
static void no_exit_from_defer(Checker *k, NodeId at, const char *what)
{
    if (k->defer_depth)
        kerr(k, at, "exit-from-defer", "%s cannot leave a deferred statement", what);
}

/* Reports an error at the last token of node `node`: the location of an
 * unwrap of `try` (9.3). */
static void kerr_end(Checker *k, NodeId node, const char *slug, const char *fmt, ...) BHOPC_PRINTF(4, 5);
static void kerr_end(Checker *k, NodeId node, const char *slug, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Span s = ast_span(k->ast, node);
    uint32_t off = s.end > s.start ? s.end - 1 : s.start, line, col;
    source_line_col(k->c, s.file, off, &line, &col);
    diag_report(k->c, SEV_ERROR, slug, s.file, off, s.end, line, col, "%s", buf);
}

/* An `error-type-mismatch` of an unwrap at node `node`, held until the
 * operand of the outermost `try` is checked (check_try): with a `try`
 * nested in that operand it is not reported (9.3). */
static void try_hold(Checker *k, NodeId node, const char *fmt, ...) BHOPC_PRINTF(3, 4);
static void try_hold(Checker *k, NodeId node, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    struct TryHeld h = { node, arena_strndup(&k->c->arena, buf, strlen(buf)) };
    vec_push(&k->c->arena, &k->try_held, h);
}

/* The conversion of an error of type `from` into the function's error type
 * `to` at an unwrap of `try` or at `fail` (9.3, 9.5), stored in *out for
 * lowering: RES_NONE. Error types must match; conversions are explicit.
 * Reports `error-type-mismatch` at `at`; for an unwrap (at_end) it is at
 * its last token, and held for check_try to report (try_hold). */
static bool error_conv_into(Checker *k, NodeId at, bool at_end, TypeId from, TypeId to, Res *out)
{
    *out = (Res){ 0 };
    from = find_type(k, from);
    to = find_type(k, to);
    if (from == TY_ERROR || to == TY_ERROR || from == TY_NEVER)
        return true;
    if (unify(k, from, to))
        return true;
    if (to == TY_ANYERROR) {
        /* No implicit conversion to `Error`: it is written,
         * `Error.from[E](e)` (9.5). */
        if (at_end)
            try_hold(k, at, "`%s` does not convert to `Error` implicitly: convert it "
                     "where it is handled, `catch (e) fail Error.from[%s](e)` (9.5)", tname(k, from), tname(k, from));
        else
            kerr(k, at, "error-type-mismatch", "`%s` does not convert to `Error` implicitly: write "
                 "`Error.from[%s](e)` (9.5)", tname(k, from), tname(k, from));
        return false;
    }
    if (at_end)
        try_hold(k, at, "an error of type `%s` cannot be returned as `%s`",
                 tname(k, from), tname(k, to));
    else
        kerr(k, at, "error-type-mismatch", "an error of type `%s` cannot be returned as `%s`", tname(k, from),
             tname(k, to));
    return false;
}

/* The same for `fail`, recorded on its node. */
static bool error_conv(Checker *k, NodeId at, TypeId from, TypeId to)
{
    return error_conv_into(k, at, false, from, to, &k->t->res[at]);
}

/* The error type of the function's result, or 0 when its result is not an
 * error union. */
static TypeId fn_error_type(Checker *k)
{
    if (!k->fn)
        return 0;
    TypeId r = find_type(k, k->ret);
    return type_kind(k->c, r) == TY_ERRUNION ? type_err(k->c, r) : 0;
}

static void check_try_context(Checker *k, NodeId e, TypeId fe)
{
    if (k->contract)
        kerr(k, e, "contract-leaves-clause", "`try` cannot leave an `assert`");
    else if (k->defer_depth)
        no_exit_from_defer(k, e, "`try`");
    else if (!fe)
        kerr(k, e, "propagate-outside-error-union", "`try` needs a function that returns an error union");
}

void check_for_result(Checker *k, NodeId s, TypeId ret)
{
    bool propagate = (ast_node(k->ast, s)->flags & NF_TRY_FOR) != 0;
    if (ret == TY_ERROR)
        return;
    if (type_kind(k->c, ret) != TY_ERRUNION) {
        if (propagate)
            kerr(k, s, "try-without-error", "this traversal is infallible");
        return;
    }
    if (!propagate) {
        kerr(k, s, "unused-result", "handle the traversal error with `try for` or an explicit method call");
        return;
    }
    if (k->in_parallel) {
        kerr(k, s, "parallel-control-flow", "`try for` cannot leave a `parallel` body");
        return;
    }
    TypeId fe = fn_error_type(k);
    check_try_context(k, s, fe);
    if (fe && !k->contract && !k->defer_depth) {
        Res conv;
        error_conv_into(k, s, false, type_err(k->c, ret), fe, &conv);
    }
    TypeId value = type_elem(k->c, ret);
    if (value != TY_VOID && value != TY_NEVER)
        kerr(k, s, "unused-result", "the traversal returns an unused success value");
}

/* `try e` (9.3). The operand is checked with try_depth raised: check_expr
 * then unwraps each error union in it that its context uses as a value
 * (try_unwrap), the operand itself always. */
static TypeId check_try(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    bool nested = k->try_depth > 0;
    bool was_converting = k->try_converts;
    TypeId fe = fn_error_type(k);
    uint32_t nested_before = k->try_nested, held = k->try_held.len;
    if (k->in_parallel) {
        kerr(k, e, "parallel-control-flow", "`try` cannot leave a `parallel` body");
        return bad(k, e);
    }
    if (nested) {
        k->try_nested++;
        kerr(k, e, "try-without-error", "this `try` is inside the operand of another `try`, which already "
             "unwraps everything in it");
    } else {
        k->try_converts = !k->contract && !k->defer_depth && fe;
    }
    /* The operand is unwrapped whatever is expected of `try e`, which is
     * never an error union itself: an expected union asks for its success
     * type of the operand. */
    TypeId want = expected ? find_type(k, expected) : TY_NONE;
    bool want_success = want && type_kind(c, want) == TY_ERRUNION;
    if (want_success)
        want = type_elem(c, want);
    uint32_t before = k->try_unwraps;
    k->try_depth++;
    k->force_unwrap = true;
    TypeId t = check_expr(k, n->a, want);
    k->force_unwrap = false;
    k->try_depth--;
    /* A `try` that is `try-without-error` has no type and reports no
     * other error of its own; nor does one with a `try` in its operand,
     * which uses that `try` (9.3). */
    if (nested)
        return bad(k, e);
    k->try_converts = was_converting;
    bool uses_try = k->try_nested != nested_before;
    k->try_nested = nested_before;
    if (uses_try) {
        k->try_held.len = held;
        return bad(k, e);
    }
    if (t != TY_ERROR && k->try_unwraps == before) {
        k->try_held.len = held;
        kerr(k, e, "try-without-error", "nothing in the operand of `try` is an error union used as a value%s",
             type_kind(c, find_type(k, t)) == TY_OPTIONAL ? "; an optional is handled with `??` or `if let`" : "");
        return bad(k, e);
    }
    check_try_context(k, e, fe);
    for (uint32_t i = held; i < k->try_held.len; i++)
        kerr_end(k, k->try_held.items[i].at, "error-type-mismatch", "%s", k->try_held.items[i].msg);
    k->try_held.len = held;
    if (t == TY_ERROR)
        return bad(k, e);
    /* The unwrapped value is checked against U, never against U ! E: a
     * type still open here is equated with U, where the check of `try e`
     * against the union would equate it with the whole union (9.3). */
    if (want_success && is_var(k, t))
        unify(k, t, want);
    if (k->t->flags[n->a] & NFL_CONST)
        mark_const(k, e);
    return set_type(k, e, t);
}

/* Inside the operand of `try`: when node e, of type t, is an error union
 * that its context uses as a value, unwraps it (9.3). `keep`: the context
 * takes the union as it is (the left of `catch`, a `match` operand, a
 * place); `force`: e is the operand of `try`. An expected error union
 * also takes it as it is. Each nested union is taken apart, layer by
 * layer, and its error converted into the function's error type. Returns
 * the type e's context sees. */
static TypeId try_unwrap(Checker *k, NodeId e, TypeId t, TypeId expected, bool keep, bool force)
{
    Compiler *c = k->c;
    TypeId ft = find_type(k, t);
    uint32_t max = 1;           /* one layer, the outer one (9.3) */
    if (k->subst && k->generic) {
        /* An instance unwraps what its definition does, as many layers:
         * a value of a type parameter's type, or one expected as a type
         * parameter, is decided there (9.3, OC14). */
        const CheckedBody *g = generic_body(c, k->generic);
        if (g) {
            const Unwrap *gu = body_unwrap(g, e);
            if (!gu || type_kind(c, ft) != TY_ERRUNION)
                return t;
            max = gu->layers;
            keep = force = false;
            expected = TY_NONE;
        }
    }
    if (keep)
        return t;
    if (!force && expected && type_kind(c, find_type(k, expected)) == TY_ERRUNION)
        return t;
    /* Whether e is unwrapped is decided on its type as known here (9.3). */
    if (!type_decidable(k, e, ft))
        return bad(k, e);
    if (type_kind(c, ft) != TY_ERRUNION)
        return t;
    Unwrap u = { .raw = t };
    TypeId fe = k->try_converts ? fn_error_type(k) : 0;
    while (type_kind(c, ft) == TY_ERRUNION && u.layers < max) {
        if (fe)
            error_conv_into(k, e, true, type_err(c, ft), fe, &u.conv[u.layers]);
        u.layers++;
        ft = find_type(k, type_elem(c, ft));
    }
    k->try_unwraps++;
    k->t->type[e] = ft;
    k->t->flags[e] |= NFL_UNWRAP;
    if (k->body) {
        vec_push(&c->arena, &k->body->unwraps, u);
        u32map_put(&c->arena, &k->body->unwrap_at, e, k->body->unwraps.len);
    }
    return ft;
}

/* `fail e` (9.2), as a statement or an expression of type `never`. */
void check_fail(Checker *k, NodeId s)
{
    const Node *n = ast_node(k->ast, s);
    if (k->in_parallel) {
        kerr(k, s, "parallel-control-flow", "`fail` cannot leave a `parallel` body");
        check_expr(k, n->a, TY_NONE);
        return;
    }
    if (k->contract) {
        kerr(k, s, "contract-leaves-clause", "`fail` cannot leave an `assert`");
        check_expr(k, n->a, TY_NONE);
        return;
    }
    no_exit_from_defer(k, s, "`fail`");
    TypeId fe = fn_error_type(k);
    if (!fe) {
        kerr(k, s, "fail-outside-error-union", "`fail` needs a function that returns an error union");
        check_expr(k, n->a, TY_NONE);
        return;
    }
    TypeId got = check_expr(k, n->a, fe);
    TypeId f = find_type(k, got);
    if (f == TY_VOID) {
        kerr(k, n->a, "type-mismatch", "this expression has no value");
        return;
    }
    if (type_kind(k->c, fe) == TY_OPTIONAL && coerce_optional(k, n->a, got, fe))
        return;
    error_conv(k, s, got, fe);
}

/* `e catch (err) handler` (9.4). Where a `?T` (or `?T ! F`) is expected
 * for an e of type `T ! E`, the `catch` has type `?T`: its success value
 * is wrapped and the handler is checked against `?T`, so `catch null`
 * works. An expected type still open is not optional (8.2). */
static TypeId check_catch(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    k->keep_union = true;       /* taken as it is inside `try` (9.3) */
    TypeId lt = find_type(k, check_expr(k, n->a, TY_NONE));
    /* Whether it is an error union is decided on its type as known here
     * (8.2): an open one is cannot-infer-type. */
    if (!type_decidable(k, n->a, lt))
        lt = TY_ERROR;
    bool ok = lt != TY_ERROR && type_kind(c, lt) == TY_ERRUNION;
    if (lt != TY_ERROR && !ok)
        kerr(k, e, "catch-not-error-union", "the left operand of `catch` must be an error union, found `%s`",
             tname(k, lt));
    TypeId vt = ok ? type_elem(c, lt) : TY_ERROR;
    if (ok && expected) {
        TypeId want = find_type(k, expected);
        if (type_kind(c, want) == TY_ERRUNION)
            want = find_type(k, type_elem(c, want));
        TypeId fv = find_type(k, vt);
        if (type_kind(c, want) == TY_OPTIONAL && type_kind(c, fv) != TY_OPTIONAL && fv != TY_NEVER
            && unify(k, fv, find_type(k, type_elem(c, want))))
            vt = want;
    }
    scope_open(k);
    uint32_t l = UINT32_MAX;
    Sym bind = n->b ? ast_node(k->ast, n->b)->a : 0;
    if (bind && !(sym_len(&c->names, bind) == 1 && sym(k, bind)[0] == '_')) {
        l = add_local(k, bind, ok ? type_err(c, lt) : TY_ERROR, e, LK_VALUE, false);
        k->t->res[e] = (Res){ RES_LOCAL, l, 0 };
        declare(k, bind, l, n->b);
    }
    if (ast_node(k->ast, n->c)->kind == N_BLOCK)
        check_block(k, n->c, true);     /* must not complete: kir_check_body */
    else
        check_expect(k, n->c, ok ? vt : lt == TY_ERROR ? TY_NONE : lt);   /* 9.4 */
    if (l != UINT32_MAX && k->local_uses.items[l] == 0)
        kerr(k, n->b, "unused-binding", "the binding `%s` is never used", sym(k, bind));
    scope_close(k);
    return ok ? set_type(k, e, vt) : bad(k, e);
}

/* `a!`, and a link `a?` of an optional chain (5.5): the value inside the
 * optional a, which is a place when a is. */
static TypeId check_unwrap(Checker *k, NodeId e)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    bool link = (n->flags & NF_CHAIN) != 0;
    TypeId t = check_expr(k, n->a, TY_NONE);
    /* Whether the operand is an optional is decided on its type as known
     * here (8.2): an open one is cannot-infer-type. */
    if (!type_decidable(k, n->a, t) || find_type(k, t) == TY_ERROR)
        return bad(k, e);
    t = find_type(k, t);
    note_value_use(k, n->a, MU_BORROW);      /* the base of a place, as for a field */
    if (type_kind(c, t) == TY_OPTIONAL)
        return set_type(k, e, type_elem(c, t));
    TypeId callable = (type_kind(c, t) == TY_SHARED || type_kind(c, t) == TY_ONCE_FN) ? find_type(k, type_elem(c, t)) : t;
    if (!link && (type_kind(c, callable) == TY_FN || type_kind(c, callable) == TY_EXTFN)) {
        Span operand = ast_span(k->ast, n->a);
        const SourceFile *source = operand.file < c->files.len ? c->files.items[operand.file] : NULL;
        /* Quote a short, single-line operand without flooding the diagnostic
         * for a multiline function literal or a large expression. */
        if (source && operand.start < operand.end && operand.end <= source->len
            && operand.end - operand.start <= 80
            && !memchr(source->text + operand.start, '\n', operand.end - operand.start)
            && !memchr(source->text + operand.start, '\r', operand.end - operand.start))
            kerr(k, e, "unwrap-non-optional", "`!` is applied to function `%.*s`, which is not optional; "
                 "it applies before the call, so call the function without `!`",
                 (int)(operand.end - operand.start), source->text + operand.start);
        else
            kerr(k, e, "unwrap-non-optional", "`!` is applied to a function of type `%s`, which is not optional; "
                 "it applies before the call, so call the function without `!`", tname(k, t));
    } else if (!link)
        kerr(k, e, "unwrap-non-optional", "`!` unwraps an optional, and `%s` is not one%s", tname(k, t),
             type_kind(c, t) == TY_ERRUNION ? "; reach the value of an error union with `try` or `catch`" : "");
    else if (type_kind(c, t) == TY_ERRUNION)
        kerr(k, e, "chain-on-error-union", "`?.` and `?[` apply to optionals, and `%s` is an error union; "
             "reach its value with `try` (`try f().b`) or `catch`", tname(k, t));
    else
        kerr(k, e, "chain-on-non-optional", "`?.` and `?[` apply to optionals, and `%s` is not one; use `.` "
             "or `[`", tname(k, t));
    return bad(k, e);
}

/* An optional chain (5.5): the postfix expression a whose links `x?`
 * end it with `null`. Its type is an optional of a's, never nested, or
 * `void`. */
static TypeId check_chain(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, e);
    /* The expected type does not flow into the chain: a `?U` could come
     * from a last operation of type U or `?U` (5.5). The chain's value
     * converts to it afterwards. */
    (void)expected;
    TypeId t = check_expr(k, n->a, TY_NONE);
    if (!type_decidable(k, n->a, t))
        bad(k, n->a);
    TypeId f = find_type(k, t);
    if (f == TY_ERROR)
        return bad(k, e);
    if (f == TY_VOID || f == TY_NEVER)
        return set_type(k, e, TY_VOID);
    /* Flattened when the last operation's type is an optional as known
     * here; one still open is an error above (5.5, 8.2). An instance flattens as its generic definition did,
     * where a type parameter is no optional (OC14). */
    bool flat = type_kind(c, f) == TY_OPTIONAL;
    if (k->subst && k->generic) {
        const CheckedBody *g = generic_body(c, k->generic);
        if (g && g->node_type[e])
            flat = g->node_type[e] == g->node_type[n->a];
    }
    if (flat)
        return set_type(k, e, t);
    return set_type(k, e, type_optional(c, t));
}

/* ---- The dispatcher -------------------------------------------------------------------------- */

static TypeId check_expr_body(Checker *k, NodeId e, TypeId expected);

/* Checks e with k->site at e, for the equations its check makes
 * (VarBind.site). */
TypeId check_expr(Checker *k, NodeId e, TypeId expected)
{
    NodeId site = k->site;
    k->site = e;
    TypeId t = check_expr_body(k, e, expected);
    k->site = site;
    return t;
}

static TypeId check_expr_body(Checker *k, NodeId e, TypeId expected)
{
    Compiler *c = k->c;
    bool keep_union = k->keep_union, force_unwrap = k->force_unwrap, lend = k->lend_branches;
    k->keep_union = k->force_unwrap = k->lend_branches = false;
    if (!enter(k, e))
        return bad(k, e);
    const Node *n = ast_node(k->ast, e);
    TypeId t = TY_ERROR;
    uint32_t lanes = c->lane_errors, counts = c->count_errors, uses = k->uses.len;
    switch (n->kind) {
    case N_INT_LIT: {
        Exact v;
        if (!int_literal_exact(c, n->a, (n->flags & NF_BYTE) != 0, &v) || !exact_within_bounds(v)) {
            if (!k->quiet_too_large)
                kerr(k, e, "constant-too-large", "the literal is outside the bounds of exact evaluation "
                 "(integers below 2^512)");
            t = bad(k, e);
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
            break;
        }
        t = set_type(k, e, new_var(k, VC_INT));
        mark_untyped(k, e, v);
        break;
    }
    case N_FLOAT_LIT: {
        Exact v;
        bool parsed = exact_parse_float(c, sym(k, n->a), sym_len(&c->names, n->a), &v);
        v.is_float = true;
        if (!parsed || !exact_within_bounds(v)) {
            if (!k->quiet_too_large)
                kerr(k, e, "constant-too-large", "the literal is outside the bounds of exact evaluation "
                 "(numerator and denominator below 2^2048)");
            t = bad(k, e);
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
            break;
        }
        t = set_type(k, e, new_var(k, VC_FLOAT));
        mark_untyped(k, e, v);
        break;
    }
    case N_CHAR_LIT: {
        ConstValue v = { 0 };
        v.kind = CV_CHAR;
        v.mag = decode_char_literal(c, n->a);
        const_done(k, e, v);
        t = set_type(k, e, TY_CHAR);
        break;
    }
    case N_BOOL_LIT: {
        ConstValue v = { 0 };
        v.kind = CV_BOOL;
        v.mag = n->op != 0;
        const_done(k, e, v);
        t = set_type(k, e, TY_BOOL);
        break;
    }
    case N_STRING_LIT: {
        if (n->op == SK_BYTES) {
            /* `b"..."`: a `[N]u8` of its bytes (2.7). */
            Sym bytes = n->flags & NF_EMBEDDED ? n->a : decode_string_literal(c, n->a);
            const char *bs = sym_text(&c->names, bytes);
            uint32_t len = (uint32_t)sym_len(&c->names, bytes);
            ConstValue *el = arena_alloc(&c->arena, (len + 1) * sizeof *el);
            for (uint32_t i = 0; i < len; i++)
                el[i] = (ConstValue){ .kind = CV_INT, .mag = (uint8_t)bs[i] };
            ConstValue v = { 0 };
            v.kind = CV_AGGREGATE;
            v.elems = el;
            v.nelems = len;
            const_done(k, e, v);
            t = set_type(k, e, type_array(c, TY_U8, len));
            break;
        }
        /* `"..."` is a `str`; `c"..."` a `cstr`, its bytes followed by
         * a NUL (3.8). */
        ConstValue v = { 0 };
        v.kind = CV_STR;
        v.str = n->flags & NF_EMBEDDED ? n->a : decode_string_literal(c, n->a);
        const_done(k, e, v);
        t = set_type(k, e, n->op == SK_C ? TY_CSTR : TY_STR);
        break;
    }
    case N_NULL_LIT:
        t = check_null(k, e, expected);
        break;
    case N_NAME:
        t = check_name(k, e);
        break;
    case N_DOT_NAME:
        t = check_dot_name(k, e, expected);
        break;
    case N_DOT_LIT: {
        TypeId want = shorthand_type(k, expected);
        if (want == TY_ERROR || (want && !type_decidable(k, e, want))) {
            t = bad(k, e);      /* an open expected type is cannot-infer-type (8.2) */
        } else if (want && type_kind(c, want) == TY_PAYLOAD) {
            /* A payload type is a struct (3.3, 5.8). */
            t = check_variant_lit(k, e, want, (uint32_t)type_get(c, want)->n, n->a, want);
        } else if (!want || type_kind(c, want) != TY_STRUCT) {
            kerr(k, e, want ? "type-mismatch" : "missing-expected-type", "`.{ ... }` needs an expected struct type");
            t = lit_without_type(k, e, n->a);
        } else {
            t = check_struct_lit(k, e, want, n->a);
        }
        break;
    }
    case N_PAREN: {
        if (n->op == UOP_DEREF) {
            /* `*r` of a reference, checked again (check_unary). */
            t = check_unary(k, e, expected);
            break;
        }
        k->keep_union = keep_union;
        k->lend_branches = lend;
        t = check_expr(k, n->a, expected);
        set_type(k, e, t);
        if (is_untyped(k, n->a)) {
            consume(k, n->a);
            mark_untyped(k, e, k->t->exact[n->a]);
        } else if (k->t->flags[n->a] & NFL_BAD) {
            k->t->flags[e] |= NFL_CONST | NFL_BAD;
        } else if (is_const(k, n->a)) {
            mark_const(k, e);
        }
        break;
    }
    case N_TUPLE:
        t = check_tuple(k, e, expected);
        /* No element is parameter-only (3.6); an expected type that
         * holds one was reported where it was written. */
        if (t != TY_ERROR && type_po_bad(c, find_type(k, t), false) && expected != TY_ERROR
            && !(expected && type_po_bad(c, find_type(k, expected), false))
            && po_report(c, k->ast, e, type_mentions_var(c, find_type(k, t)) ? 0 : find_type(k, t), "an element"))
            t = bad(k, e);
        break;
    case N_ARRAY_LIT:
        t = check_array_lit(k, e, expected);
        if (t != TY_ERROR && type_po_bad(c, find_type(k, t), false) && expected != TY_ERROR
            && !(expected && type_po_bad(c, find_type(k, expected), false))
            && po_report(c, k->ast, e, type_mentions_var(c, find_type(k, t)) ? 0 : find_type(k, t), "an element"))
            t = bad(k, e);
        break;
    case N_COMPOSITE:
        t = check_composite(k, e, expected);
        break;
    case N_MATCH_EXPR:
        k->lend_branches = lend;
        t = check_match(k, e, expected, true);
        break;
    case N_UNSAFE_EXPR:
        if (k->pure)
            kerr(k, e, "impure-operation", "pure and hermetic code cannot use `unsafe`");
        k->impure_seen = true;
        k->unsafe_depth++;
        t = check_value_block(k, n->a, expected, false);
        k->unsafe_depth--;
        set_type(k, e, t);
        break;
    case N_IF_EXPR:
        k->lend_branches = lend;
        t = check_if_expr(k, e, expected);
        break;
    case N_BINARY:
        t = check_binary(k, e, expected);
        break;
    case N_IS:
        t = check_variant_test(k, e);
        break;
    case N_CAST:
        t = check_cast(k, e);
        break;
    case N_UNARY:
        t = check_unary(k, e, expected);
        break;
    case N_MEMBER:
        t = check_member(k, e, expected);
        break;
    case N_TUPLE_INDEX:
        t = check_tuple_index(k, e);
        break;
    case N_CALL:
        t = check_call(k, e, expected);
        break;
    case N_INDEX:
        t = check_index(k, e);
        break;
    case N_MUT_ARG:
        kerr(k, e, "unexpected-mut-marker", "`mut` is written only on call arguments");
        check_expr(k, n->a, expected);
        t = bad(k, e);
        break;
    case N_RETURN: case N_BREAK: case N_CONTINUE: case N_FAIL:
        check_stmt(k, e);
        t = set_type(k, e, TY_NEVER);
        break;
    case N_RANGE: {
        /* A range value (5.13). */
        TypeId hint = shorthand_type(k, expected);
        TypeId el = check_range_iter(k, e, 0,
            type_kind(c, hint) == TY_RANGE ? type_elem(c, hint) : TY_NONE);
        t = el == TY_ERROR ? bad(k, e) : set_type(k, e, type_range(c, el));
        break;
    }
    case N_FN_LIT:
        t = check_fn_lit(k, e, expected);
        break;
    case N_COALESCE:
        t = check_coalesce(k, e);
        break;
    case N_CATCH:
        t = check_catch(k, e, expected);
        break;
    case N_TRY:
        t = check_try(k, e, expected);
        break;
    case N_UNWRAP:
        t = check_unwrap(k, e);
        break;
    case N_CHAIN:
        t = check_chain(k, e, expected);
        break;
    case N_SPAWN:
        t = check_spawn(k, e);
        break;
    case N_SELF_VALUE:
        if (k->self_local) {
            bool writing = (k->t->flags[e] & NFL_WRITE) || k->in_mut_arg || k->move_arg;
            if (!writer_access(k, e, k->body->locals.items[k->self_local - 1].type)
                || !lexical_access(k, e, k->self_local - 1, writing)) {
                t = bad(k, e);
                break;
            }
            /* The value a `where` predicate tests (14.4). */
            k->t->res[e] = (Res){ RES_LOCAL, k->self_local - 1, 0 };
            k->local_uses.items[k->self_local - 1]++;
            note_capture(k, k->self_local - 1, e);
            t = set_type(k, e, k->body->locals.items[k->self_local - 1].type);
            break;
        }
        kerr(k, e, "self-outside-method", "`self` exists only in a method that declares a receiver");
        t = bad(k, e);
        break;
    case N_SELF_TYPE: {
        /* `Self` alone, as a value (4.5): a type, never a value. */
        ResolveEnv env;
        resolve_env(k, &env);
        if (!env.self_type)
            kerr(k, e, "self-outside-method", "`Self` names the type of a method, an associated function or "
                 "an interface; here there is none");
        else
            kerr(k, e, "type-mismatch", "`Self` is a type, not a value");
        t = bad(k, e);
        break;
    }
    default:
        not_implemented(c, k->ast, e, "this expression");
        t = bad(k, e);
        break;
    }
    if (n->kind == N_MEMBER || n->kind == N_INDEX || n->kind == N_TUPLE_INDEX)
        note_value_use(k, n->a, MU_BORROW);     /* the base of a place */
    if ((n->kind == N_MEMBER && k->t->res[e].kind == RES_FIELD) || n->kind == N_TUPLE_INDEX)
        move_note_part(k, e, n->a);
    if (k->generic && !k->subst && (n->kind == N_MEMBER || n->kind == N_INDEX || n->kind == N_TUPLE_INDEX)
        && (n->kind != N_MEMBER || k->t->res[e].kind == RES_FIELD)) {
        /* A field or element: moving it out is not implemented (check_moves). */
        vec_push(&c->arena, &k->local_refs, e);
        vec_push(&c->arena, &k->local_refs, UINT32_MAX);
    }
    if (t != TY_ERROR && (n->kind == N_CALL || n->kind == N_NAME || n->kind == N_MEMBER || n->kind == N_INDEX))
        if (check_op_use(k, e, t))
            t = bad(k, e);
    if ((c->lane_errors != lanes || c->count_errors != counts) && !k->subst) {
        /* A use that instantiates a generic with a vector lane count
         * outside 2 to 64, or with a count that overflows (8.4). Its
         * instances are not checked again for it (generic_finish). */
        bool lane = c->lane_errors != lanes;
        c->lane_errors = lanes;
        c->count_errors = counts;
        kerr(k, e, lane ? "invalid-builtin-type-argument" : "constant-overflow", "%s",
             lane ? LANE_ERROR_TEXT : COUNT_ERROR_TEXT);
        for (uint32_t i = uses; i < k->uses.len; i++)
            k->uses.items[i].res = 0;
        t = bad(k, e);
    }
    if (k->try_depth && t != TY_ERROR && n->kind != N_TRY)
        t = try_unwrap(k, e, t, expected, keep_union, force_unwrap);
    leave(k);
    return t;
}
