/* Decorators (spec 4.8). See bootstrap/DESIGN.md section 4.12.
 *
 * A decorator is a call the function's body is wrapped in, so bhopc
 * rewrites the syntax tree of each decorated function after
 * program_resolve, before any body is checked, and the checker and the
 * later passes see an ordinary function whose body calls the decorator:
 *
 *   @d(a1, ..., an) fn f(p1, ..., pk) R { B }
 *
 * becomes, in the wrapping form (the decorator's last parameter is
 * `fn() R`),
 *
 *   fn f(p1, ..., pk) R { return d(a1, ..., an, fn() R { B }); }
 *
 * and in the forwarding form (`fn(T1, ..., Tk) R`)
 *
 *   fn f(p1, ..., pk) R {
 *       return d(a1, ..., an, [mut] p1, ..., [mut] pk, fn([mut|move] p1: T1, ...) R { B });
 *   }
 *
 * with `d(...);` in place of the `return` for a `void` function. Several
 * decorators nest from the innermost, the last one written. The new nodes
 * carry the decorator's span, so that the checker reports the call's
 * errors at the decorator. A `self` parameter forwarded to the body is a
 * literal parameter named `self`, which `self` in the body then means
 * (check_fn_lit). Contracts stay on the function, outside every decorator.
 *
 * Only the choice of form needs the decorator's declaration, whose
 * signature program_resolve has resolved; everything else about the call,
 * including names that do not resolve and visibility, is the checker's. */
#include "program.h"
#include "types.h"

#include <string.h>
#include <stdlib.h>

/* What a decorator names: its declaration, or 0 when the checker will
 * report the name; -1 after an error. */
static int64_t decorator_decl(Compiler *c, const Ast *ast, uint32_t file, NodeId an)
{
    Program *p = c->prog;
    const Node *a = ast_node(ast, an);
    uint32_t n = ast_list_len(ast, a->a);
    const Sym *s = ast_list(ast, a->a);
    const char *name = sym_text(&c->names, s[0]);
    if (n > 2) {
        not_implemented(c, ast, an, "a decorator named by a path of more than two names");
        return -1;
    }
    NameRef r = lookup_file_name(c, file, s[0]);
    uint32_t d = 0;
    if (n == 1) {
        if (r.kind == NK_NONE)
            return 0;
        if (r.kind == NK_DECL)
            return r.id;
    } else if (r.kind == NK_MODULE) {
        if (!u32map_get(&p->modules.items[r.id]->names, s[1], &d))
            return 0;
        return d;
    } else if (r.kind == NK_DECL) {
        Decl *td = decl_get(c, r.id);
        if (td->kind == DK_STRUCT || td->kind == DK_ENUM || td->kind == DK_UNION || td->kind == DK_DISTINCT) {
            /* A decorator names a function declared at module level (4.8). */
            diag_at(c, ast, an, "invalid-decorator", "a decorator names a function declared at module level, "
                    "not an associated function or a method of a type, such as `%s.%s`", name,
                    sym_text(&c->names, s[1]));
            return -1;
        }
    } else if (r.kind == NK_NONE) {
        return 0;
    }
    diag_at(c, ast, an, "invalid-decorator", "a decorator names a function, and `%s` is not one", name);
    return -1;
}

/* Matches the type pat of the decorator g's signature against t, fixing
 * g's type parameters in out (4.8). False when they do not match. */
static bool match_type(Compiler *c, TypeId pat, TypeId t, DeclId g, TypeId *out, int depth)
{
    const Type *pp = type_get(c, pat);
    if (pp->kind == TY_PARAM && pp->a == g) {
        if (!out[pp->n])
            out[pp->n] = t;
        return out[pp->n] == t;
    }
    if (pat == t)
        return true;
    const Type *tp = type_get(c, t);
    if (depth > 64 || pp->kind != tp->kind)
        return false;
    switch (pp->kind) {
    case TY_FN: {
        uint32_t n = type_fn_param_count(c, pat);
        if (n != type_fn_param_count(c, t) || !match_type(c, type_fn_ret(c, pat), type_fn_ret(c, t), g, out, depth + 1))
            return false;
        for (uint32_t i = 0; i < n; i++)
            if (type_fn_param_mode(c, pat, i) != type_fn_param_mode(c, t, i)
                || !match_type(c, type_fn_param(c, pat, i), type_fn_param(c, t, i), g, out, depth + 1))
                return false;
        return true;
    }
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, pat);
        if (n != type_list_len(c, t))
            return false;
        for (uint32_t i = 0; i < n; i++)
            if (!match_type(c, type_list(c, pat)[i], type_list(c, t)[i], g, out, depth + 1))
                return false;
        return true;
    }
    case TY_ARRAY: case TY_VECTOR:
        if (pp->n != tp->n || pp->flags != tp->flags)
            return false;
        /* fall through */
    case TY_OPTIONAL: case TY_SLICE: case TY_SHARED: case TY_PTR: case TY_RANGE: case TY_DYN: case TY_VIEW:
        return pp->flags == tp->flags && match_type(c, pp->a, tp->a, g, out, depth + 1);
    case TY_ERRUNION:
        return match_type(c, pp->a, tp->a, g, out, depth + 1)
               && match_type(c, type_err(c, pat), type_err(c, t), g, out, depth + 1);
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        const Decl *pd = decl_get(c, type_decl(c, pat)), *td = decl_get(c, type_decl(c, t));
        if (!pd->generic || pd->generic != td->generic)
            return false;
        for (uint32_t i = 0; i < decl_get(c, pd->generic)->ntparams; i++)
            if (!match_type(c, pd->targs[i], td->targs[i], g, out, depth + 1))
                return false;
        return true;
    }
    default:
        return false;
    }
}

/* The type arguments of decorator d on function f, in form `form` (4.8):
 * d's last parameter must equal the function type of f's written
 * signature in full, `fn() R` in form 1 or `fn(T1, ..., Tk) R` in form 2
 * with their modes, and f's `pure` or `hermetic`, which fixes d's type
 * parameters; then d's result type must equal R. NULL after an error,
 * reported at an once. */
static TypeId *decorator_args(Compiler *c, const Ast *ast, NodeId an, DeclId d, DeclId f, int form)
{
    const Decl *dp = decl_get(c, d);
    const char *dname = sym_text(&c->names, dp->name);
    TypeId *out = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *out);
    memset(out, 0, (dp->ntparams + 1) * sizeof *out);
    TypeId pat = decl_param(c, d, dp->count - 1)->type, ft = decl_get(c, f)->type;
    if (pat == TY_ERROR || ft == TY_ERROR || type_kind(c, ft) != TY_FN)
        return NULL;
    Purity fp = nf_purity(ast_node(file_ast(c, decl_get(c, f)->file), decl_get(c, f)->node)->flags);
    bool ok = type_fn_purity(c, pat) == fp
              && match_type(c, type_fn_ret(c, pat), type_fn_ret(c, ft), d, out, 0);
    uint32_t n = type_fn_param_count(c, pat);
    if (ok)
        ok = n == (form == 2 ? type_fn_param_count(c, ft) : 0);
    for (uint32_t i = 0; ok && i < n; i++)
        ok = type_fn_param_mode(c, pat, i) == type_fn_param_mode(c, ft, i)
             && match_type(c, type_fn_param(c, pat, i), type_fn_param(c, ft, i), d, out, 0);
    if (!ok) {
        const char *pw = fp == PUR_PURE ? "pure " : fp == PUR_HERMETIC ? "hermetic " : "";
        diag_at(c, ast, an, "invalid-decorator", "the last parameter of `%s` is `%s`, which is not the %s"
                "function's own type, written in full: its parameters and their modes, its result and its "
                "`pure` or `hermetic` (%sfn of `%s`)", dname, type_display_name(c, pat),
                form == 1 ? "body " : "", pw, type_display_name(c, ft));
        return NULL;
    }
    for (uint32_t i = dp->nprefix; i < dp->ntparams; i++)
        if (!out[i]) {
            diag_at(c, ast, an, "invalid-decorator", "the function's signature does not fix the type parameter "
                    "`%s` of `%s`", sym_text(&c->names, dp->tparams[i].name), dname);
            return NULL;
        }
    TypeId dr = type_fn_ret(c, dp->type), fr = type_fn_ret(c, ft);
    if (dp->ntparams)
        dr = type_subst(c, dr, d, out, dp->ntparams);
    if (dr != fr && dr != TY_ERROR && fr != TY_ERROR) {
        diag_at(c, ast, an, "invalid-decorator", "`%s` returns `%s`, but the function's result type is `%s`, "
                "and the two must be equal", dname, type_display_name(c, dr), type_display_name(c, fr));
        return NULL;
    }
    return out;
}

TypeId *decorator_targs(Compiler *c, uint32_t file, NodeId call)
{
    for (uint32_t i = 0; i < c->prog->deco_targs.len; i++)
        if (c->prog->deco_targs.items[i].file == file && c->prog->deco_targs.items[i].call == call)
            return c->prog->deco_targs.items[i].args;
    return NULL;
}

/* The decorator's form: 1 wraps the body, 2 forwards the parameters
 * (4.8); 1 too when the checker will report the name; 0 after an error. */
static int decorator_form(Compiler *c, const Ast *ast, uint32_t file, NodeId an)
{
    int64_t d = decorator_decl(c, ast, file, an);
    if (d <= 0)
        return d == 0 ? 1 : 0;
    const Decl *dp = decl_get(c, (DeclId)d);
    const char *name = sym_text(&c->names, dp->name);
    if (dp->kind != DK_FN) {
        diag_at(c, ast, an, "invalid-decorator", "a decorator names a function, and `%s` is not one", name);
        return 0;
    }
    if (dp->type == TY_ERROR)
        return 0;
    if (!dp->count) {
        diag_at(c, ast, an, "invalid-decorator",
                "`%s` has no parameters: a decorator's last parameter is the body, a `fn` type", name);
        return 0;
    }
    const Param *last = decl_param(c, (DeclId)d, dp->count - 1);
    if (last->pack || type_kind(c, last->type) != TY_FN || type_is_block(c, last->type)) {
        diag_at(c, ast, an, "invalid-decorator",
                "the last parameter of `%s` is `%s`, but a decorator's last parameter is the body, "
                "a `fn`, `pure fn` or `hermetic fn` type", name, type_display_name(c, last->type));
        return 0;
    }
    return type_fn_param_count(c, last->type) == 0 ? 1 : 2;
}

typedef struct UseSearch {
    const Ast *ast;
    Sym name;           /* 0 for `self` */
    bool found;
} UseSearch;

static void find_use(void *ctx, NodeId id)
{
    UseSearch *u = ctx;
    const Node *n = ast_node(u->ast, id);
    if ((u->name && n->kind == N_NAME && n->a == u->name) || (!u->name && n->kind == N_SELF_VALUE))
        u->found = true;
    if (!u->found)
        ast_children(u->ast, id, find_use, u);
}

/* Whether the decorator's arguments use the parameter `name` (0: self). */
static bool args_use(const Ast *ast, NodeId an, Sym name)
{
    const Node *a = ast_node(ast, an);
    if (!(a->flags & NF_HAS_ARGS))
        return false;
    UseSearch u = { ast, name, false };
    for (uint32_t i = 0; i < ast_list_len(ast, a->b) && !u.found; i++)
        find_use(&u, ast_list(ast, a->b)[i]);
    return u.found;
}

static bool is_void_type(Compiler *c, const Ast *ast, NodeId t)
{
    if (!t)
        return true;
    const Node *n = ast_node(ast, t);
    return n->kind == N_NAME && strcmp(sym_text(&c->names, n->a), "void") == 0;
}

/* Wraps `body` in one decorator call; returns the new body block. */
static NodeId wrap(Compiler *c, Ast *ast, uint32_t file, DeclId f, NodeId an, int form, const FnRecord *r,
                   NodeId body, bool void_ret, Sym self_sym)
{
    Span sp = ast_span(ast, an);
    Node a = *ast_node(ast, an);
    uint32_t nsyms = ast_list_len(ast, a.a);
    /* The decorator's name is looked up among the module's declarations
     * and imports, as program_decorate did, not in the body's scope. */
    NodeId callee = ast_add(ast, N_NAME, 0, NF_OUTER, ast_list(ast, a.a)[0], 0, 0, sp);
    for (uint32_t i = 1; i < nsyms; i++)
        callee = ast_add(ast, N_MEMBER, 0, 0, callee, ast_list(ast, a.a)[i], 0, sp);
    uint32_t nargs = (a.flags & NF_HAS_ARGS) ? ast_list_len(ast, a.b) : 0;
    uint32_t np = ast_list_len(ast, r->params);
    uint32_t *args = arena_alloc(&c->arena, (nargs + np + 1) * sizeof *args);
    uint32_t *lps = arena_alloc(&c->arena, (np + 1) * sizeof *lps);
    uint32_t na = 0, nlp = 0;
    for (uint32_t i = 0; i < nargs; i++)
        args[na++] = ast_list(ast, a.b)[i];
    if (form == 2) {
        for (uint32_t i = 0; i < np; i++) {
            Node pn = *ast_node(ast, ast_list(ast, r->params)[i]);
            bool self = (pn.flags & NF_SELF) != 0;
            NodeId v = self ? ast_add(ast, N_SELF_VALUE, 0, 0, 0, 0, 0, sp)
                            : ast_add(ast, N_NAME, 0, NF_FORWARD, pn.a, 0, 0, sp);
            if (pn.flags & NF_MUT)
                v = ast_add(ast, N_MUT_ARG, 0, 0, v, 0, 0, sp);
            args[na++] = v;
            uint32_t mode = pn.flags & (NF_MUT | NF_MOVE);
            if (self || !pn.b)
                lps[nlp++] = ast_add(ast, N_FN_PARAM, 0, mode, 0,
                                     ast_add(ast, N_NAME, 0, 0, self ? self_sym : pn.a, 0, 0, sp), 0, sp);
            else
                lps[nlp++] = ast_add(ast, N_FN_PARAM, 0, mode, pn.a, pn.b, 0, sp);
        }
    }
    /* The literal's result type: the function's, at the decorator, where
     * a mismatch with the decorator's parameter is reported. */
    NodeId ret = 0;
    if (r->return_type) {
        Node rn = *ast_node(ast, r->return_type);
        ret = ast_add(ast, (NodeKind)rn.kind, rn.op, rn.flags, rn.a, rn.b, rn.c, sp);
    }
    /* The literal is written with the function's `pure` or `hermetic`
     * (5.11), so its type is the function's kind (4.8). */
    uint32_t pw = ast_node(ast, decl_get(c, f)->node)->flags & (NF_PURE | NF_HERMETIC);
    NodeId lit = ast_add(ast, N_FN_LIT, 0, (form == 1 ? NF_DECORATED : 0) | pw, ast_add_list(ast, lps, nlp), ret,
                         body, sp);
    args[na++] = lit;
    NodeId call = ast_add(ast, N_CALL, 0, 0, callee, ast_add_list(ast, args, na), 0, sp);
    int64_t dd = decorator_decl(c, ast, file, an);
    if (dd > 0 && decl_get(c, (DeclId)dd)->kind == DK_FN && decl_get(c, (DeclId)dd)->type != TY_ERROR) {
        TypeId *targs = decorator_args(c, ast, an, (DeclId)dd, f, form);
        if (!targs) {
            /* No call is made of a decorator that does not fit; one that
             * is neither pure nor hermetic on a function that is breaks
             * the rule of 14.1 too (4.8). */
            const Decl *ddp = decl_get(c, (DeclId)dd);
            uint32_t ff = ast_node(file_ast(c, decl_get(c, f)->file), decl_get(c, f)->node)->flags;
            uint32_t df = ast_node(file_ast(c, ddp->file), ddp->node)->flags;
            if (nf_purity(ff) != PUR_NONE && nf_purity(df) == PUR_NONE)
                diag_at(c, ast, an, "impure-call", "`%s` is neither pure nor hermetic, so the %s function `%s` "
                        "cannot be decorated with it (14.1)", sym_text(&c->names, ddp->name),
                        nf_purity(ff) == PUR_PURE ? "pure" : "hermetic", sym_text(&c->names, decl_get(c, f)->name));
            return 0;
        }
        if (decl_get(c, (DeclId)dd)->ntparams > decl_get(c, (DeclId)dd)->nprefix)
            vec_push(&c->arena, &c->prog->deco_targs, ((struct DecoTargs){ file, call, targs }));
    }
    NodeId stmt = void_ret ? ast_add(ast, N_EXPR_STMT, 0, 0, call, 0, 0, sp)
                           : ast_add(ast, N_RETURN, 0, 0, call, 0, 0, sp);
    return ast_add(ast, N_BLOCK, 0, 0, ast_add_list(ast, &stmt, 1), 0, 0, sp);
}

void program_decorate(Compiler *c)
{
    Program *p = c->prog;
    Sym self_sym = intern(&c->names, "self", 4);
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if (dp->kind != DK_FN || !dp->item || (dp->attrs & DA_EXTERN))
            continue;
        Ast *ast = c->asts.items[dp->file];
        Node item = *ast_node(ast, dp->item);
        if (item.kind != N_ITEM || item.b != dp->node)
            continue;       /* an interface's method, or a derived one */
        uint32_t nattrs = ast_list_len(ast, item.a);
        uint32_t nd = 0;
        for (uint32_t i = 0; i < nattrs; i++)
            nd += !is_attribute(c, ast, ast_list(ast, item.a)[i]);
        if (!nd)
            continue;
        NodeId *decs = arena_alloc(&c->arena, nd * sizeof *decs);
        nd = 0;
        for (uint32_t i = 0; i < nattrs; i++)
            if (!is_attribute(c, ast, ast_list(ast, item.a)[i]))
                decs[nd++] = ast_list(ast, item.a)[i];
        Node fn = *ast_node(ast, dp->node);
        if (!(fn.flags & NF_HAS_BODY) || !fn.b) {
            diag_at(c, ast, decs[0], "invalid-decorator", "a decorator applies only to a function with a body");
            continue;
        }
        if (fn.flags & NF_UNSAFE) {
            not_implemented(c, ast, decs[0], "decorators on unsafe functions");
            continue;
        }
        if (dp->type == TY_ERROR)
            continue;
        FnRecord r = ast_fn_record(ast, dp->node);
        bool pack = false;
        for (uint32_t i = 0; i < ast_list_len(ast, r.params); i++)
            pack |= (ast_node(ast, ast_list(ast, r.params)[i])->flags & NF_PACK) != 0;
        if (pack) {
            not_implemented(c, ast, decs[0], "decorators on a function with an argument pack");
            continue;
        }
        bool void_ret = is_void_type(c, ast, r.return_type);
        NodeId body = fn.b;
        bool ok = true;
        for (uint32_t i = nd; i-- > 0 && ok;) {
            int form = decorator_form(c, ast, dp->file, decs[i]);
            if (!form) {
                ok = false;
                break;
            }
            if (form == 2) {
                /* A parameter forwarded mutably or moved is the body's,
                 * and not also an argument's (4.8). */
                for (uint32_t j = 0; j < ast_list_len(ast, r.params) && ok; j++) {
                    const Node *pn = ast_node(ast, ast_list(ast, r.params)[j]);
                    bool self = (pn->flags & NF_SELF) != 0;
                    if ((pn->flags & (NF_MUT | NF_MOVE)) && args_use(ast, decs[i], self ? 0 : pn->a)) {
                        diag_at(c, ast, decs[i], "forwarded-parameter-in-decorator-argument",
                                "`%s` is forwarded to the body %s, so a decorator argument cannot use it",
                                self ? "self" : sym_text(&c->names, pn->a),
                                (pn->flags & NF_MUT) ? "mutably" : "by move");
                        ok = false;
                    }
                }
                if (!ok)
                    break;
            }
            body = wrap(c, ast, dp->file, d, decs[i], form, &r, body, void_ret, self_sym);
            if (!body) {
                ok = false;
                break;
            }
        }
        if (ok)
            ast->nodes.items[dp->node].b = body;
    }
}

/* ---- Numbers of function literals (test-contract 7.2) ------------------------------- */

struct LitWalk {
    const Ast *ast;
    Vec(NodeId) stack;
    Vec(NodeId) lits;
    Arena *arena;
};

static void lit_child(void *ctx, NodeId child)
{
    struct LitWalk *w = ctx;
    if (child)
        vec_push(w->arena, &w->stack, child);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* Whether node n has exactly the span of one of the decorators in attrs:
 * a node decorate.c made for it (wrap). */
static bool decorator_made(const Ast *ast, const uint32_t *attrs, uint32_t nattrs, NodeId n)
{
    Span s = ast_span(ast, n);
    for (uint32_t i = 0; i < nattrs; i++) {
        Span a = ast_span(ast, attrs[i]);
        if (a.start == s.start && a.end == s.end)
            return true;
    }
    return false;
}

/* The literals of d, numbered: once per declaration, linear in its nodes
 * (and n log n in its literals). */
static uint32_t lit_table(Compiler *c, DeclId d)
{
    Program *p = c->prog;
    uint32_t ix;
    if (u32map_get(&p->lit_memo, d, &ix))
        return ix;
    const Decl *dp = decl_get(c, d);
    const Ast *ast = dp->file < c->asts.len ? file_ast(c, dp->file) : NULL;
    NodeId root = dp->item ? dp->item : dp->node;
    struct LitWalk w = { .ast = ast, .arena = &c->arena };
    if (ast && root)
        vec_push(&c->arena, &w.stack, root);
    while (w.stack.len) {
        NodeId n = w.stack.items[--w.stack.len];
        if (ast_node(ast, n)->kind == N_FN_LIT)
            vec_push(&c->arena, &w.lits, n);
        ast_children(ast, n, lit_child, &w);
    }
    const uint32_t *attrs = NULL;
    uint32_t nattrs = 0;
    if (ast && dp->item && ast_node(ast, dp->item)->kind == N_ITEM) {
        attrs = ast_list(ast, ast_node(ast, dp->item)->a);
        nattrs = ast_list_len(ast, ast_node(ast, dp->item)->a);
    }
    /* Source literals by where they start; the decorators' wrappers
     * after them, the innermost (whose body is not a wrapper) first. */
    uint32_t nl = w.lits.len;
    uint64_t *src = arena_alloc(&c->arena, (nl + 1) * sizeof *src);
    uint64_t *gen = arena_alloc(&c->arena, (nl + 1) * sizeof *gen);
    uint32_t ns = 0, ng = 0;
    for (uint32_t i = 0; i < nl; i++) {
        NodeId n = w.lits.items[i];
        if (nattrs && decorator_made(ast, attrs, nattrs, n)) {
            NodeId body = ast_node(ast, n)->c;
            bool inner = !(body && decorator_made(ast, attrs, nattrs, body));
            gen[ng++] = (uint64_t)(inner ? 0 : 1) << 32 | n;
        } else {
            src[ns++] = (uint64_t)ast_span(ast, n).start << 32 | n;
        }
    }
    qsort(src, ns, sizeof *src, cmp_u64);
    qsort(gen, ng, sizeof *gen, cmp_u64);
    uint64_t *tab = arena_alloc(&c->arena, (nl + 1) * sizeof *tab);
    for (uint32_t i = 0; i < ns; i++)
        tab[i] = (src[i] & 0xffffffffu) << 32 | (i + 1);
    for (uint32_t i = 0; i < ng; i++)
        tab[ns + i] = (gen[i] & 0xffffffffu) << 32 | (i == 0 && !(gen[0] >> 32) ? 0 : ns + i + 1);
    qsort(tab, nl, sizeof *tab, cmp_u64);
    vec_push(&c->arena, &p->lit_tables, tab);
    vec_push(&c->arena, &p->lit_counts, nl);
    ix = p->lit_tables.len;
    u32map_put(&c->arena, &p->lit_memo, d, ix);
    return ix;
}

uint32_t fn_lit_number(Compiler *c, DeclId d, NodeId lit)
{
    if (!d || d >= c->prog->decls.len)
        return UINT32_MAX;
    uint32_t ix = lit_table(c, d);
    const uint64_t *tab = c->prog->lit_tables.items[ix - 1];
    uint32_t lo = 0, hi = c->prog->lit_counts.items[ix - 1];
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t n = (uint32_t)(tab[mid] >> 32);
        if (n == lit)
            return (uint32_t)tab[mid];
        if (n < lit)
            lo = mid + 1;
        else
            hi = mid;
    }
    return UINT32_MAX;
}
