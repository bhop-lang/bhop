/* The type checker (check.h): checking contexts, inference variables,
 * constant evaluation, module-level constants, enum values and field
 * defaults, and the driver check_program. Expressions are in check_expr.c,
 * statements and patterns in check_stmt.c, match analysis in check_match.c.
 * See bootstrap/DESIGN.md section 4. */
#include "check_internal.h"
#include <stdlib.h>
#include "incr.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void storage_error(Compiler *c, const Ast *ast, NodeId node, Sym name, TypeId t)
{
    (void)name;
    po_report(c, ast, node, t, "the type of a module-level binding");
}

/* ---- State -------------------------------------------------------------------- */

static uint32_t inst_add(Compiler *c, DeclId fn, const TypeId *args, uint32_t n, uint32_t file, NodeId at);

static struct CheckState *state(Compiler *c)
{
    if (c->check)
        return c->check;
    struct CheckState *cs = arena_alloc(&c->arena, sizeof *cs);
    Program *p = c->prog;
    uint32_t nd = p->decls.len + 1;
    cs->files = arena_alloc(&c->arena, (c->files.len + 1) * sizeof *cs->files);
    cs->nfiles = c->files.len;
    cs->decl_eval = arena_alloc(&c->arena, nd);
    cs->decl_bad = arena_alloc(&c->arena, nd * sizeof *cs->decl_bad);
    cs->decl_input = arena_alloc(&c->arena, nd * sizeof *cs->decl_input);
    cs->decl_exact = arena_alloc(&c->arena, nd * sizeof *cs->decl_exact);
    cs->field_eval = arena_alloc(&c->arena, p->fields.len + 1);
    CheckResult *r = arena_alloc(&c->arena, sizeof *r);
    r->count = p->decls.len;
    r->bodies = arena_alloc(&c->arena, nd * sizeof *r->bodies);
    r->decl_const = arena_alloc(&c->arena, nd * sizeof *r->decl_const);
    r->field_default = arena_alloc(&c->arena, (p->fields.len + 1) * sizeof *r->field_default);
    r->field_call = arena_alloc(&c->arena, (p->fields.len + 1) * sizeof *r->field_call);
    cs->ndecls = p->decls.len;
    cs->nfields = p->fields.len;
    r->nfields = p->fields.len;
    cs->result = r;
    c->check = cs;
    return cs;
}

static void *grown(Compiler *c, void *old, size_t have, size_t want)
{
    void *n = arena_alloc(&c->arena, want);
    if (have)
        memcpy(n, old, have);
    return n;
}

/* Arena allocations cannot be freed: growing these tables one declaration
 * at a time would retain a quadratic amount of memory for late codecs. */
static uint32_t table_capacity(uint32_t have, uint32_t want)
{
    uint32_t n = have ? have : 1;
    while (n < want)
        n = n <= UINT32_MAX / 2 ? n * 2 : want;
    return n;
}

/* The state, grown geometrically to the declarations and files that exist
 * now: derive.c and structural codecs can add them during checking.
 * CheckState's counts are allocated capacities; result->count is live. */
static void grow_state(Compiler *c)
{
    struct CheckState *cs = state(c);
    Program *p = c->prog;
    CheckResult *r = cs->result;
    uint32_t od = cs->ndecls + 1, nd = p->decls.len + 1;
    if (nd > od) {
        nd = table_capacity(od, nd);
        cs->decl_eval = grown(c, cs->decl_eval, od, nd);
        cs->decl_bad = grown(c, cs->decl_bad, od * sizeof *cs->decl_bad, nd * sizeof *cs->decl_bad);
        cs->decl_input = grown(c, cs->decl_input, od * sizeof *cs->decl_input, nd * sizeof *cs->decl_input);
        cs->decl_exact = grown(c, cs->decl_exact, od * sizeof *cs->decl_exact, nd * sizeof *cs->decl_exact);
        r->bodies = grown(c, r->bodies, od * sizeof *r->bodies, nd * sizeof *r->bodies);
        r->decl_const = grown(c, r->decl_const, od * sizeof *r->decl_const, nd * sizeof *r->decl_const);
        cs->ndecls = nd - 1;
    }
    r->count = p->decls.len;
    uint32_t nfiles = c->files.len + 1;
    if (nfiles > cs->nfiles + 1) {
        nfiles = table_capacity(cs->nfiles + 1, nfiles);
        cs->files = grown(c, cs->files, (cs->nfiles + 1) * sizeof *cs->files, nfiles * sizeof *cs->files);
        cs->nfiles = nfiles - 1;
    }
}

/* t grown to the nodes its file's tree has now: program_decorate adds
 * nodes after a decorator's resolution may have made the tables. */
static FileTables *tables_fit(Compiler *c, FileTables *t, uint32_t file)
{
    uint32_t n = file_ast(c, file)->nodes.len, o = t->n;
    if (n <= o)
        return t;
    t->type = grown(c, t->type, o * sizeof *t->type, n * sizeof *t->type);
    t->coerce = grown(c, t->coerce, o * sizeof *t->coerce, n * sizeof *t->coerce);
    t->res = grown(c, t->res, o * sizeof *t->res, n * sizeof *t->res);
    t->konst = grown(c, t->konst, o * sizeof *t->konst, n * sizeof *t->konst);
    t->exact = grown(c, t->exact, o * sizeof *t->exact, n * sizeof *t->exact);
    t->flags = grown(c, t->flags, o * sizeof *t->flags, n * sizeof *t->flags);
    t->n = n;
    return t;
}

FileTables *file_tables(Compiler *c, uint32_t file)
{
    struct CheckState *cs = state(c);
    if (cs->files[file])
        return tables_fit(c, cs->files[file], file);
    cs->files[file] = new_file_tables(c, file);
    return cs->files[file];
}

FileTables *new_file_tables(Compiler *c, uint32_t file)
{
    const Ast *ast = file_ast(c, file);
    FileTables *t = arena_alloc(&c->arena, sizeof *t);
    uint32_t n = ast->nodes.len;
    t->n = n;
    t->type = arena_alloc(&c->arena, n * sizeof *t->type);
    t->coerce = arena_alloc(&c->arena, n * sizeof *t->coerce);
    t->res = arena_alloc(&c->arena, n * sizeof *t->res);
    t->konst = arena_alloc(&c->arena, n * sizeof *t->konst);
    t->exact = arena_alloc(&c->arena, n * sizeof *t->exact);
    t->flags = arena_alloc(&c->arena, n * sizeof *t->flags);
    return t;
}

/* ---- Side tables of instances ----------------------------------------------------- */

struct RangeWalk {
    const Ast *ast;
    Vec(NodeId) stack;
    NodeId lo, hi;
    Arena *arena;
};

static void range_child(void *ctx, NodeId child)
{
    struct RangeWalk *w = ctx;
    if (child)
        vec_push(w->arena, &w->stack, child);
}

/* The smallest and largest node of declaration fn's tree (iterative). */
static void decl_range(Compiler *c, DeclId fn, NodeId *lo, NodeId *hi)
{
    struct CheckState *cs = state(c);
    uint32_t a, b;
    if (u32map_get(&cs->range_lo, fn, &a) && u32map_get(&cs->range_hi, fn, &b)) {
        *lo = a;
        *hi = b;
        return;
    }
    const Decl *dp = decl_get(c, fn);
    struct RangeWalk w = { .ast = file_ast(c, dp->file), .lo = dp->node, .hi = dp->node, .arena = &c->arena };
    vec_push(&c->arena, &w.stack, dp->node);
    while (w.stack.len) {
        NodeId n = w.stack.items[--w.stack.len];
        if (n < w.lo)
            w.lo = n;
        if (n > w.hi)
            w.hi = n;
        ast_children(w.ast, n, range_child, &w);
    }
    u32map_put(&c->arena, &cs->range_lo, fn, w.lo);
    u32map_put(&c->arena, &cs->range_hi, fn, w.hi);
    *lo = w.lo;
    *hi = w.hi;
}

FileTables *instance_tables(Compiler *c, DeclId fn)
{
    struct CheckState *cs = state(c);
    uint32_t file = decl_get(c, fn)->file;
    if (cs->scratch_busy)
        return new_file_tables(c, file);    /* not expected: instances are checked one at a time */
    if (file >= cs->nscratch) {
        uint32_t n = c->files.len + 1;
        cs->scratch = grown(c, cs->scratch, cs->nscratch * sizeof *cs->scratch, n * sizeof *cs->scratch);
        cs->nscratch = n;
    }
    if (!cs->scratch[file])
        cs->scratch[file] = new_file_tables(c, file);
    cs->scratch_busy = true;
    return tables_fit(c, cs->scratch[file], file);
}

/* p biased by lo elements of `size` bytes: indexing it with a node id in
 * [lo, hi] reaches element id - lo. Computed on integers, since the biased
 * address lies outside the allocation. */
static void *biased(void *p, NodeId lo, size_t size)
{
    return (void *)((uintptr_t)p - (uintptr_t)lo * size);
}

void instance_tables_done(Checker *k, CheckedBody *b)
{
    Compiler *c = k->c;
    struct CheckState *cs = state(c);
    FileTables *t = k->t;
    uint32_t file = decl_get(c, b->fn)->file;
    if (file >= cs->nscratch || t != cs->scratch[file])
        return;                             /* its own full-size tables */
    cs->scratch_busy = false;
    NodeId lo, hi;
    decl_range(c, b->fn, &lo, &hi);
    /* Every node the checker typed or evaluated must be in the range;
     * otherwise the instance keeps a full copy (and the scratch is
     * cleared whole). */
    bool inside = true;
    for (uint32_t i = 0; i < k->typed.len && inside; i++)
        inside = k->typed.items[i] >= lo && k->typed.items[i] <= hi;
    for (uint32_t i = 0; i < k->consts.len && inside; i++)
        inside = k->consts.items[i] >= lo && k->consts.items[i] <= hi;
    if (!inside) {
        lo = 0;
        hi = t->n ? t->n - 1 : 0;
    }
    uint32_t n = hi - lo + 1;
    TypeId *type = arena_alloc(&c->arena, n * sizeof *type);
    TypeId *coerce = arena_alloc(&c->arena, n * sizeof *coerce);
    Res *res = arena_alloc(&c->arena, n * sizeof *res);
    ConstValue *konst = arena_alloc(&c->arena, n * sizeof *konst);
    memcpy(type, t->type + lo, n * sizeof *type);
    memcpy(coerce, t->coerce + lo, n * sizeof *coerce);
    memcpy(res, t->res + lo, n * sizeof *res);
    memcpy(konst, t->konst + lo, n * sizeof *konst);
    uint16_t *flags = arena_alloc(&c->arena, n * sizeof *flags);
    memcpy(flags, t->flags + lo, n * sizeof *flags);
    b->node_type = biased(type, lo, sizeof *type);
    b->node_coerce = biased(coerce, lo, sizeof *coerce);
    b->node_res = biased(res, lo, sizeof *res);
    b->node_const = biased(konst, lo, sizeof *konst);
    b->node_flags = biased(flags, lo, sizeof *flags);
    memset(t->type + lo, 0, n * sizeof *t->type);
    memset(t->coerce + lo, 0, n * sizeof *t->coerce);
    memset(t->res + lo, 0, n * sizeof *t->res);
    memset(t->konst + lo, 0, n * sizeof *t->konst);
    memset(t->exact + lo, 0, n * sizeof *t->exact);
    memset(t->flags + lo, 0, n * sizeof *t->flags);
}

/* The body of generic function fn as checked on its definition, or
 * NULL. A generic whose definition was not checked in this run (its
 * module or unit came from the build cache) is checked now, once, only
 * for what instances take from it: its diagnostics were reported when it
 * was checked before. */
const CheckedBody *generic_body(Compiler *c, DeclId fn)
{
    struct CheckState *cs = state(c);
    uint32_t i;
    if (!decl_get(c, fn)->ntparams)
        return NULL;
    if (!u32map_get(&cs->gen_at, fn, &i)) {
        uint32_t ndiags = c->diags.len, errs = c->error_count, unimpl = c->unimplemented;
        uint32_t unit = c->cur_unit;
        bool quiet = c->quiet_unimplemented;
        c->cur_unit = 0;
        c->quiet_unimplemented = true;
        cs->gen_quiet = true;
        (void)check_body(c, fn, NULL, 0);
        cs->gen_quiet = false;
        c->quiet_unimplemented = quiet;
        c->cur_unit = unit;
        c->diags.len = ndiags;
        c->error_count = errs;
        c->unimplemented = unimpl;
        if (!u32map_get(&cs->gen_at, fn, &i))
            u32map_put(&c->arena, &cs->gen_at, fn, 0);
    }
    return i ? cs->gen_bodies.items[i - 1] : NULL;
}

const Unwrap *body_unwrap(const CheckedBody *b, NodeId e)
{
    uint32_t i;
    if (!b || !u32map_get(&b->unwrap_at, e, &i) || !i)
        return NULL;
    return &b->unwraps.items[i - 1];
}

void checker_init(Checker *k, Compiler *c, uint32_t file, DeclId fn)
{
    memset(k, 0, sizeof *k);
    /* Structural codec calls can add generated source while a
     * body is checked. Grow the side tables before checking that source. */
    grow_state(c);
    k->c = c;
    k->cs = state(c);
    k->file = file;
    k->ast = file_ast(c, file);
    k->t = file_tables(c, file);
    k->fn = fn;
    k->ret = TY_VOID;
    k->errors_at_start = c->error_count;
    k->diags_at_start = c->diags.len;
    k->next_scope = 1;
}

void kerr(Checker *k, NodeId node, const char *slug, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    diag_at(k->c, k->ast, node, slug, "%s", buf);
}

bool enter(Checker *k, NodeId node)
{
    if (k->depth >= CHECK_MAX_DEPTH || stack_deep()) {
        if (!k->too_deep)
            kerr(k, node, "nesting-too-deep", "expression is nested too deeply");
        k->too_deep = true;
        return false;
    }
    k->depth++;
    return true;
}

/* ---- Inference variables -------------------------------------------------------- */

TypeId new_var(Checker *k, uint8_t cls)
{
    uint32_t n = k->vars.len;
    vec_push(&k->c->arena, &k->vars, ((InferVar){ n, cls, 0, 0, false }));
    return type_var(k->c, n);
}

TypeId new_type_var(Checker *k, NodeId at)
{
    TypeId v = new_var(k, VC_ANY);
    k->vars.items[k->vars.len - 1].at = at;
    return v;
}

bool type_decidable(Checker *k, NodeId e, TypeId t)
{
    t = find_type(k, t);
    if (type_kind(k->c, t) != TY_VAR || var_class(k, t) != VC_ANY)
        return true;
    kerr(k, e, "cannot-infer-type", "the type here is not known yet, and what the expression means depends on it; "
         "a later use does not decide it: write the type (8.2)");
    k->vars.items[type_get(k->c, t)->a].bound = TY_ERROR;
    return false;
}

static uint32_t var_root(Checker *k, uint32_t v)
{
    while (k->vars.items[v].parent != v) {
        uint32_t p = k->vars.items[v].parent;
        k->vars.items[v].parent = k->vars.items[p].parent;
        v = p;
    }
    return v;
}

TypeId find_type(Checker *k, TypeId t)
{
    if (type_kind(k->c, t) != TY_VAR)
        return t;
    uint32_t r = var_root(k, type_get(k->c, t)->a);
    if (k->vars.items[r].bound)
        return k->vars.items[r].bound;
    return type_var(k->c, r);
}

bool var_enter(Checker *k, TypeId *t, uint32_t *mark)
{
    *mark = 0;
    if (type_kind(k->c, *t) != TY_VAR)
        return true;
    uint32_t r = var_root(k, type_get(k->c, *t)->a);
    InferVar *v = &k->vars.items[r];
    if (!v->bound) {
        *t = type_var(k->c, r);
        return true;
    }
    if (v->busy)
        return false;
    v->busy = true;
    *mark = r + 1;
    *t = v->bound;
    return true;
}

void var_leave(Checker *k, uint32_t mark)
{
    if (mark)
        k->vars.items[mark - 1].busy = false;
}

bool is_var(Checker *k, TypeId t)
{
    return type_kind(k->c, find_type(k, t)) == TY_VAR;
}

uint8_t var_class(Checker *k, TypeId t)
{
    t = find_type(k, t);
    if (type_kind(k->c, t) != TY_VAR)
        return 0;
    return k->vars.items[type_get(k->c, t)->a].cls;
}

/* Whether a variable of class `cls` may stand for t (DESIGN.md 4.2). */
static bool class_admits(Checker *k, uint8_t cls, TypeId t)
{
    if (cls == VC_ANY)
        return true;
    if (type_kind(k->c, t) == TY_PARAM)
        return param_admits_constant(k, t, cls == VC_FLOAT);
    TypeId u = type_underlying(k->c, t);
    if (k->subst && type_kind(k->c, u) == TY_COMPLEX)
        return class_admits(k, cls, type_elem(k->c, u));   /* the real part: exact_to_cv */
    if (cls == VC_FLOAT)
        return type_is_float(u);
    return type_is_integer(u) || type_is_float(u);
}

/* The generic of nominal type t and its arguments: an instantiation's, or
 * a generic's own type with its own parameters. False for other types. */
static bool nominal_generic(Compiler *c, TypeId t, DeclId *g, const TypeId **args)
{
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM && tk != TY_UNION && tk != TY_DISTINCT)
        return false;
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    if (dp->generic) {
        *g = dp->generic;
        *args = dp->targs;
        return true;
    }
    if (!dp->ntparams)
        return false;
    TypeId *own = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *own);
    for (uint32_t i = 0; i < dp->ntparams; i++)
        own[i] = type_param(c, d, i);
    *g = d;
    *args = own;
    return true;
}

/* The length of array type t as a type: a TY_CONSTARG, or what a
 * TYF_PLEN array holds (a parameter or a variable). */
static TypeId array_len_type(Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    return (ty->flags & TYF_PLEN) ? (TypeId)ty->n : type_constarg(c, TY_I64, ty->n);
}

/* The rows and columns of matrix type t, a TY_TARGS of two counts. */
static TypeId matrix_dims_type(Compiler *c, TypeId t)
{
    const Type *ty = type_get(c, t);
    if (ty->flags & TYF_PLEN)
        return (TypeId)ty->n;
    TypeId dims[2] = { type_constarg(c, TY_I64, ty->n & 0xFF), type_constarg(c, TY_I64, ty->n >> 8) };
    return type_targs(c, dims, 2);
}

static bool unify_body(Checker *k, TypeId a, TypeId b, int depth);

static TypeId var_norm(Checker *k, TypeId t)
{
    return type_kind(k->c, t) == TY_VAR ? type_var(k->c, var_root(k, type_get(k->c, t)->a)) : t;
}

/* Adds the pair (a, b) to those this call of unify has met; false when it
 * was there. */
static bool umemo_add(Checker *k, TypeId a, TypeId b)
{
    Arena *ar = &k->c->arena;
    if ((k->umemo_count + 1) * 2 > k->umemo_cap) {
        uint32_t oc = k->umemo_cap, nc = oc ? oc * 2 : 64;
        uint64_t *ok = k->umemo_key;
        uint32_t *oa = k->umemo_at;
        k->umemo_key = arena_alloc(ar, nc * sizeof *k->umemo_key);
        k->umemo_at = arena_alloc(ar, nc * sizeof *k->umemo_at);
        memset(k->umemo_at, 0, nc * sizeof *k->umemo_at);
        k->umemo_cap = nc;
        k->umemo_count = 0;
        for (uint32_t i = 0; i < oc; i++)
            if (oa[i] == k->umemo_gen)
                (void)umemo_add(k, (TypeId)(ok[i] >> 32), (TypeId)ok[i]);
    }
    uint64_t key = a < b ? (uint64_t)a << 32 | b : (uint64_t)b << 32 | a;
    uint64_t h = key * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = (uint32_t)(h >> 32) & (k->umemo_cap - 1);; i = (i + 1) & (k->umemo_cap - 1)) {
        if (k->umemo_at[i] != k->umemo_gen) {
            k->umemo_at[i] = k->umemo_gen;
            k->umemo_key[i] = key;
            k->umemo_count++;
            return true;
        }
        if (k->umemo_key[i] == key)
            return false;
    }
}

/* Unifies a and b through the bindings of the variables among them. Each
 * pair of types one call of unify meets is unified once: a pair met again
 * is equal or the call fails anyway, since every step is a conjunction.
 * So a call costs the number of distinct pairs, not the size of the trees
 * the types unfold to, and a pair met again inside its own unification,
 * which lies on a cycle, is taken as equal (as of two regular trees): the
 * cycle is rejected at the end of the body (check_acyclic). */
static bool unify_rec(Checker *k, TypeId a, TypeId b, int depth)
{
    TypeId na = var_norm(k, a), nb = var_norm(k, b);
    TypeId fa = find_type(k, na), fb = find_type(k, nb);
    if (fa == fb || type_kind(k->c, fa) == TY_VAR || type_kind(k->c, fb) == TY_VAR
        || type_kind(k->c, fa) < TY_FIRST_CONSTRUCTED || type_kind(k->c, fb) < TY_FIRST_CONSTRUCTED)
        return unify_body(k, fa, fb, depth);
    if (!umemo_add(k, na, nb))
        return true;
    return unify_body(k, fa, fb, depth);
}

static bool unify_body(Checker *k, TypeId a, TypeId b, int depth)
{
    Compiler *c = k->c;
    /* A length computed from constant parameters: its value, once the
     * variables among its arguments are known (8.2). */
    if (type_kind(k->c, a) == TY_CEXPR)
        a = zonk(k, a, depth);
    if (type_kind(k->c, b) == TY_CEXPR)
        b = zonk(k, b, depth);
    if (a == b || a == TY_ERROR || b == TY_ERROR)
        return true;
    if (depth > 200)
        return false;
    bool va = type_kind(c, a) == TY_VAR, vb = type_kind(c, b) == TY_VAR;
    if (va && vb) {
        uint32_t ra = type_get(c, a)->a, rb = type_get(c, b)->a;
        uint8_t ca = k->vars.items[ra].cls, cb = k->vars.items[rb].cls;
        uint8_t cls = ca > cb ? ca : cb;
        k->vars.items[rb].parent = ra;
        k->vars.items[ra].cls = cls;
        return true;
    }
    if (va || vb) {
        TypeId v = va ? a : b, t = va ? b : a;
        uint32_t r = type_get(c, v)->a;
        if (!class_admits(k, k->vars.items[r].cls, t))
            return false;
        k->vars.items[r].bound = t;
        if (type_mentions_var(c, t))
            vec_push(&c->arena, &k->binds, ((VarBind){ r, t, k->site }));
        return true;
    }
    const Type *ta = type_get(c, a), *tb = type_get(c, b);
    if (ta->kind != tb->kind || ta->kind < TY_FIRST_CONSTRUCTED)
        return false;
    switch (ta->kind) {
    case TY_ARRAY:
        if ((ta->flags | tb->flags) & TYF_PLEN) {
            TypeId ea = ta->a, eb = tb->a;
            return unify_rec(k, array_len_type(c, a), array_len_type(c, b), depth + 1)
                   && unify_rec(k, ea, eb, depth + 1);
        }
        return ta->n == tb->n && unify_rec(k, ta->a, tb->a, depth + 1);
    case TY_VECTOR:
        /* `vec[T, N]` of a generic signature against a vector. */
        if ((ta->flags | tb->flags) & TYF_PLEN) {
            TypeId ea = ta->a, eb = tb->a;
            return unify_rec(k, array_len_type(c, a), array_len_type(c, b), depth + 1)
                   && unify_rec(k, ea, eb, depth + 1);
        }
        return ta->n == tb->n && unify_rec(k, ta->a, tb->a, depth + 1);
    case TY_MATRIX:
        /* `mat[T, R, C]` of a generic signature against a matrix. */
        if ((ta->flags | tb->flags) & TYF_PLEN) {
            TypeId ea = ta->a, eb = tb->a;
            return unify_rec(k, matrix_dims_type(c, a), matrix_dims_type(c, b), depth + 1)
                   && unify_rec(k, ea, eb, depth + 1);
        }
        return ta->n == tb->n && unify_rec(k, ta->a, tb->a, depth + 1);
    case TY_TILE:
        return ta->n == tb->n && unify_rec(k, ta->a, tb->a, depth + 1);
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        /* Two instantiations of one generic: their arguments. */
        DeclId ga, gb;
        const TypeId *aa, *ab;
        if (!nominal_generic(c, a, &ga, &aa) || !nominal_generic(c, b, &gb, &ab) || ga != gb)
            return false;
        for (uint32_t i = 0; i < decl_get(c, ga)->ntparams; i++)
            if (!unify_rec(k, aa[i], ab[i], depth + 1))
                return false;
        return true;
    }
    case TY_PAYLOAD:
        return ta->n == tb->n
               && unify_rec(k, type_nominal(c, TY_ENUM, ta->a), type_nominal(c, TY_ENUM, tb->a), depth + 1);
    case TY_SLICE: case TY_BORROW: case TY_DYN: case TY_VIEW: case TY_SHARED: case TY_PTR:
        return ta->flags == tb->flags && ta->n == tb->n && unify_rec(k, ta->a, tb->a, depth + 1);
    case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_COMPLEX: case TY_ONCE_FN:
        return unify_rec(k, ta->a, tb->a, depth + 1);
    case TY_ERRUNION:
        return unify_rec(k, ta->a, tb->a, depth + 1) && unify_rec(k, (TypeId)ta->n, (TypeId)tb->n, depth + 1);
    case TY_IFACE: case TY_CEXPR:
        /* One constant expression of one declaration: its arguments. */
        if (ta->a != tb->a || ta->n != tb->n || ta->flags != tb->flags)
            return false;
        /* fall through */
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, a);
        if (n != type_list_len(c, b))
            return false;
        for (uint32_t i = 0; i < n; i++)
            if (!unify_rec(k, type_list(c, a)[i], type_list(c, b)[i], depth + 1))
                return false;
        return true;
    }
    case TY_FN: {
        /* The result, then (type, mode) pairs: modes must be equal. */
        uint32_t n = type_list_len(c, a);
        if (n != type_list_len(c, b) || ta->flags != tb->flags)
            return false;
        for (uint32_t i = 1; i < n; i += 2)
            if (type_list(c, a)[i + 1] != type_list(c, b)[i + 1])
                return false;
        /* The result at 0, the parameter types at the odd indexes. */
        for (uint32_t i = 0; i < n; i += i ? 2 : 1)
            if (!unify_rec(k, type_list(c, a)[i], type_list(c, b)[i], depth + 1))
                return false;
        return true;
    }
    default:
        return false;
    }
}

bool unify(Checker *k, TypeId a, TypeId b)
{
    if (++k->umemo_gen == 0) {          /* wrapped: every slot is stale again */
        if (k->umemo_cap)
            memset(k->umemo_at, 0, k->umemo_cap * sizeof *k->umemo_at);
        k->umemo_gen = 1;
    }
    k->umemo_count = 0;
    return unify_rec(k, a, b, 0);
}

/* ---- Memos of walks over inferred types (WalkMemo) ---------------------------------- */

void tmemo_enter(Checker *k, WalkMemo *m)
{
    (void)k;
    if (m->nest++)
        return;
    if (++m->gen == 0) {                /* wrapped: every slot is stale again */
        if (m->cap)
            memset(m->at, 0, m->cap * sizeof *m->at);
        m->gen = 1;
    }
    m->count = 0;
}

void tmemo_leave(WalkMemo *m)
{
    m->nest--;
}

bool tmemo_get(const WalkMemo *m, uint32_t key, uint32_t *val)
{
    if (!m->nest || !m->count)
        return false;           /* outside a walk, the entries are an earlier walk's */
    uint32_t mask = m->cap - 1;
    for (uint32_t i = (key * 0x9E3779B9u) & mask;; i = (i + 1) & mask) {
        if (m->at[i] != m->gen)
            return false;
        if (m->key[i] == key) {
            *val = m->val[i];
            return true;
        }
    }
}

void tmemo_put(Checker *k, WalkMemo *m, uint32_t key, uint32_t val)
{
    if ((m->count + 1) * 2 > m->cap) {
        Arena *ar = &k->c->arena;
        uint32_t oc = m->cap, nc = oc ? oc * 2 : 64;
        uint32_t *ok = m->key, *ov = m->val, *oa = m->at;
        m->key = arena_alloc(ar, nc * sizeof *m->key);
        m->val = arena_alloc(ar, nc * sizeof *m->val);
        m->at = arena_alloc(ar, nc * sizeof *m->at);
        memset(m->at, 0, nc * sizeof *m->at);
        m->cap = nc;
        m->count = 0;
        for (uint32_t i = 0; i < oc; i++)
            if (oa[i] == m->gen)
                tmemo_put(k, m, ok[i], ov[i]);
    }
    uint32_t mask = m->cap - 1;
    for (uint32_t i = (key * 0x9E3779B9u) & mask;; i = (i + 1) & mask) {
        if (m->at[i] != m->gen) {
            m->at[i] = m->gen;
            m->key[i] = key;
            m->val[i] = val;
            m->count++;
            return;
        }
        if (m->key[i] == key) {
            m->val[i] = val;
            return;
        }
    }
}

static TypeId zonk_body(Checker *k, TypeId t, int depth);

/* t with each bound variable replaced by its binding, through every part.
 * Each distinct type is resolved once per outermost call (WalkMemo); a
 * result met under a cycle is the cycle's, which check_acyclic rejects. */
TypeId zonk(Checker *k, TypeId t, int depth)
{
    if (!type_mentions_var(k->c, t))
        return t;               /* nothing to resolve: a type built of no variable */
    uint32_t r;
    if (tmemo_get(&k->zmemo, t, &r))
        return r;
    TypeId key = t;
    uint32_t m;
    if (!var_enter(k, &t, &m))
        return TY_ERROR;        /* a cycle: check_acyclic reports it */
    tmemo_enter(k, &k->zmemo);
    r = zonk_body(k, t, depth);
    tmemo_put(k, &k->zmemo, key, r);
    tmemo_leave(&k->zmemo);
    var_leave(k, m);
    return r;
}

static TypeId zonk_body(Checker *k, TypeId t, int depth)
{
    Compiler *c = k->c;
    if (depth > 200)
        return t;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_ARRAY:
        if (ty->flags & TYF_PLEN) {
            TypeId len = (TypeId)ty->n;
            TypeId e = zonk(k, ty->a, depth + 1);
            return type_array_plen(c, e, zonk(k, len, depth + 1));
        }
        return type_array(c, zonk(k, ty->a, depth + 1), ty->n);
    case TY_VECTOR:
        if (ty->flags & TYF_PLEN) {
            TypeId len = (TypeId)ty->n;
            TypeId e = zonk(k, ty->a, depth + 1);
            return type_vector_plen(c, e, zonk(k, len, depth + 1));
        }
        return type_vector(c, zonk(k, ty->a, depth + 1), (uint32_t)ty->n);
    case TY_MATRIX:
        if (ty->flags & TYF_PLEN) {
            TypeId dims = (TypeId)ty->n;
            TypeId e = zonk(k, ty->a, depth + 1);
            TypeId rows = zonk(k, type_list(c, dims)[0], depth + 1);
            return type_matrix_plen(c, e, rows, zonk(k, type_list(c, dims)[1], depth + 1));
        }
        return t;
    case TY_TILE:
        return type_tile(c, zonk(k, ty->a, depth + 1), (uint32_t)(ty->n & 0xFFu), (uint32_t)((ty->n >> 8) & 0xFFu));
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        /* An instantiation with variables among its arguments. */
        const Decl *dp = decl_get(c, type_decl(c, t));
        if (!dp->generic || !type_is_open(c, t))
            return t;
        DeclId g = dp->generic;
        uint32_t n = decl_get(c, g)->ntparams;
        TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
        for (uint32_t i = 0; i < n; i++)
            args[i] = zonk(k, decl_get(c, type_decl(c, t))->targs[i], depth + 1);
        return instantiate_type(c, g, args);
    }
    case TY_PAYLOAD: {
        uint32_t v = (uint32_t)ty->n;
        TypeId et = type_nominal(c, TY_ENUM, ty->a);
        TypeId ne = zonk(k, et, depth + 1);
        return ne == et || type_kind(c, ne) != TY_ENUM ? t : type_payload(c, type_decl(c, ne), v);
    }
    case TY_IFACE: case TY_TARGS: case TY_CEXPR: {
        uint32_t n = type_list_len(c, t);
        if (!n)
            return t;
        TypeId *e = arena_alloc(&c->arena, n * sizeof *e);
        for (uint32_t i = 0; i < n; i++)
            e[i] = zonk(k, type_list(c, t)[i], depth + 1);
        ty = type_get(c, t);
        TypeId r = type_rebuild(c, t, ty->a, ty->n, e, n);
        return type_kind(c, r) == TY_CEXPR ? cexpr_fold(c, r) : r;
    }
    case TY_SLICE: return type_slice(c, zonk(k, ty->a, depth + 1), ty->flags & TYF_MUT);
    case TY_VIEW: {
        uint64_t rank = ty->n;
        bool mut = ty->flags & TYF_MUT;
        return type_view(c, zonk(k, ty->a, depth + 1), rank, mut);
    }
    case TY_BORROW: return type_borrow(c, zonk(k, ty->a, depth + 1), ty->flags & TYF_MUT);
    case TY_DYN: return type_dyn(c, zonk(k, ty->a, depth + 1), ty->flags & TYF_MUT);
    case TY_SHARED: case TY_PTR: {
        TypeId e = zonk(k, ty->a, depth + 1);
        ty = type_get(c, t);
        return type_rebuild(c, t, e, ty->n, NULL, 0);
    }
    case TY_OPTIONAL: return type_optional(c, zonk(k, ty->a, depth + 1));
    case TY_ERRUNION: {
        TypeId v = ty->a, e = (TypeId)ty->n;
        v = zonk(k, v, depth + 1);
        return type_errunion(c, v, zonk(k, e, depth + 1));
    }
    case TY_RANGE: return type_range(c, zonk(k, ty->a, depth + 1));
    case TY_BUF: return type_buf(c, zonk(k, ty->a, depth + 1));
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, t);
        TypeId buf[32];
        TypeId *e = n <= 32 ? buf : arena_alloc(&c->arena, n * sizeof *e);
        for (uint32_t i = 0; i < n; i++)
            e[i] = zonk(k, type_list(c, t)[i], depth + 1);
        return type_tuple(c, e, n);
    }
    case TY_FN: {
        uint32_t n = type_fn_param_count(c, t);
        TypeId *ps = arena_alloc(&c->arena, (n + 1) * sizeof *ps);
        uint8_t *ms = arena_alloc(&c->arena, n + 1);
        for (uint32_t i = 0; i < n; i++) {
            ps[i] = zonk(k, type_fn_param(c, t, i), depth + 1);
            ms[i] = (uint8_t)type_fn_param_mode(c, t, i);
        }
        Purity pur = type_fn_purity(c, t);
        TypeId ft = type_fn(c, zonk(k, type_fn_ret(c, t), depth + 1), ps, ms, n);
        return pur ? type_fn_with_purity(c, ft, pur) : ft;
    }
    default:
        return t;
    }
}

typedef Vec(uint32_t) MsgVars;

/* For a message: t with its integer and float constants at their default
 * types, through function types too, so that it names no placeholder;
 * the inference variables are left as they were. */
static void default_lits_body(Checker *k, TypeId t, int depth, MsgVars *set);

/* Each distinct type is walked once per outermost call (WalkMemo). */
static void default_lits(Checker *k, TypeId t, int depth, MsgVars *set)
{
    uint32_t m, seen;
    if (tmemo_get(&k->dmemo, t, &seen))
        return;
    TypeId key = t;
    if (!var_enter(k, &t, &m))
        return;
    tmemo_enter(k, &k->dmemo);
    default_lits_body(k, t, depth, set);
    tmemo_put(k, &k->dmemo, key, 1);
    tmemo_leave(&k->dmemo);
    var_leave(k, m);
}

static void default_lits_body(Checker *k, TypeId t, int depth, MsgVars *set)
{
    Compiler *c = k->c;
    if (depth > 64 || !type_mentions_var(c, t))
        return;
    switch (type_kind(c, t)) {
    case TY_VAR: {
        uint32_t r = var_root(k, type_get(c, t)->a);
        if (!k->vars.items[r].bound && k->vars.items[r].cls != VC_ANY) {
            k->vars.items[r].bound = k->vars.items[r].cls == VC_FLOAT ? TY_F64 : TY_I64;
            vec_push(&c->arena, set, r);
        }
        return;
    }
    case TY_FN:
        default_lits(k, type_fn_ret(c, t), depth + 1, set);
        for (uint32_t i = 0; i < type_fn_param_count(c, t); i++)
            default_lits(k, type_fn_param(c, t, i), depth + 1, set);
        return;
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            default_lits(k, type_list(c, t)[i], depth + 1, set);
        return;
    case TY_ARRAY: case TY_OPTIONAL: case TY_SLICE: case TY_BORROW: case TY_SHARED: case TY_ERRUNION:
        default_lits(k, type_get(c, t)->a, depth + 1, set);
        return;
    default:
        return;
    }
}

TypeId zonk_for_message(Checker *k, TypeId t)
{
    MsgVars set = { 0 };
    default_lits(k, t, 0, &set);
    t = zonk(k, t, 0);
    for (uint32_t i = 0; i < set.len; i++)
        k->vars.items[set.items[i]].bound = 0;
    return t;
}

const char *tname(Checker *k, TypeId t)
{
    t = zonk(k, t, 0);
    if (type_kind(k->c, t) == TY_VAR)
        return var_class(k, t) == VC_FLOAT ? "float constant" : "integer constant";
    /* Constants inside a type print at their default types, not as `_`. */
    if (type_mentions_var(k->c, t))
        t = zonk_for_message(k, t);
    return type_display_name(k->c, t);
}

TypeId set_type(Checker *k, NodeId n, TypeId t)
{
    if (!k->t->type[n])
        vec_push(&k->c->arena, &k->typed, n);
    k->t->type[n] = t;
    return t;
}

/* ---- Constants ------------------------------------------------------------------ */

void mark_const(Checker *k, NodeId n)
{
    k->t->flags[n] |= NFL_CONST;
    vec_push(&k->c->arena, &k->consts, n);
}

void mark_untyped(Checker *k, NodeId n, Exact v)
{
    k->t->flags[n] |= NFL_CONST | NFL_UNTYPED | NFL_ROOT;
    k->t->exact[n] = v;
    vec_push(&k->c->arena, &k->consts, n);
}

void consume(Checker *k, NodeId child)
{
    k->t->flags[child] &= (uint16_t)~NFL_ROOT;
}

ConstValue cv_int(bool neg, unsigned __int128 mag)
{
    ConstValue v = { 0 };
    v.kind = CV_INT;
    v.neg = neg && mag != 0;
    v.mag = mag;
    return v;
}

static ConstValue cv_bool(bool b)
{
    ConstValue v = { 0 };
    v.kind = CV_BOOL;
    v.mag = b;
    return v;
}

static ConstValue cv_float(double d)
{
    ConstValue v = { 0 };
    v.kind = CV_FLOAT;
    v.f = d;
    return v;
}

ConstValue zero_value(Compiler *c, TypeId t)
{
    TypeId u = type_underlying(c, t);
    if (type_is_integer(u) || type_c_enum_int(c, u))
        return cv_int(false, 0);
    if (type_is_float(u))
        return cv_float(0.0);
    if (type_kind(c, u) == TY_BUF)
        return cv_int(false, 0);        /* the null pointer */
    ConstValue v = { 0 };
    v.kind = u == TY_BOOL ? CV_BOOL : u == TY_CHAR ? CV_CHAR : CV_AGGREGATE;
    return v;
}

static bool has_zero_value_rec(Compiler *c, TypeId t, int depth);

/* Once per type (type_memo), so a DAG of structs is walked once (P3);
 * a cycle, or a walk too deep for the stack, answers true (reported
 * elsewhere). A type that mentions an inference variable, or an answer
 * before every declaration is resolved, is not kept. */
bool has_zero_value(Compiler *c, TypeId t, int depth)
{
    if (t == TY_ERROR || !t)
        return true;
    if (type_mentions_var(c, t) || !c->prog->cycles_checked)
        return has_zero_value_rec(c, t, depth);
    uint8_t m = *type_memo(c, TM_ZERO, t);
    if (m)
        return m != 1;
    if (stack_deep())
        return true;
    *type_memo(c, TM_ZERO, t) = 3;
    bool r = has_zero_value_rec(c, t, depth);
    *type_memo(c, TM_ZERO, t) = r ? 2 : 1;
    return r;
}

/* A public std type has a zero value only where std 3 lists it
 * ("Zero values"), found by module and name (spec B): the collections
 * empty, and `Atomic[T]` through its field. */
static bool std_zero_listed(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    if (!dp->pub)
        return true;    /* the library's own, by their fields */
    const Module *m = c->prog->modules.items[dp->module];
    const char *mp = m->path ? sym_text(&c->names, m->path) : "";
    const char *n = sym_text(&c->names, dp->name);
    static const char *const prelude[] = { "StringBuilder", "List", "Map", "Set", "Deque", "Atomic" };
    if (!strcmp(mp, "std/prelude")) {
        for (size_t i = 0; i < sizeof prelude / sizeof *prelude; i++)
            if (!strcmp(n, prelude[i]))
                return true;
    }
    return false;
}

static bool has_zero_value_rec(Compiler *c, TypeId t, int depth)
{
    if (type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_VOID)
        return true;                    /* `void`: its one value (3.2) */
    switch (type_kind(c, t)) {
    case TY_OPTIONAL: case TY_BUF:
        return true;
    case TY_UNION: {
        DeclId d = type_decl(c, t);
        Decl *dp = decl_get(c, d);
        if (dp->recursive)
            return true;
        for (uint32_t i = 0; i < dp->count; i++) {
            TypeId ft = decl_field(c, d, i)->type;
            if (ft && !has_zero_value(c, ft, depth + 1))
                return false;
        }
        return true;
    }
    case TY_ARRAY:
        /* `[0]T` is empty, whatever T (4.1). */
        return type_get(c, t)->n == 0 || has_zero_value(c, type_elem(c, t), depth + 1);
    case TY_VECTOR: case TY_MATRIX: case TY_TILE: case TY_COMPLEX:
        return has_zero_value(c, type_elem(c, t), depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (!has_zero_value(c, type_list(c, t)[i], depth + 1))
                return false;
        return true;
    case TY_STRUCT: {
        DeclId d = type_decl(c, t);
        Decl *dp = decl_get(c, d);
        if (dp->recursive)
            return true;                /* reported: recursive-struct */
        /* `Box[T]` and std/io's `StringWriter` document none (4.1, std.md
         * 4.1), although their fields have one. */
        if ((dp->generic && dp->generic == c->prog->box_decl) || (d == c->prog->box_decl && d)
            || (file_in_std(c, dp->file) && !std_zero_listed(c, dp->generic ? dp->generic : d)))
            return false;
        for (uint32_t i = 0; i < dp->count; i++) {
            TypeId ft = decl_field(c, d, i)->type;
            if (ft && !has_zero_value(c, ft, depth + 1))
                return false;
        }
        return true;
    }
    case TY_ENUM: {
        DeclId d = type_decl(c, t);
        Decl *dp = decl_get(c, d);
        if (!type_c_enum_int(c, t))
            return false;               /* an enum with payloads */
        enum_values(c, d);
        for (uint32_t i = 0; i < dp->count; i++)
            if (decl_variant(c, d, i)->value == 0)
                return true;
        return false;
    }
    case TY_DISTINCT: {
        Decl *dp = decl_get(c, type_decl(c, t));
        if (dp->recursive)
            return true;
        if (dp->refinement.base != TY_NONE) {
            if (dp->refinement.base == TY_STR)
                return ii_contains(dp->refinement, 0);
            if (!ii_contains(dp->refinement, 0))
                return false;
        }
        if (dp->record_rules.len > 0 && !dp->record_rules.zero)
            return false;
        return has_zero_value(c, dp->base, depth + 1);
    }
    case TY_SLICE:
        return type_get(c, t)->n == 0;
    case TY_STR:
        return true;                    /* `""` (4.1) */
    default:
        return false;
    }
}

static bool float_format(TypeId t, int *mant, int *emin, int *emax)
{
    switch (t) {
    case TY_F16: *mant = 11; *emin = -14; *emax = 15; return true;
    case TY_BF16: *mant = 8; *emin = -126; *emax = 127; return true;
    case TY_F32: *mant = 24; *emin = -126; *emax = 127; return true;
    case TY_F64: *mant = 53; *emin = -1022; *emax = 1023; return true;
    default: return false;
    }
}

/* Rounds a double to float type t (round to nearest even). */
static double round_to(Compiler *c, TypeId t, double d)
{
    if (t == TY_F64 || !isfinite(d))
        return d;
    if (t == TY_F32)
        return (double)(float)d;
    int mant = 53, emin = -1022, emax = 1023;
    float_format(t, &mant, &emin, &emax);
    double r;
    if (!exact_round(c, exact_from_double(c, d), mant, emin, emax, &r))
        return d < 0 ? -INFINITY : INFINITY;
    return r;
}

static bool int_fits(TypeId t, Big v)
{
    uint32_t bits = type_bits(t);
    if (big_is_zero(v))
        return true;
    uint32_t bl = big_bitlen(v);
    if (type_is_signed(t)) {
        if (bl <= bits - 1)
            return true;
        if (v.neg && bl == bits) {
            unsigned __int128 m;
            return big_to_u128(v, &m) && m == (unsigned __int128)1 << (bits - 1);
        }
        return false;
    }
    return !v.neg && bl <= bits;
}

static ConstValue big_cv(Big v)
{
    unsigned __int128 m = 0;
    big_to_u128(v, &m);
    return cv_int(v.neg, m);
}

static ConstValue cv_aggregate(Compiler *c, uint32_t n, ConstValue **elems);
static ConstValue cv_broadcast(Compiler *c, TypeId t, ConstValue s, int depth);

bool exact_to_cv(Checker *k, Exact v, TypeId t, ConstValue *out)
{
    Compiler *c = k->c;
    if (type_kind(c, t) == TY_PARAM)
        return param_constant_fits(k, v, t, out);
    TypeId u = type_underlying(c, t);
    if (k->subst && type_kind(c, u) == TY_COMPLEX) {
        /* In an instantiation, a literal of a type parameter's type under
         * `Number` (8.4): the real part of a complex number. */
        ConstValue lane;
        if (!exact_to_cv(k, v, type_elem(c, u), &lane))
            return false;
        ConstValue *parts;
        *out = cv_aggregate(c, 2, &parts);
        parts[0] = lane;
        parts[1] = cv_float(0.0);
        return true;
    }
    if (type_is_integer(u)) {
        if (!exact_is_integer(v) || v.is_float || !int_fits(u, v.num))
            return false;
        IntegerInterval iv = type_refinement(c, t);
        if (iv.base != TY_NONE && !ii_contains_exact(iv, v))
            return false;
        *out = big_cv(v.num);
        return true;
    }
    int mant = 53, emin = -1022, emax = 1023;
    if (float_format(u, &mant, &emin, &emax)) {
        double d;
        if (!exact_round(c, v, mant, emin, emax, &d))
            return false;
        if (!v.is_float && !exact_round_is_exact(c, v, mant, emin, emax))
            return false;
        *out = cv_float(d);
        return true;
    }
    return false;
}

bool cv_to_exact(Compiler *c, ConstValue v, Exact *out)
{
    switch (v.kind) {
    case CV_INT: case CV_CHAR: case CV_BOOL:
        *out = exact_from_u128(c, v.kind == CV_INT && v.neg, v.mag);
        return true;
    case CV_FLOAT:
        if (!isfinite(v.f))
            return false;
        *out = exact_from_double(c, v.f);
        return true;
    default:
        return false;
    }
}

static Big cv_big(Compiler *c, ConstValue v)
{
    return big_from_u128(c, v.kind == CV_INT && v.neg, v.mag);
}

/* The i-th member of an aggregate value, whose type is et. */
static ConstValue cv_member(Compiler *c, ConstValue v, TypeId et, uint32_t i)
{
    if (v.kind != CV_AGGREGATE || i >= v.nelems)
        return zero_value(c, et);
    return v.elems[i];
}

/* Compares two values of type t: *cmp is -1, 0 or 1; *unordered for NaN. */
static void cv_compare(Compiler *c, TypeId t, ConstValue a, ConstValue b, int *cmp, bool *unordered,
                       int depth)
{
    *cmp = 0;
    *unordered = false;
    if (depth > 200)
        return;
    TypeId u = type_underlying(c, t);
    if (type_is_float(u)) {
        double x = a.kind == CV_FLOAT ? a.f : 0, y = b.kind == CV_FLOAT ? b.f : 0;
        if (x != x || y != y)
            *unordered = true;
        else
            *cmp = x < y ? -1 : x > y ? 1 : 0;
        return;
    }
    switch (type_kind(c, u)) {
    case TY_TUPLE: case TY_ARRAY: {
        uint32_t n = type_kind(c, u) == TY_TUPLE ? type_list_len(c, u) : (uint32_t)type_get(c, u)->n;
        for (uint32_t i = 0; i < n; i++) {
            TypeId et = type_kind(c, u) == TY_TUPLE ? type_list(c, u)[i] : type_elem(c, u);
            cv_compare(c, et, cv_member(c, a, et, i), cv_member(c, b, et, i), cmp, unordered, depth + 1);
            if (*cmp || *unordered)
                return;
        }
        return;
    }
    case TY_ENUM:
        if (!type_c_enum_int(c, u)) {
            *cmp = a.mag < b.mag ? -1 : a.mag > b.mag ? 1 : 0;
            return;
        }
        break;
    case TY_STR: {
        /* Byte-wise lexicographic (5.4). A zero value has str 0, "". */
        Sym sa = a.kind == CV_STR ? a.str : 0, sb = b.kind == CV_STR ? b.str : 0;
        uint32_t la = sym_len(&c->names, sa), lb = sym_len(&c->names, sb);
        int r = memcmp(sym_text(&c->names, sa), sym_text(&c->names, sb), la < lb ? la : lb);
        *cmp = r < 0 ? -1 : r > 0 ? 1 : la < lb ? -1 : la > lb ? 1 : 0;
        return;
    }
    default:
        break;
    }
    Big x = cv_big(c, a), y = cv_big(c, b);
    *cmp = big_cmp(x, y);
}

/* ---- Phase 2: typed constant evaluation ------------------------------------------- */

static TypeId final_type(Checker *k, NodeId n)
{
    return zonk(k, k->t->type[n], 0);
}

static void eval_node(Checker *k, NodeId n);

static bool child_value(Checker *k, NodeId ch, ConstValue *out)
{
    uint16_t f = k->t->flags[ch];
    if (!(f & NFL_CONST) || (f & NFL_BAD))
        return false;
    if (!(f & NFL_DONE))
        eval_node(k, ch);
    f = k->t->flags[ch];
    if ((f & NFL_BAD) || !(f & NFL_DONE))
        return false;
    *out = coerced_const(k, ch);
    if (f & NFL_TYPED)
        k->typed_acc = true;
    return true;
}

static bool overflow(Checker *k, NodeId n, const char *what)
{
    kerr(k, n, "constant-overflow", "%s", what);
    return false;
}

/* Integer result `v` of type t (the underlying integer type), or wrapped. */
static bool int_result(Checker *k, NodeId n, TypeId t, Big v, bool wrap, ConstValue *out)
{
    Compiler *c = k->c;
    if (wrap) {
        uint32_t bits = type_bits(t);
        Big one = big_from_u128(c, false, 1), mod, mask, low;
        if (!big_shl(c, one, bits, &mod) || !big_sub(c, mod, one, &mask)
            || !big_bitop(c, '&', v, mask, &low))
            return overflow(k, n, "constant is too large");
        if (type_is_signed(t) && big_bitlen(low) == bits)
            big_sub(c, low, mod, &low);
        v = low;
    }
    if (!int_fits(t, v))
        return overflow(k, n, "constant expression overflows its type");
    *out = big_cv(v);
    return true;
}

/* op on scalar constants a and b, the left one of type lt. */
static bool scalar_binary(Checker *k, NodeId n, BinaryOp op, TypeId lt, ConstValue a, ConstValue b,
                          ConstValue *out)
{
    Compiler *c = k->c;
    TypeId u = type_underlying(c, lt);
    switch (op) {
    case BOP_OR: *out = cv_bool(a.mag || b.mag); return true;
    case BOP_AND: *out = cv_bool(a.mag && b.mag); return true;
    case BOP_EQ: case BOP_NE: case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE: {
        int cmp;
        bool un;
        cv_compare(c, lt, a, b, &cmp, &un, 0);
        bool r;
        switch (op) {
        case BOP_EQ: r = !un && cmp == 0; break;
        case BOP_NE: r = un || cmp != 0; break;
        case BOP_LT: r = !un && cmp < 0; break;
        case BOP_LE: r = !un && cmp <= 0; break;
        case BOP_GT: r = !un && cmp > 0; break;
        default: r = !un && cmp >= 0; break;
        }
        *out = cv_bool(r);
        return true;
    }
    default:
        break;
    }
    if (u == TY_STR && op == BOP_ADD) {
        Sym sa = a.kind == CV_STR ? a.str : 0;
        Sym sb = b.kind == CV_STR ? b.str : 0;
        uint32_t la = sym_len(&c->names, sa), lb = sym_len(&c->names, sb);
        char *buf = arena_alloc(&c->arena, la + lb + 1);
        if (la) memcpy(buf, sym_text(&c->names, sa), la);
        if (lb) memcpy(buf + la, sym_text(&c->names, sb), lb);
        buf[la + lb] = '\0';
        ConstValue r = { 0 };
        r.kind = CV_STR;
        r.str = intern(&c->names, buf, la + lb);
        *out = r;
        return true;
    }
    if (type_is_float(u)) {
        double x = a.f, y = b.f, r;
        switch (op) {
        case BOP_ADD: r = x + y; break;
        case BOP_SUB: r = x - y; break;
        case BOP_MUL: r = x * y; break;
        case BOP_DIV: r = x / y; break;
        case BOP_REM: r = fmod(x, y); break;
        default: return false;
        }
        r = round_to(c, u, r);
        /* 5.9: an infinite or NaN result of finite typed operands is an
         * error. Operands built only from literals, such as two vector
         * literals, are not typed constants. */
        if (k->typed_acc && isfinite(x) && isfinite(y) && !isfinite(r))
            return overflow(k, n, isnan(r) ? "the result of a constant float operation is NaN"
                                           : "the result of a constant float operation is infinite");
        *out = cv_float(r);
        return true;
    }
    if (!type_is_integer(u))
        return false;
    Big x = cv_big(c, a), y = cv_big(c, b), r, rem;
    bool ok = true, wrap = false;
    switch (op) {
    case BOP_ADD: ok = big_add(c, x, y, &r); break;
    case BOP_SUB: ok = big_sub(c, x, y, &r); break;
    case BOP_MUL: ok = big_mul(c, x, y, &r); break;
    case BOP_ADD_WRAP: ok = big_add(c, x, y, &r); wrap = true; break;
    case BOP_SUB_WRAP: ok = big_sub(c, x, y, &r); wrap = true; break;
    case BOP_MUL_WRAP: ok = big_mul(c, x, y, &r); wrap = true; break;
    case BOP_DIV: case BOP_REM:
        if (big_is_zero(y))
            return overflow(k, n, "division by zero in a constant expression");
        ok = big_divmod(c, x, y, &r, &rem);
        if (op == BOP_REM) {
            /* MIN % -1 overflows like MIN / -1 (5.3). */
            if (ok && !int_fits(u, r))
                return overflow(k, n, "constant expression overflows its type");
            r = rem;
        }
        break;
    case BOP_BIT_AND: ok = big_bitop(c, '&', x, y, &r); break;
    case BOP_BIT_OR: ok = big_bitop(c, '|', x, y, &r); break;
    case BOP_BIT_XOR: ok = big_bitop(c, '^', x, y, &r); break;
    case BOP_SHL: case BOP_SHR: {
        unsigned __int128 s;
        if (y.neg || !big_to_u128(y, &s) || s >= type_bits(u))
            return overflow(k, n, "shift amount out of range in a constant expression");
        if (op == BOP_SHL) {
            ok = big_shl(c, x, (uint64_t)s, &r);
            wrap = true;
        } else {
            ok = big_shr(c, x, (uint64_t)s, &r);
        }
        break;
    }
    default:
        return false;
    }
    if (!ok)
        return overflow(k, n, "constant is too large");
    return int_result(k, n, u, r, wrap, out);
}

/* ---- Constants of vector, matrix and complex types (3.3) ------------------------------ */

static bool simd_kind(Compiler *c, TypeId t)
{
    TypeKind tk = type_kind(c, type_underlying(c, t));
    return tk == TY_VECTOR || tk == TY_MATRIX || tk == TY_COMPLEX;
}

/* The number of members of a vector, matrix or complex value (lanes,
 * columns, parts) and their type. */
static uint32_t simd_members(Compiler *c, TypeId t, TypeId *et)
{
    const Type *ty = type_get(c, type_underlying(c, t));
    switch (ty->kind) {
    case TY_MATRIX:
        *et = type_vector(c, ty->a, (uint32_t)(ty->n & 0xFF));
        return (uint32_t)(ty->n >> 8);
    case TY_COMPLEX:
        *et = ty->a;
        return 2;
    default:
        *et = ty->a;
        return (uint32_t)ty->n;
    }
}

static ConstValue cv_aggregate(Compiler *c, uint32_t n, ConstValue **elems)
{
    ConstValue v = { 0 };
    ConstValue *e = arena_alloc(&c->arena, (n + 1) * sizeof *e);
    v.kind = CV_AGGREGATE;
    v.nelems = n;
    v.elems = e;
    *elems = e;
    return v;
}

/* The value of constant node n as its context sees it: wrapped in an
 * optional when n converts from T to ?T (3.10 rule 1). An optional
 * constant is the zero aggregate for `null`, or one member, the value. */
ConstValue coerced_const(Checker *k, NodeId n)
{
    Compiler *c = k->c;
    ConstValue v = k->t->konst[n];
    TypeId to = k->t->coerce[n] ? find_type(k, k->t->coerce[n]) : 0;
    if (!to || type_kind(c, to) != TY_OPTIONAL || type_kind(c, find_type(k, k->t->type[n])) == TY_OPTIONAL)
        return v;
    ConstValue *e;
    ConstValue r = cv_aggregate(c, 1, &e);
    e[0] = v;
    return r;
}

/* The value with every member of type t (recursively) equal to s. */
static ConstValue cv_broadcast(Compiler *c, TypeId t, ConstValue s, int depth)
{
    if (!simd_kind(c, t) || depth > 4)
        return s;
    TypeId et;
    uint32_t n = simd_members(c, t, &et);
    ConstValue *e;
    ConstValue v = cv_aggregate(c, n, &e);
    for (uint32_t i = 0; i < n; i++)
        e[i] = cv_broadcast(c, et, s, depth + 1);
    return v;
}

/* Lane-wise op on a and b of types lt and rt, at least one of them a
 * vector, matrix or complex type, the other possibly a scalar. */
static bool lanewise_binary(Checker *k, NodeId n, BinaryOp op, TypeId lt, TypeId rt, ConstValue a,
                            ConstValue b, ConstValue *out, int depth)
{
    Compiler *c = k->c;
    bool ls = simd_kind(c, lt), rs = simd_kind(c, rt);
    if ((!ls && !rs) || depth > 4)
        return scalar_binary(k, n, op, lt, a, b, out);
    TypeId le = lt, re = rt;
    uint32_t cnt = ls ? simd_members(c, lt, &le) : simd_members(c, rt, &re);
    if (ls && rs)
        simd_members(c, rt, &re);
    ConstValue *e;
    ConstValue v = cv_aggregate(c, cnt, &e);
    for (uint32_t i = 0; i < cnt; i++) {
        ConstValue x = ls ? cv_member(c, a, le, i) : a, y = rs ? cv_member(c, b, re, i) : b;
        if (!lanewise_binary(k, n, op, le, re, x, y, &e[i], depth + 1))
            return false;
    }
    *out = v;
    return true;
}

/* x op y in float type u, rounded; an infinite or NaN result of finite
 * typed operands overflows (5.9), as in scalar_binary. */
static bool float_op(Checker *k, NodeId n, TypeId u, char op, double x, double y, double *r)
{
    double v = op == '+' ? x + y : op == '-' ? x - y : op == '*' ? x * y : x / y;
    v = round_to(k->c, u, v);
    if (k->typed_acc && isfinite(x) && isfinite(y) && !isfinite(v))
        return overflow(k, n, isnan(v) ? "the result of a constant float operation is NaN"
                                       : "the result of a constant float operation is infinite");
    *r = v;
    return true;
}

static double cvf(ConstValue v)
{
    return v.kind == CV_FLOAT ? v.f : 0.0;
}

/* Matrix products and complex `*` and `/`, as the generated code computes
 * them (cgen.c): each operation rounded in the element type. */
static bool special_product(Checker *k, NodeId n, BinaryOp op, TypeId lt, TypeId rt, ConstValue a,
                            ConstValue b, ConstValue *out)
{
    Compiler *c = k->c;
    const Type *at = type_get(c, type_underlying(c, lt)), *bt = type_get(c, type_underlying(c, rt));
    TypeId u = at->a;
    ConstValue *e;
    if (at->kind == TY_COMPLEX) {
        double ar = cvf(cv_member(c, a, u, 0)), ai = cvf(cv_member(c, a, u, 1));
        double br = cvf(cv_member(c, b, u, 0)), bi = cvf(cv_member(c, b, u, 1));
        double re, im, p, q;
        if (op == BOP_MUL) {
            if (!float_op(k, n, u, '*', ar, br, &p) || !float_op(k, n, u, '*', ai, bi, &q)
                || !float_op(k, n, u, '-', p, q, &re) || !float_op(k, n, u, '*', ar, bi, &p)
                || !float_op(k, n, u, '*', ai, br, &q) || !float_op(k, n, u, '+', p, q, &im))
                return false;
        } else {
            double r, t, s1, s2;
            if (fabs(br) >= fabs(bi)) {
                if (!float_op(k, n, u, '/', bi, br, &r) || !float_op(k, n, u, '*', bi, r, &s1)
                    || !float_op(k, n, u, '+', br, s1, &t) || !float_op(k, n, u, '*', ai, r, &s1)
                    || !float_op(k, n, u, '+', ar, s1, &s2) || !float_op(k, n, u, '/', s2, t, &re)
                    || !float_op(k, n, u, '*', ar, r, &s1) || !float_op(k, n, u, '-', ai, s1, &s2)
                    || !float_op(k, n, u, '/', s2, t, &im))
                    return false;
            } else {
                if (!float_op(k, n, u, '/', br, bi, &r) || !float_op(k, n, u, '*', br, r, &s1)
                    || !float_op(k, n, u, '+', s1, bi, &t) || !float_op(k, n, u, '*', ar, r, &s1)
                    || !float_op(k, n, u, '+', s1, ai, &s2) || !float_op(k, n, u, '/', s2, t, &re)
                    || !float_op(k, n, u, '*', ai, r, &s1) || !float_op(k, n, u, '-', s1, ar, &s2)
                    || !float_op(k, n, u, '/', s2, t, &im))
                    return false;
            }
        }
        ConstValue v = cv_aggregate(c, 2, &e);
        e[0] = cv_float(re);
        e[1] = cv_float(im);
        *out = v;
        return true;
    }
    /* mat[T, R, K] * mat[T, K, C] or * vec[T, K] */
    uint32_t rows = (uint32_t)(at->n & 0xFF), inner = (uint32_t)(at->n >> 8);
    bool vec = bt->kind == TY_VECTOR;
    uint32_t cols = vec ? 1 : (uint32_t)(bt->n >> 8);
    TypeId col = type_vector(c, u, rows);
    ConstValue v = vec ? cv_aggregate(c, rows, &e) : cv_aggregate(c, cols, &e);
    for (uint32_t j = 0; j < cols; j++) {
        ConstValue *ce = e;
        if (!vec)
            e[j] = cv_aggregate(c, rows, &ce);
        ConstValue bcol = vec ? b : cv_member(c, b, type_vector(c, u, inner), j);
        for (uint32_t i = 0; i < rows; i++) {
            double acc = 0, p;
            for (uint32_t kk = 0; kk < inner; kk++) {
                double x = cvf(cv_member(c, cv_member(c, a, col, kk), u, i));
                double y = cvf(cv_member(c, bcol, u, kk));
                if (!float_op(k, n, u, '*', x, y, &p))
                    return false;
                if (kk == 0)
                    acc = p;
                else if (!float_op(k, n, u, '+', acc, p, &acc))
                    return false;
            }
            ce[i] = cv_float(acc);
        }
    }
    *out = v;
    return true;
}

static bool eval_binary(Checker *k, NodeId n, const Node *nd, ConstValue *out)
{
    Compiler *c = k->c;
    ConstValue a, b;
    if (!child_value(k, nd->a, &a) || !child_value(k, nd->b, &b))
        return false;
    TypeId lt = final_type(k, nd->a), rt = final_type(k, nd->b);
    BinaryOp op = bop_base((BinaryOp)nd->op);   /* `.<` is `<` lane by lane */
    if (!simd_kind(c, lt) && !simd_kind(c, rt))
        return scalar_binary(k, n, op, lt, a, b, out);
    TypeKind lk = type_kind(c, type_underlying(c, lt)), rk = type_kind(c, type_underlying(c, rt));
    if ((op == BOP_MUL && lk == TY_MATRIX && (rk == TY_MATRIX || rk == TY_VECTOR))
        || ((op == BOP_MUL || op == BOP_DIV) && lk == TY_COMPLEX && rk == TY_COMPLEX))
        return special_product(k, n, op, lt, rt, a, b, out);
    if ((op == BOP_EQ || op == BOP_NE) && final_type(k, n) == TY_BOOL) {
        /* Matrices and complex numbers: every element equal (3.3). */
        ConstValue lanes;
        if (!lanewise_binary(k, n, BOP_EQ, lt, rt, a, b, &lanes, 0))
            return false;
        bool all = true;
        for (uint32_t i = 0; i < lanes.nelems; i++) {
            ConstValue l = lanes.elems[i];
            if (l.kind == CV_AGGREGATE) {
                for (uint32_t j = 0; j < l.nelems; j++)
                    all = all && l.elems[j].mag;
            } else {
                all = all && l.mag;
            }
        }
        *out = cv_bool(op == BOP_EQ ? all : !all);
        return true;
    }
    return lanewise_binary(k, n, op, lt, rt, a, b, out, 0);
}

/* A unary operator on constant a of type t, lane by lane for vectors,
 * matrices and complex numbers. */
static bool lanewise_unary(Checker *k, NodeId n, UnaryOp op, TypeId t, ConstValue a, ConstValue *out,
                           int depth)
{
    Compiler *c = k->c;
    if (simd_kind(c, t) && depth < 4) {
        TypeId et;
        uint32_t cnt = simd_members(c, t, &et);
        ConstValue *e;
        ConstValue v = cv_aggregate(c, cnt, &e);
        for (uint32_t i = 0; i < cnt; i++)
            if (!lanewise_unary(k, n, op, et, cv_member(c, a, et, i), &e[i], depth + 1))
                return false;
        *out = v;
        return true;
    }
    TypeId u = type_underlying(c, t);
    ConstValue r = { 0 };
    bool ok = false;
    if (op == UOP_NOT) {
        r = cv_bool(!a.mag);
        ok = true;
    } else if (type_is_float(u)) {
        r = cv_float(-a.f);
        ok = op == UOP_NEG;
    } else if (type_is_integer(u)) {
        Big x = cv_big(c, a), res;
        if (op == UOP_NEG) {
            res = x;
            res.neg = !x.neg && x.n;
            ok = int_result(k, n, u, res, false, &r);
        } else {
            /* ~x == -x - 1, wrapped to the type */
            Big one = big_from_u128(c, false, 1), m = x;
            m.neg = !x.neg && x.n;
            ok = big_sub(c, m, one, &res) && int_result(k, n, u, res, true, &r);
        }
    }
    *out = r;
    return ok;
}

static bool is_scalar_value(unsigned __int128 v)
{
    return v <= 0x10FFFF && !(v >= 0xD800 && v <= 0xDFFF);
}

static bool cast_integer(Checker *k, NodeId n, Big v, TypeId t, TypeId tenum, ConstValue *out);

/* Converts constant `a` of type from to type to (5.6), reporting traps
 * as constant-overflow. */
static bool eval_cast(Checker *k, NodeId n, ConstValue a, TypeId from, TypeId to, ConstValue *out,
                      int depth)
{
    Compiler *c = k->c;
    if (simd_kind(c, from) && depth < 4) {
        /* A vector, lane by lane (5.6); other casts of these types are
         * to the same type. */
        TypeId fe, te;
        uint32_t cnt = simd_members(c, from, &fe);
        simd_members(c, to, &te);
        ConstValue *e;
        ConstValue v = cv_aggregate(c, cnt, &e);
        for (uint32_t i = 0; i < cnt; i++)
            if (!eval_cast(k, n, cv_member(c, a, fe, i), fe, te, &e[i], depth + 1))
                return false;
        *out = v;
        return true;
    }
    TypeId f = type_underlying(c, from), t = type_underlying(c, to);
    if (type_c_enum_int(c, f))
        f = type_c_enum_int(c, f);
    TypeId tenum = type_c_enum_int(c, t) ? t : 0;
    if (tenum)
        t = type_c_enum_int(c, t);
    if (type_is_float(t)) {
        if (type_is_float(f)) {
            double d = round_to(c, t, a.f);
            /* 5.9: float -> float of a finite constant must stay finite. */
            if (isfinite(a.f) && !isfinite(d))
                return overflow(k, n, "the constant is out of range of the target float type");
            *out = cv_float(d);
            return true;
        }
        int mant = 53, emin = -1022, emax = 1023;
        float_format(t, &mant, &emin, &emax);
        Exact e;
        cv_to_exact(c, a, &e);
        double d;
        if (!exact_round(c, e, mant, emin, emax, &d))
            d = exact_is_neg(e) ? -INFINITY : INFINITY;
        *out = cv_float(d);
        return true;
    }
    Big v;
    if (type_is_float(f)) {
        if (!isfinite(a.f))
            return overflow(k, n, "conversion of a non-finite float to an integer");
        double tr = trunc(a.f);
        Exact e = exact_from_double(c, tr == 0 ? 0.0 : tr);
        v = e.num;
    } else {
        v = cv_big(c, a);
    }
    return cast_integer(k, n, v, t, tenum, out);
}

/* `c as T` of an untyped constant with exact value v (5.6): the exact value
 * is converted, as an integer or as a float; for a distinct T, to its
 * underlying type. The caller has checked that the conversion exists. */
bool eval_untyped_cast(Checker *k, NodeId n, Exact v, TypeId to, ConstValue *out)
{
    Compiler *c = k->c;
    TypeId t = type_underlying(c, to);
    TypeId tenum = type_c_enum_int(c, t) ? t : 0;
    if (tenum)
        t = type_c_enum_int(c, t);
    int mant = 53, emin = -1022, emax = 1023;
    if (float_format(t, &mant, &emin, &emax)) {
        double d;
        if (!exact_round(c, v, mant, emin, emax, &d)) {
            /* Only an integer -> float `as` may give infinity (5.9). */
            if (v.is_float)
                return overflow(k, n, "the constant is out of range of the target float type");
            d = exact_is_neg(v) ? -INFINITY : INFINITY;
        }
        *out = cv_float(d);
        return true;
    }
    Big b = v.num;
    if (v.is_float && !exact_trunc(c, v, &b))
        return overflow(k, n, "the value is out of range of the target type");
    return cast_integer(k, n, b, t, tenum, out);
}

/* The integer value v converted to integer or char type t, or to the
 * C-style enum tenum whose integer type is t (5.6). */
static bool cast_integer(Checker *k, NodeId n, Big v, TypeId t, TypeId tenum, ConstValue *out)
{
    Compiler *c = k->c;
    if (t == TY_CHAR) {
        unsigned __int128 m;
        if (v.neg || !big_to_u128(v, &m) || !is_scalar_value(m))
            return overflow(k, n, "the value is not a Unicode scalar value");
        ConstValue r = { 0 };
        r.kind = CV_CHAR;
        r.mag = m;
        *out = r;
        return true;
    }
    if (!type_is_integer(t))
        return false;
    if (!int_fits(t, v))
        return overflow(k, n, "the value is out of range of the target type");
    *out = big_cv(v);
    if (tenum) {
        Decl *d = decl_get(c, type_decl(c, tenum));
        enum_values(c, type_decl(c, tenum));
        for (uint32_t i = 0; i < d->count; i++) {
            __int128 val = decl_variant(c, type_decl(c, tenum), i)->value;
            unsigned __int128 m = val < 0 ? (unsigned __int128)(-(val + 1)) + 1 : (unsigned __int128)val;
            if ((val < 0) == out->neg && m == out->mag)
                return true;
        }
        return overflow(k, n, "no variant of the enum has this value");
    }
    return true;
}

static void eval_node(Checker *k, NodeId n)
{
    Compiler *c = k->c;
    uint16_t *fl = &k->t->flags[n];
    if (*fl & (NFL_DONE | NFL_BAD))
        return;
    if (*fl & NFL_UNTYPED) {
        if (!(*fl & NFL_ROOT))
            return;
        TypeId t = final_type(k, n);
        ConstValue v;
        if (t == TY_ERROR || type_kind(c, t) == TY_VAR) {
            *fl |= NFL_BAD;
            return;
        }
        if (!exact_to_cv(k, k->t->exact[n], t, &v)) {
            Exact e = k->t->exact[n];
            if (e.is_float && type_is_integer(type_underlying(c, t)))
                kerr(k, n, "float-constant-to-integer",
                     "a floating-point constant cannot have type `%s`", type_name(c, t));
            else
                kerr(k, n, "constant-does-not-fit", "the constant does not fit in `%s`: its value is %s",
                     type_name(c, t), exact_text(c, e));
            *fl |= NFL_BAD;
            return;
        }
        k->t->konst[n] = v;
        *fl |= NFL_DONE;
        return;
    }
    const Node *nd = ast_node(k->ast, n);
    ConstValue r = { 0 };
    bool ok = false;
    bool saved_typed = k->typed_acc;
    /* An `as` conversion, and a vector, matrix or complex literal or
     * broadcast, which names its type, are typed (5.9). */
    k->typed_acc = nd->kind == N_CAST
                   || ((nd->kind == N_COMPOSITE || nd->kind == N_DOT_LIT || nd->kind == N_CALL)
                       && simd_kind(c, final_type(k, n)));
    switch (nd->kind) {
    case N_PAREN:
        ok = child_value(k, nd->a, &r);
        break;
    case N_UNARY: {
        ConstValue a;
        if (child_value(k, nd->a, &a))
            ok = lanewise_unary(k, n, (UnaryOp)nd->op, final_type(k, nd->a), a, &r, 0);
        break;
    }
    case N_BINARY:
        ok = eval_binary(k, n, nd, &r);
        if (ok) {
            TypeId ft = final_type(k, n);
            IntegerInterval iv = type_refinement(c, ft);
            if (iv.base != TY_NONE && r.kind == CV_INT) {
                __int128 val = r.neg ? -((__int128)r.mag) : (__int128)r.mag;
                if (!ii_contains(iv, val)) {
                    kerr(k, n, "constant-does-not-fit", "constant does not satisfy refinement of `%s`", type_name(c, ft));
                    ok = false;
                }
            }
        }
        break;
    case N_CAST: {
        ConstValue a;
        if (child_value(k, nd->a, &a))
            ok = eval_cast(k, n, a, final_type(k, nd->a), final_type(k, n), &r, 0);
        break;
    }
    case N_IF_EXPR: {
        uint32_t na = ast_list_len(k->ast, nd->a);
        NodeId pick = nd->b;
        ok = true;
        for (uint32_t i = 0; i < na && ok; i++) {
            const Node *arm = ast_node(k->ast, ast_list(k->ast, nd->a)[i]);
            ConstValue cond;
            ok = child_value(k, arm->a, &cond);
            if (ok && cond.mag) {
                pick = arm->b;
                break;
            }
        }
        if (ok)
            ok = child_value(k, pick, &r);
        break;
    }
    case N_TUPLE: case N_ARRAY_LIT: {
        ListId l = nd->kind == N_TUPLE ? nd->a : nd->c;
        uint32_t ne = ast_list_len(k->ast, l);
        ConstValue *e = arena_alloc(&c->arena, (ne + 1) * sizeof *e);
        ok = true;
        for (uint32_t i = 0; i < ne && ok; i++)
            ok = child_value(k, ast_list(k->ast, l)[i], &e[i]);
        r.kind = CV_AGGREGATE;
        r.elems = e;
        r.nelems = ne;
        break;
    }
    case N_COMPOSITE: case N_DOT_LIT: {
        /* res: RES_DECL of the struct, or RES_VARIANT; fields in
         * declaration order with defaults. */
        Res res = k->t->res[n];
        TypeId t = final_type(k, n);
        if (simd_kind(c, t)) {
            /* Lanes or columns in order, or none; complex parts by name,
             * 0 when left out (3.3). */
            TypeId et;
            uint32_t cnt = simd_members(c, t, &et);
            ListId inits = nd->b;
            ConstValue *e;
            r = cv_aggregate(c, cnt, &e);
            for (uint32_t i = 0; i < cnt; i++)
                e[i] = cv_broadcast(c, et, zero_value(c, simd_kind(c, et) ? type_elem(c, et) : et), 0);
            ok = true;
            for (uint32_t i = 0; i < ast_list_len(k->ast, inits) && ok; i++) {
                NodeId in = ast_list(k->ast, inits)[i];
                if (ast_node(k->ast, in)->kind == N_NAMED_INIT)
                    ok = child_value(k, ast_node(k->ast, in)->b, &e[k->t->res[in].id & 1]);
                else if (i < cnt)
                    ok = child_value(k, in, &e[i]);
            }
            break;
        }
        DeclId d = type_decl(c, t);
        uint32_t first, count;
        if (res.kind == RES_VARIANT) {
            Variant *v = decl_variant(c, d, res.id);
            first = v->first_field;
            count = v->field_count;
            if (type_kind(c, t) == TY_ENUM)
                r.mag = res.id;     /* a payload (3.3) is its fields alone */
        } else {
            first = decl_get(c, d)->first;
            count = decl_get(c, d)->count;
        }
        ConstValue *e = arena_alloc(&c->arena, (count + 1) * sizeof *e);
        bool *have = arena_alloc(&c->arena, count + 1);
        ListId inits = nd->kind == N_COMPOSITE ? nd->b : nd->a;
        ok = true;
        for (uint32_t i = 0; i < ast_list_len(k->ast, inits) && ok; i++) {
            NodeId in = ast_list(k->ast, inits)[i];
            uint32_t fi = k->t->res[in].id;
            ok = child_value(k, ast_node(k->ast, in)->b, &e[fi]);
            have[fi] = true;
        }
        for (uint32_t i = 0; i < count && ok; i++)
            if (!have[i])
                ok = field_default_value(c, first + i, &e[i]);
        r.kind = CV_AGGREGATE;
        r.elems = e;
        r.nelems = count;
        break;
    }
    case N_MEMBER: {
        /* A field of a constant struct, a part of a constant complex
         * number, or a swizzle of a constant vector (5.9). */
        Res res = k->t->res[n];
        ConstValue b;
        if ((res.kind != RES_FIELD && res.kind != RES_SWIZZLE) || !child_value(k, nd->a, &b))
            break;
        TypeId bt = type_underlying(c, final_type(k, nd->a));
        TypeId t = final_type(k, n);
        ok = true;
        if (res.kind == RES_FIELD) {
            if (type_kind(c, bt) != TY_STRUCT) {
                ok = false;
                break;
            }
            r = cv_member(c, b, t, res.id);
        } else if (res.id == 1) {
            r = cv_member(c, b, t, res.aux & 3);
        } else {
            TypeId lane = type_elem(c, bt);
            ConstValue *e;
            r = cv_aggregate(c, res.id, &e);
            for (uint32_t i = 0; i < res.id; i++)
                e[i] = cv_member(c, b, lane, (res.aux >> (2 * i)) & 3);
        }
        break;
    }
    case N_INDEX: {
        /* A lane `v[i]` or column `m[c]` of a constant (5.9). An index
         * past the end has no value: where one is needed at compile time,
         * require_const_value reports it; elsewhere it traps at run time
         * (3.3), so the node is left to run-time code. */
        ConstValue b, iv;
        if (!child_value(k, nd->a, &b) || !child_value(k, ast_list(k->ast, nd->b)[0], &iv))
            break;
        TypeId et;
        uint32_t cnt = simd_members(c, final_type(k, nd->a), &et);
        if (iv.kind != CV_INT || iv.neg || iv.mag >= cnt)
            break;
        r = cv_member(c, b, et, (uint32_t)iv.mag);
        ok = true;
        break;
    }
    case N_CALL: {
        if (k->t->res[n].kind == RES_VARIANT) {
            /* `E.V(x)`: a value variant (3.3), its payload of one field. */
            ConstValue *e = arena_alloc(&c->arena, 2 * sizeof *e);
            ok = child_value(k, ast_list(k->ast, nd->b)[0], &e[0]);
            r.kind = CV_AGGREGATE;
            r.mag = k->t->res[n].id;
            r.elems = e;
            r.nelems = 1;
            break;
        }
        /* `T(s)`: a broadcast (3.3). */
        if (k->t->res[nd->a].kind != RES_TYPE || ast_list_len(k->ast, nd->b) != 1)
            break;
        ConstValue s1;
        if (!child_value(k, ast_list(k->ast, nd->b)[0], &s1))
            break;
        r = cv_broadcast(c, final_type(k, n), s1, 0);
        ok = true;
        break;
    }
    default:
        break;
    }
    if (k->typed_acc)
        *fl |= NFL_TYPED;
    k->typed_acc = saved_typed;
    if (ok) {
        k->t->konst[n] = r;
        *fl |= NFL_DONE;
    } else {
        *fl |= NFL_BAD;
    }
}

struct OobSearch {
    Checker *k;
    NodeId found;
};

/* Finds an index `v[i]` or `m[c]` whose operands have values but which has
 * none itself: its index is past the end (see eval_node). */
static void find_oob_index(void *ctx, NodeId n)
{
    struct OobSearch *s = ctx;
    Checker *k = s->k;
    if (s->found || !(k->t->flags[n] & NFL_CONST))
        return;
    ast_children(k->ast, n, find_oob_index, s);
    if (s->found)
        return;
    const Node *nd = ast_node(k->ast, n);
    if (nd->kind != N_INDEX || (k->t->flags[n] & (NFL_DONE | NFL_BAD)) != NFL_BAD
        || ast_list_len(k->ast, nd->b) != 1)
        return;
    NodeId a = nd->a, i = ast_list(k->ast, nd->b)[0];
    if ((k->t->flags[a] & (NFL_DONE | NFL_BAD)) == NFL_DONE
        && (k->t->flags[i] & (NFL_DONE | NFL_BAD)) == NFL_DONE)
        s->found = n;
}

struct NodeStack {
    Vec(NodeId) v;
    Arena *arena;
};

static void push_child(void *ctx, NodeId n)
{
    struct NodeStack *st = ctx;
    if (n)
        vec_push(st->arena, &st->v, n);
}

/* Whether constant expression e uses a constant whose own evaluation
 * failed with an error (decl_value marks such a use NFL_BAD): then e
 * fails silently, the error being reported once, at that constant. An
 * explicit stack, since operator chains are deep. */
static bool uses_failed_const(Checker *k, NodeId e)
{
    struct NodeStack st = { .arena = &k->c->arena };
    vec_push(st.arena, &st.v, e);
    while (st.v.len) {
        NodeId n = st.v.items[--st.v.len];
        uint16_t f = k->t->flags[n];
        if (!(f & NFL_CONST))
            continue;
        uint16_t kind = ast_node(k->ast, n)->kind;
        if ((f & NFL_BAD) && (kind == N_NAME || kind == N_MEMBER) && k->t->res[n].kind == RES_DECL
            && decl_get(k->c, k->t->res[n].id)->kind == DK_CONST)
            return true;
        ast_children(k->ast, n, push_child, &st);
    }
    return false;
}

/* A constant whose value is needed now (a `const`, an array length, a
 * field default, an enum value) but whose evaluation stopped without an
 * error: a lane, column or element index past the end, which is
 * constant-index-out-of-bounds here (5.9) and traps at run time elsewhere. */
void require_const_value(Checker *k, NodeId e, uint32_t errs)
{
    if ((k->t->flags[e] & (NFL_DONE | NFL_BAD)) == NFL_DONE || k->c->error_count != errs)
        return;
    /* In a generic declaration, a constant may depend on a constant
     * parameter, whose value only an instantiation has. */
    if (k->generic && !k->subst)
        return;
    if (uses_failed_const(k, e))
        return;     /* reported at that constant (5.9) */
    struct OobSearch s = { k, 0 };
    find_oob_index(&s, e);
    if (s.found)
        kerr(k, s.found, "constant-index-out-of-bounds",
             "the index is past the end of the constant `%s`",
             type_name(k->c, final_type(k, ast_node(k->ast, s.found)->a)));
    else if (k->c->error_count == 0)
        not_implemented(k->c, k->ast, e, "a constant expression whose evaluation traps");
}

/* Each distinct type is walked once per outermost call (WalkMemo). */
void default_var_of(Checker *k, TypeId t, int depth)
{
    Compiler *c = k->c;
    uint32_t m, seen;
    if (depth > 200 || !type_mentions_var(c, t) || tmemo_get(&k->dmemo, t, &seen))
        return;
    TypeId key = t;
    if (!var_enter(k, &t, &m))
        return;
    const Type *ty = type_get(c, t);
    if (ty->kind == TY_VAR) {
        uint32_t r = var_root(k, ty->a);
        if (k->vars.items[r].cls != VC_ANY)
            k->vars.items[r].bound = k->vars.items[r].cls == VC_FLOAT ? TY_F64 : TY_I64;
        return;
    }
    tmemo_enter(k, &k->dmemo);
    if (ty->kind == TY_TUPLE) {
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            default_var_of(k, type_list(c, t)[i], depth + 1);
    } else if (ty->kind >= TY_ARRAY && ty->kind <= TY_RANGE && ty->kind != TY_TUPLE) {
        default_var_of(k, ty->a, depth + 1);
    }
    tmemo_put(k, &k->dmemo, key, 1);
    tmemo_leave(&k->dmemo);
    var_leave(k, m);
}

void eval_consts_from(Checker *k, uint32_t from)
{
    for (uint32_t i = from; i < k->consts.len; i++)
        default_var_of(k, k->t->type[k->consts.items[i]], 0);
    for (uint32_t i = from; i < k->consts.len; i++)
        eval_node(k, k->consts.items[i]);
}

/* Whether an error of this body before error count `errs` lies within
 * node `at`. */
static bool error_within(Checker *k, NodeId at, uint32_t errs)
{
    Compiler *c = k->c;
    if (errs == k->errors_at_start)
        return false;
    Span sp = ast_span(k->ast, at);
    for (uint32_t i = k->diags_at_start; i < c->diags.len; i++) {
        const Diagnostic *d = &c->diags.items[i];
        if (d->severity == SEV_ERROR && d->file == k->file && d->offset >= sp.start
            && d->offset < sp.end)
            return true;
    }
    return false;
}

/* ---- No type contains itself (8.2) ---------------------------------------------------------- */

/* The bindings of Checker.binds form a graph: a bound variable points to
 * its binding, an open type to its open parts, and a variable inside one
 * to its representative. A cycle in it is a type that contains itself.
 * Unification does no occurs check: walks over types mark the variables
 * they are inside (var_enter), so none runs around a cycle, and the cycle
 * is found here, once per body, by a depth-first search that visits each
 * variable and each distinct open type once. Only when there is one is
 * the first binding that closed a cycle searched for, by bisection over
 * the log: O(m log m) in a rejected body only. */

typedef struct AcyFrame {
    uint32_t node;              /* var root << 1 | 1, or open TypeId << 1 */
    uint32_t begin, next, end;  /* its successors in AcyWalk.succ, and those left */
} AcyFrame;

typedef struct AcyWalk {
    U32Map color;               /* node + 1: 1 on the stack, 2 done */
    Vec(AcyFrame) stack;
    Vec(uint32_t) succ;
    uint32_t *ev;               /* var root: its index in binds + 1, or 0 */
    uint32_t limit;             /* the bindings binds[0 .. limit) are in the graph */
    bool breaking;              /* bind the variable closing each cycle to TY_ERROR */
} AcyWalk;

static void acy_part(Checker *k, AcyWalk *w, TypeId t)
{
    if (type_mentions_var(k->c, t))
        vec_push(&k->c->arena, &w->succ, type_kind(k->c, t) == TY_VAR
                     ? var_root(k, type_get(k->c, t)->a) << 1 | 1 : t << 1);
}

/* Pushes the successors of node, the parts any_var_rec walks. */
static void acy_succ(Checker *k, AcyWalk *w, uint32_t node)
{
    Compiler *c = k->c;
    if (node & 1) {
        uint32_t e = w->ev[node >> 1];
        if (e && e <= w->limit && k->vars.items[node >> 1].bound != TY_ERROR)
            acy_part(k, w, k->binds.items[e - 1].type);
        return;
    }
    TypeId t = node >> 1;
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_ARRAY: case TY_VECTOR: case TY_MATRIX:
        if (ty->flags & TYF_PLEN)
            acy_part(k, w, (TypeId)ty->n);
        acy_part(k, w, ty->a);
        return;
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_PTR:
    case TY_TILE: case TY_COMPLEX: case TY_SHARED:
        acy_part(k, w, ty->a);
        return;
    case TY_ERRUNION:
        acy_part(k, w, ty->a);
        acy_part(k, w, (TypeId)ty->n);
        return;
    case TY_TUPLE: case TY_IFACE: case TY_TARGS: case TY_FN: case TY_CEXPR: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t i = 0; i < n; i++)
            if (ty->kind != TY_FN || i == 0 || i % 2)
                acy_part(k, w, type_list(c, t)[i]);
        return;
    }
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
        const Decl *dp = decl_get(c, type_decl(c, t));
        if (dp->generic)
            for (uint32_t i = 0; i < decl_get(c, dp->generic)->ntparams; i++)
                acy_part(k, w, dp->targs[i]);
        return;
    }
    case TY_PAYLOAD:
        acy_part(k, w, type_nominal(c, TY_ENUM, ty->a));
        return;
    default:
        return;
    }
}

/* Whether the graph of binds[0 .. w->limit) has a cycle. When breaking,
 * each cycle is broken at the last variable on the stack, which lies on
 * it, and the walk goes on. */
static bool acy_walk(Checker *k, AcyWalk *w)
{
    Arena *a = &k->c->arena;
    w->color = (U32Map){ 0 };
    bool cycle = false;
    for (uint32_t s = 0; s < w->limit; s++) {
        uint32_t root = k->binds.items[s].var << 1 | 1, col;
        if (u32map_get(&w->color, root + 1, &col))
            continue;
        w->stack.len = w->succ.len = 0;
        u32map_put(a, &w->color, root + 1, 1);
        vec_push(a, &w->stack, ((AcyFrame){ root, 0, 0, 0 }));
        acy_succ(k, w, root);
        w->stack.items[0].end = w->succ.len;
        while (w->stack.len) {
            AcyFrame *f = &w->stack.items[w->stack.len - 1];
            if (f->next == f->end) {
                u32map_put(a, &w->color, f->node + 1, 2);
                w->succ.len = f->begin;
                w->stack.len--;
                continue;
            }
            uint32_t to = w->succ.items[f->next++];
            if (!u32map_get(&w->color, to + 1, &col)) {
                uint32_t begin = w->succ.len;
                acy_succ(k, w, to);
                u32map_put(a, &w->color, to + 1, 1);
                vec_push(a, &w->stack, ((AcyFrame){ to, begin, begin, w->succ.len }));
            } else if (col == 1) {
                if (!w->breaking)
                    return true;
                cycle = true;
                for (uint32_t i = w->stack.len; i-- > 0;) {
                    uint32_t nd = w->stack.items[i].node;
                    if ((nd & 1) && k->vars.items[nd >> 1].bound != TY_ERROR) {
                        k->vars.items[nd >> 1].bound = TY_ERROR;
                        /* its one successor is behind it: nothing to skip */
                        break;
                    }
                }
            }
        }
    }
    return cycle;
}

/* Rejects a body whose bindings make a type contain itself: type-mismatch
 * at the expression whose check made the first binding that closed a
 * cycle (8.2), and the variables closing cycles bound to the error type,
 * so that the rest of the body's finish sees no cycle. */
static void check_acyclic(Checker *k)
{
    uint32_t m = k->binds.len;
    if (!m)
        return;
    Arena *a = &k->c->arena;
    AcyWalk w = { 0 };
    w.ev = arena_alloc(a, (k->vars.len + 1) * sizeof *w.ev);
    memset(w.ev, 0, (k->vars.len + 1) * sizeof *w.ev);
    for (uint32_t i = 0; i < m; i++)
        w.ev[k->binds.items[i].var] = i + 1;
    w.limit = m;
    if (!acy_walk(k, &w))
        return;
    uint32_t lo = 1, hi = m;    /* the first prefix with a cycle is in [lo, hi] */
    while (lo < hi) {
        w.limit = lo + (hi - lo) / 2;
        if (acy_walk(k, &w))
            hi = w.limit;
        else
            lo = w.limit + 1;
    }
    const VarBind *b = &k->binds.items[lo - 1];
    kerr(k, b->site ? b->site : k->vars.items[b->var].at, "type-mismatch",
         "this would make a type contain itself (8.2)");
    w.limit = m;
    w.breaking = true;
    acy_walk(k, &w);
}

void checker_finish(Checker *k)
{
    Compiler *c = k->c;
    check_acyclic(k);
    uint32_t errs = c->error_count;
    if (c->dump && k->body)
        for (uint32_t i = 0; i < k->typed.len; i++) {
            TypeId t = k->t->type[k->typed.items[i]];
            /* Only a root: an untyped parent consumes the others' values. */
            if (type_kind(c, t) != TY_VAR || !(k->t->flags[k->typed.items[i]] & NFL_ROOT))
                continue;
            uint32_t r = var_root(k, type_get(c, t)->a);
            if (!k->vars.items[r].bound && k->vars.items[r].cls != VC_ANY)
                vec_push(&c->arena, &k->dflt, k->typed.items[i]);
        }
    for (uint32_t v = 0; v < k->vars.len; v++) {
        uint32_t r = var_root(k, v);
        if (k->vars.items[r].bound)
            continue;
        if (k->vars.items[r].cls == VC_ANY) {
            /* A type that no rule of 8.2 determined. An error inside the
             * expression that needs it is often its cause: then it is not
             * reported. */
            if (!error_within(k, k->vars.items[r].at, errs))
                kerr(k, k->vars.items[r].at, "cannot-infer-type", "the type here cannot be inferred");
            k->vars.items[r].bound = TY_ERROR;
            continue;
        }
        k->vars.items[r].bound = k->vars.items[r].cls == VC_FLOAT ? TY_F64 : TY_I64;
    }
    for (uint32_t i = 0; i < k->typed.len; i++) {
        NodeId n = k->typed.items[i];
        k->t->type[n] = zonk(k, k->t->type[n], 0);
        if (k->t->coerce[n])
            k->t->coerce[n] = zonk(k, k->t->coerce[n], 0);
    }
    if (k->body) {
        for (uint32_t i = 0; i < k->body->locals.len; i++)
            k->body->locals.items[i].type = zonk(k, k->body->locals.items[i].type, 0);
        for (uint32_t i = 0; i < k->body->unwraps.len; i++)
            k->body->unwraps.items[i].raw = zonk(k, k->body->unwraps.items[i].raw, 0);
    }
    kernel_spec_finish(k);
    generic_finish(k);
    check_moves(k);
    for (uint32_t i = 0; i < k->deferred.len; i++)
        run_deferred(k, &k->deferred.items[i]);
    check_format_specs(k);
    for (uint32_t i = 0; i < k->consts.len; i++)
        eval_node(k, k->consts.items[i]);
    for (uint32_t i = 0; i < k->matches.len; i++)
        analyze_match(k, k->matches.items[i]);
    for (uint32_t i = 0; i + 1 < k->if_lets.len; i += 2)
        analyze_if_let(k, k->if_lets.items[i], k->if_lets.items[i + 1]);
    check_kernel_body(k);
    (void)c;
}

/* ---- Module-level constants, lets and vars ------------------------------------------ */


/* Evaluates the initializer of module-level const/let/var d once.
 * Returns false if it failed (reported). */
static bool eval_decl(Compiler *c, DeclId d)
{
    struct CheckState *cs = state(c);
    if (cs->decl_eval[d] == DE_DONE)
        return !cs->decl_bad[d];
    Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    if (cs->decl_eval[d] == DE_RUNNING) {
        diag_at(c, ast, dp->node, "non-constant-initializer", "`%s` is defined in terms of itself",
                sym_text(&c->names, dp->name));
        cs->decl_bad[d] = true;
        cs->decl_eval[d] = DE_DONE;
        return false;
    }
    if (cs->eval_depth >= MAX_EVAL_DEPTH) {
        diag_at(c, ast, dp->node, "nesting-too-deep", "constants refer to each other too deeply");
        return false;
    }
    program_resolve_decl(c, d);
    dp = decl_get(c, d);
    if (dp->whole) {
        /* A name of a tuple `let`: its element of the whole value. */
        cs->decl_eval[d] = DE_RUNNING;
        cs->eval_depth++;
        bool ok = eval_decl(c, dp->whole) && decl_get(c, d)->type != TY_ERROR;
        dp = decl_get(c, d);
        ConstValue v = ok ? cs->result->decl_const[dp->whole] : (ConstValue){ 0 };
        TypeId t = decl_get(c, dp->whole)->type;
        for (uint32_t i = 0; ok && i < dp->path_len; i++) {
            t = type_underlying(c, t);
            TypeId et = type_list(c, t)[dp->path[i]];
            v = v.kind == CV_AGGREGATE && dp->path[i] < v.nelems ? v.elems[dp->path[i]] : zero_value(c, et);
            t = et;
        }
        cs->eval_depth--;
        cs->decl_eval[d] = DE_DONE;
        cs->decl_bad[d] = !ok;
        cs->result->decl_const[d] = v;
        return ok;
    }
    cs->decl_eval[d] = DE_RUNNING;
    cs->eval_depth++;
    NodeId init = ast_node(ast, dp->node)->c;
    TypeId type = dp->type;
    bool untyped_const = dp->kind == DK_CONST && type_is_untyped(type);
    bool infer = type == TY_NONE || untyped_const;
    bool bad = type == TY_ERROR || (type == TY_NONE && !init);
    ConstValue value = { 0 };
    if (!bad && !infer && dp->kind == DK_CONST && type_kind(c, type) == TY_ERRUNION) {
        /* A constant is never an error union (4.1). */
        diag_at(c, ast, dp->node, "const-error-union", "`%s` cannot have the error union type `%s`",
                sym_text(&c->names, dp->name), type_name(c, type));
        bad = true;
    }
    if (!bad && !infer && type_po_bad(c, type, false)) {
        /* Module-level storage outlives every borrow (3.6, 4.6). */
        storage_error(c, ast, dp->node, dp->name, type);
        bad = true;
    }
    if (!bad && !infer && (dp->kind == DK_VAR || dp->kind == DK_TASK_LOCAL) && type_class(c, type) != TC_PLAIN) {
        /* Module-level and task-local variables are plain-only (4.6). */
        diag_at(c, ast, dp->node, "module-var-not-plain", "`%s` must have a plain type, not `%s`",
                sym_text(&c->names, dp->name), type_name(c, type));
        bad = true;
    }
    if (!bad && (dp->attrs & DA_EXTERN)) {
        value = zero_value(c, type);
    } else if (!bad && !init && !has_zero_value(c, type, 0)) {
        diag_at(c, ast, dp->node, "no-zero-value",
                "`%s` needs an initializer: `%s` has no zero value (4.6)",
                sym_text(&c->names, dp->name), type_name(c, type));
        bad = true;
    } else if (!bad && !init) {
        value = zero_value(c, type);
    } else if (!bad) {
        Checker k;
        checker_init(&k, c, dp->file, 0);
        const Node *initial = ast_node(ast, init);
        bool embedded = initial->kind == N_STRING_LIT && (initial->flags & NF_EMBEDDED);
        NodeId alias = init;
        while (ast_node(ast, alias)->kind == N_PAREN) alias = ast_node(ast, alias)->a;
        bool direct_alias = dp->kind == DK_CONST &&
            (ast_node(ast, alias)->kind == N_NAME || ast_node(ast, alias)->kind == N_MEMBER);
        if (infer || embedded || direct_alias) {
            check_expr(&k, init, TY_NONE);
            if (direct_alias) {
                Res source = k.t->res[alias];
                embedded = source.kind == RES_DECL && cs->decl_input[source.id];
            }
            if (!infer && !embedded) check_expect(&k, init, type);
        } else {
            check_expect(&k, init, type);
        }
        /* Input types survive direct const aliases, including imported names.
         * Ordinary value uses and computed expressions keep normal conversions. */
        cs->decl_input[d] = embedded;
        if (embedded && !infer && k.t->type[init] != type) {
            diag_at(c, ast, init, "type-mismatch", "embedded input has fixed type `%s`, not `%s`",
                    type_name(c, k.t->type[init]), type_name(c, type));
            bad = true;
        }
        uint16_t f = k.t->flags[init];
        if (!(f & NFL_CONST)) {
            if (c->error_count == k.errors_at_start)
                diag_at(c, ast, init, "non-constant-initializer",
                        "the initializer of `%s` is not a constant expression",
                        sym_text(&c->names, dp->name));
            bad = true;
            checker_finish(&k);
        } else if (untyped_const && (f & NFL_UNTYPED)) {
            consume(&k, init);
            Exact e = k.t->exact[init];
            checker_finish(&k);
            cs->decl_exact[d] = e;
            decl_get(c, d)->type = e.is_float ? TY_UNTYPED_FLOAT : TY_UNTYPED_INT;
        } else {
            checker_finish(&k);
            if (infer)
                decl_get(c, d)->type = k.t->type[init];
            if (infer && type_po_bad(c, decl_get(c, d)->type, false)) {
                storage_error(c, ast, dp->node, dp->name, decl_get(c, d)->type);
                bad = true;
            }
            else if (infer && (dp->kind == DK_VAR || dp->kind == DK_TASK_LOCAL)
                     && type_class(c, decl_get(c, d)->type) != TC_PLAIN && decl_get(c, d)->type != TY_ERROR) {
                diag_at(c, ast, dp->node, "module-var-not-plain", "`%s` must have a plain type, not `%s`",
                        sym_text(&c->names, dp->name), type_name(c, decl_get(c, d)->type));
                bad = true;
            }
            require_const_value(&k, init, k.errors_at_start);
            if ((k.t->flags[init] & (NFL_DONE | NFL_BAD)) != NFL_DONE)
                bad = true;
            else
                value = coerced_const(&k, init);
        }
        if (c->error_count != k.errors_at_start)
            bad = true;
    }
    if (bad && decl_get(c, d)->type == TY_NONE)
        decl_get(c, d)->type = TY_ERROR;
    cs->eval_depth--;
    cs->decl_eval[d] = DE_DONE;
    cs->decl_bad[d] = bad;
    cs->result->decl_const[d] = value;
    return !bad;
}

TypeId decl_value(Checker *k, DeclId d, NodeId use)
{
    Compiler *c = k->c;
    Decl *dp = decl_get(c, d);
    if (dp->kind != DK_CONST) {
        program_resolve_decl(c, d);
        if (decl_get(c, d)->type == TY_NONE)
            eval_decl(c, d);
        return set_type(k, use, decl_get(c, d)->type == TY_NONE ? TY_ERROR : decl_get(c, d)->type);
    }
    bool ok = eval_decl(c, d);
    dp = decl_get(c, d);
    if (!ok) {
        k->t->flags[use] |= NFL_CONST | NFL_BAD;
        return set_type(k, use, type_is_untyped(dp->type) ? TY_ERROR : dp->type);
    }
    if (type_is_untyped(dp->type)) {
        Exact e = k->cs->decl_exact[d];
        TypeId v = new_var(k, e.is_float ? VC_FLOAT : VC_INT);
        mark_untyped(k, use, e);
        return set_type(k, use, v);
    }
    k->t->flags[use] |= NFL_CONST | NFL_DONE | NFL_TYPED;
    k->t->konst[use] = k->cs->result->decl_const[d];
    return set_type(k, use, dp->type);
}

/* ---- Enum values and field defaults ------------------------------------------------- */

void enum_values(Compiler *c, DeclId d)
{
    struct CheckState *cs = state(c);
    if (d >= cs->ndecls || decl_get(c, d)->generic)
        return;                         /* an instantiation: no integer type */
    if (cs->decl_eval[d] != DE_TODO)
        return;
    cs->decl_eval[d] = DE_RUNNING;
    program_resolve_decl(c, d);
    Decl *dp = decl_get(c, d);
    TypeId it = dp->base;
    const Ast *ast = file_ast(c, dp->file);
    __int128 next = 0;
    bool reported = false, valid = true;
    for (uint32_t i = 0; i < dp->count; i++) {
        Variant *v = decl_variant(c, d, i);
        if (v->value_expr) {
            if (!it) {
                diag_at(c, ast, v->value_expr, "type-mismatch",
                        "only an enum with an integer type has variant values");
                continue;
            }
            Checker k;
            checker_init(&k, c, dp->file, 0);
            check_expect(&k, v->value_expr, it);
            uint16_t f = k.t->flags[v->value_expr];
            if (!(f & NFL_CONST) && c->error_count == k.errors_at_start)
                diag_at(c, ast, v->value_expr, "non-constant-initializer",
                        "an enum value must be a constant expression");
            checker_finish(&k);
            if (f & NFL_CONST)
                require_const_value(&k, v->value_expr, k.errors_at_start);
            f = k.t->flags[v->value_expr];
            if ((f & (NFL_DONE | NFL_BAD)) == NFL_DONE) {
                ConstValue cv = k.t->konst[v->value_expr];
                next = cv.neg ? -(__int128)(cv.mag - 1) - 1 : (__int128)cv.mag;
                valid = true;
            } else {
                valid = false;
                reported = true;
            }
        } else if (it && i > 0 && valid) {
            Big b = big_from_u128(c, next < 0, next < 0 ? (unsigned __int128)(-(next + 1)) + 1
                                                        : (unsigned __int128)next);
            Big one = big_from_u128(c, false, 1), r;
            big_add(c, b, one, &r);
            if (!int_fits(it, r)) {
                if (!reported)
                    diag_at(c, ast, v->node, "constant-does-not-fit",
                            "the value of `%s` does not fit in `%s`",
                            sym_text(&c->names, v->name), type_name(c, it));
                reported = true;
                valid = false;
            } else {
                next += 1;
            }
        }
        decl_variant(c, d, i)->value = next;
    }
    cs->decl_eval[d] = DE_DONE;
}

/* Whether default `def`, a CALL that is not a constant, is a call that a
 * field default may be (4.4): of a named function, an associated function
 * or a method reached through a type, with constant arguments. */
static bool default_call(Checker *k, NodeId def)
{
    const Ast *ast = k->ast;
    const Node *n = ast_node(ast, def);
    NodeKind ck = (NodeKind)ast_node(ast, n->a)->kind;
    if (ck != N_NAME && ck != N_MEMBER && ck != N_DOT_NAME && ck != N_INDEX)
        return false;
    Res r = k->t->res[n->a];
    if (!(r.kind == RES_DECL && decl_get(k->c, r.id)->kind == DK_FN) && r.kind != RES_BUILTIN)
        return false;
    for (uint32_t i = 0; i < ast_list_len(ast, n->b); i++)
        if (!(k->t->flags[ast_list(ast, n->b)[i]] & NFL_CONST))
            return false;
    return true;
}

bool field_default_is_call(Compiler *c, uint32_t fi)
{
    struct CheckState *cs = state(c);
    while (fi >= cs->nfields && c->prog->fields.items[fi].origin)
        fi = c->prog->fields.items[fi].origin - 1;
    if (fi >= cs->nfields)
        return false;
    ConstValue v;
    field_default_value(c, fi, &v);
    return cs->result->field_call[fi] != NULL;
}

bool field_default_value(Compiler *c, uint32_t fi, ConstValue *out)
{
    struct CheckState *cs = state(c);
    CheckResult *r = cs->result;
    if (fi >= cs->nfields) {
        /* A field of an instantiation of a generic type: its generic's
         * default, unless that depends on the type parameters. */
        const Field *f = &c->prog->fields.items[fi];
        uint32_t o = f->origin - 1;
        if (!f->origin || o >= cs->nfields)
            return false;
        const Field *of = &c->prog->fields.items[o];
        if (!of->default_value)
            return false;
        if (type_is_open(c, of->type)) {
            not_implemented(c, file_ast(c, cs->field_file[o]), of->default_value,
                            "the default of a field whose type is a type parameter");
            return false;
        }
        return field_default_value(c, o, out);
    }
    if (cs->field_eval[fi] == DE_DONE) {
        *out = r->field_default[fi];
        return r->field_default[fi].kind != CV_NONE;
    }
    if (cs->field_eval[fi] == DE_RUNNING)
        return false;
    cs->field_eval[fi] = DE_RUNNING;
    Field *f = &c->prog->fields.items[fi];
    NodeId def = f->default_value;
    /* The field's file: the one whose AST holds the FIELD node. Fields are
     * only reached through their declaration, so find it. */
    uint32_t file = cs->field_file ? cs->field_file[fi] : 0;
    ConstValue v = { 0 };
    if (def && f->type != TY_ERROR) {
        Checker k;
        checker_init(&k, c, file, 0);
        const Ast *ast = k.ast;
        /* A call may be a default (4.4): it is checked as a body of its
         * own, which the lowering calls at each literal that leaves the
         * field out (lower.c, default_instance). */
        bool call = ast_node(ast, def)->kind == N_CALL;
        CheckedBody *b = NULL;
        if (call) {
            b = arena_alloc(&c->arena, sizeof *b);
            b->fn = cs->field_owner ? cs->field_owner[fi] : 0;
            b->file = file;
            b->node_type = k.t->type;
            b->node_coerce = k.t->coerce;
            b->node_res = k.t->res;
            b->node_const = k.t->konst;
            b->node_flags = k.t->flags;
            b->ret = f->type;
            k.body = b;
            k.ret = f->type;
            scope_open(&k);
        }
        check_expect(&k, def, f->type);
        uint16_t fl = k.t->flags[def];
        bool is_call = false;
        if (!(fl & NFL_CONST) && c->error_count == k.errors_at_start) {
            if (call && default_call(&k, def))
                is_call = true;
            else
                diag_at(c, ast, def, "non-constant-initializer",
                        "a field default must be a constant expression, or a call of a named "
                        "function with constant arguments");
        }
        if (call)
            scope_close(&k);
        checker_finish(&k);
        if (is_call && c->error_count == k.errors_at_start)
            r->field_call[fi] = b;
        if (fl & NFL_CONST)
            require_const_value(&k, def, k.errors_at_start);
        fl = k.t->flags[def];
        /* As converted to the field's type: `?T` holds its value as a
         * member. */
        if ((fl & (NFL_DONE | NFL_BAD)) == NFL_DONE)
            v = coerced_const(&k, def);
    }
    r->field_default[fi] = v;
    cs->field_eval[fi] = DE_DONE;
    *out = v;
    return v.kind != CV_NONE;
}

/* ---- Types and array lengths inside bodies ---------------------------------------------- */

static NameRef local_name_cb(void *ctx, Sym name)
{
    Checker *k = ctx;
    uint32_t l;
    if (lookup_local(k, name, &l))
        return (NameRef){ NK_LOCAL, l };
    return (NameRef){ NK_NONE, 0 };
}

bool eval_length(Checker *k, NodeId e, const char *slug, uint64_t *len)
{
    Compiler *c = k->c;
    uint32_t mark = k->consts.len, errs = c->error_count;
    if (!slug) {
        check_expect(k, e, TY_I64);
        if (errs != c->error_count)
            return false;
        if (!(k->t->flags[e] & NFL_CONST)) {
            kerr(k, e, "non-constant-initializer", "an array length must be a constant expression");
            return false;
        }
    } else {
        /* Errors inside the expression keep their own slugs; a value that
         * is not an i64 constant is reported with `slug`. */
        TypeId t = check_expr(k, e, TY_I64);
        if (errs != c->error_count)
            return false;
        if (!coerce_to(k, e, t, TY_I64) || !(k->t->flags[e] & NFL_CONST)) {
            kerr(k, e, slug, "expected a constant expression of type `i64`");
            k->t->flags[e] |= NFL_BAD;
            return false;
        }
    }
    eval_consts_from(k, mark);
    require_const_value(k, e, errs);
    if ((k->t->flags[e] & (NFL_DONE | NFL_BAD)) != NFL_DONE)
        return false;
    ConstValue v = k->t->konst[e];
    if (v.neg) {
        kerr(k, e, slug ? slug : "constant-does-not-fit", "length must be non-negative");
        k->t->flags[e] |= NFL_BAD;
        return false;
    }
    *len = (uint64_t)v.mag;
    return true;
}

static bool length_cb(void *ctx, NodeId e, const char *slug, uint64_t *len)
{
    return eval_length(ctx, e, slug, len);
}

/* ---- Counts computed from constant parameters (8.2) ------------------------------------- */

/* A part of a count that uses no constant parameter: its value, which the
 * checker computes, reporting its errors. */
static bool count_value(Checker *k, NodeId node, CxPoly *out)
{
    Compiler *c = k->c;
    uint32_t errs = c->error_count;
    ConstValue v;
    uint16_t f = k->t->flags[node];
    if ((f & (NFL_CONST | NFL_UNTYPED | NFL_ROOT | NFL_DONE | NFL_BAD)) == (NFL_CONST | NFL_UNTYPED)) {
        /* An untyped constant beside a part that uses a parameter: it
         * meets that part's type, which it must fit (2.7). */
        TypeId t = type_underlying(c, final_type(k, node));
        if (!type_is_integer(t))
            t = TY_I64;
        if (!exact_to_cv(k, k->t->exact[node], t, &v)) {
            kerr(k, node, "constant-overflow", "this constant does not fit `%s`", tname(k, t));
            return false;
        }
    } else if (!child_value(k, node, &v)) {
        v.kind = CV_NONE;
    }
    if (v.kind == CV_INT) {
        cx_const(out, v.neg ? -(__int128)v.mag : (__int128)v.mag);
        return true;
    }
    if (errs == c->error_count && (f & (NFL_CONST | NFL_BAD)) == (NFL_CONST | NFL_BAD)) {
        /* `sizeof(T)` of a type that mentions a type parameter (8.2). */
        if (c->prog->count_arg)
            kerr(k, node, "non-constant-argument", "the argument of a constant parameter must be a constant expression");
        else
            kerr(k, node, "non-constant-initializer", "an array length must be a constant expression");
    } else if (errs == c->error_count)
        not_implemented(c, k->ast, node, "this form in a count computed from constant parameters");
    return false;
}

/* The integer type of a part of a count, for an operation other than
 * `+`, `-` and `*`; 0 after reporting one it does not take. */
static TypeId count_type(Checker *k, NodeId node)
{
    TypeId t = type_underlying(k->c, final_type(k, node));
    if (type_is_integer(t) && type_bits(t) <= 64)
        return t;
    not_implemented(k->c, k->ast, node, "a count computed in a type other than an integer type of at most 64 bits");
    return 0;
}

/* The count `node` as a polynomial over the constant parameters of
 * k->generic, or in an instance over their arguments; *open when it uses
 * one. A local `const` stands for its initializer, `memo` holding those
 * met: initializer -> 1 when closed, or its count + 2. */
static bool count_node(Checker *k, NodeId node, CxPoly *out, bool *open, U32Map *memo, int depth)
{
    Compiler *c = k->c;
    const Node *n = ast_node(k->ast, node);
    while (n->kind == N_PAREN) {
        node = n->a;
        n = ast_node(k->ast, node);
    }
    *open = false;
    if (depth > 100) {
        not_implemented(c, k->ast, node, "a count nested this deeply");
        return false;
    }
    CxPoly a, b;
    bool oa = false, ob = false;
    switch (n->kind) {
    case N_NAME: {
        uint32_t l, r;
        if (lookup_local(k, n->a, &l)) {
            NodeId init = k->body->locals.items[l].kind == LK_CONST && l < k->local_init.len
                              ? k->local_init.items[l] : 0;
            if (!init)
                break;
            if (!u32map_get(memo, init, &r)) {
                if (!count_node(k, init, out, open, memo, depth + 1))
                    return false;
                r = 1;
                if (*open) {
                    TypeId it = type_underlying(c, final_type(k, init));
                    r = (type_is_integer(it) ? cx_type(c, out, it) : TY_ERROR) + 2;
                }
                u32map_put(&c->arena, memo, init, r);
            }
            if (r == 1)
                break;
            cx_of(c, out, r - 2);
            *open = true;
            return true;
        }
        const Decl *g = k->generic ? decl_get(c, k->generic) : NULL;
        for (uint32_t i = 0; g && i < g->ntparams; i++)
            if (g->tparams[i].name == n->a && g->tparams[i].const_type) {
                cx_of(c, out, k->subst ? k->subst[i] : type_param(c, k->generic, i));
                *open = true;
                return true;
            }
        break;
    }
    case N_BINARY: {
        BinaryOp op = (BinaryOp)n->op;
        bool poly = op == BOP_ADD || op == BOP_SUB || op == BOP_MUL;
        bool other = op == BOP_DIV || op == BOP_REM || op == BOP_SHL || op == BOP_SHR || op == BOP_BIT_AND
                     || op == BOP_BIT_OR || op == BOP_BIT_XOR || op == BOP_ADD_WRAP || op == BOP_SUB_WRAP
                     || op == BOP_MUL_WRAP;
        if (!poly && !other)
            break;
        if (!count_node(k, n->a, &a, &oa, memo, depth + 1) || !count_node(k, n->b, &b, &ob, memo, depth + 1))
            return false;
        if (!oa && !ob)
            break;
        *open = true;
        if (op == BOP_MUL) {
            cx_mul(c, out, &a, &b);
            return true;
        }
        if (poly) {
            *out = a;
            cx_add(c, out, &b, op == BOP_SUB ? -1 : 1);
            return true;
        }
        TypeId t = count_type(k, node), ta = count_type(k, n->a), tb = count_type(k, n->b);
        if (!t || !ta || !tb)
            return false;
        cx_of(c, out, cx_op(c, t, op, cx_type(c, &a, ta), cx_type(c, &b, tb)));
        return true;
    }
    case N_UNARY:
        if (n->op != UOP_NEG && n->op != UOP_BITNOT)
            break;
        if (!count_node(k, n->a, &a, &oa, memo, depth + 1))
            return false;
        if (!oa)
            break;
        *open = true;
        if (n->op == UOP_NEG) {
            cx_const(out, 0);
            cx_add(c, out, &a, -1);
            return true;
        } else {
            TypeId t = count_type(k, node), ta = count_type(k, n->a);
            if (!t || !ta)
                return false;
            cx_of(c, out, cx_op(c, t, CX_UNARY | UOP_BITNOT, cx_type(c, &a, ta), 0));
            return true;
        }
    case N_CAST: {
        if (!count_node(k, n->a, &a, &oa, memo, depth + 1))
            return false;
        if (!oa)
            break;
        *open = true;
        TypeId t = count_type(k, node), ta = count_type(k, n->a);
        if (!t || !ta)
            return false;
        cx_of(c, out, cx_op(c, t, CX_CAST | (uint64_t)ta << 32, cx_type(c, &a, ta), 0));
        return true;
    }
    default:
        break;
    }
    /* A part that uses no parameter, or a form a count does not take. */
    return count_value(k, node, out);
}

/* The count `expr` of type usize, in k: its normal form (count.c). */
static TypeId check_count(Checker *k, NodeId expr)
{
    Compiler *c = k->c;
    uint32_t errs = c->error_count;
    uint32_t mark = k->consts.len;
    /* A length, or a constant argument of another integer type (8.4). */
    TypeId want = c->prog->count_type ? c->prog->count_type : TY_I64;
    c->prog->count_arg = c->prog->count_type != 0;
    c->prog->count_type = 0;
    check_expect(k, expr, want);
    /* Its parts that use no parameter are evaluated here (count_value),
     * and the others are not the checker's to evaluate: in an instance a
     * count that overflows is reported at the use (8.4). */
    for (uint32_t i = mark; i < k->consts.len; i++)
        default_var_of(k, k->t->type[k->consts.items[i]], 0);
    k->consts.len = mark;
    if (errs != c->error_count)
        return TY_ERROR;
    if (!(k->t->flags[expr] & NFL_CONST)) {
        kerr(k, expr, "non-constant-initializer", "an array length must be a constant expression");
        return TY_ERROR;
    }
    U32Map memo = { 0 };
    CxPoly p;
    bool open;
    if (!count_node(k, expr, &p, &open, &memo, 0))
        return TY_ERROR;
    return cx_type(c, &p, want);
}

static TypeId count_cb(void *ctx, NodeId e)
{
    return check_count(ctx, e);
}

static NodeId local_const_cb(void *ctx, Sym name)
{
    Checker *k = ctx;
    uint32_t l;
    if (!lookup_local(k, name, &l) || k->body->locals.items[l].kind != LK_CONST || l >= k->local_init.len)
        return 0;
    return k->local_init.items[l];
}

static bool eval_const_arg(Checker *k, NodeId e, TypeId want, uint64_t *bits)
{
    Compiler *c = k->c;
    uint32_t mark = k->consts.len, errs = c->error_count;
    check_expect(k, e, want);
    if (errs != c->error_count)
        return false;
    if (!(k->t->flags[e] & NFL_CONST)) {
        kerr(k, e, "non-constant-argument", "the argument of a constant parameter must be a constant expression");
        return false;
    }
    if (k->t->flags[e] & NFL_BAD)
        return false;
    eval_consts_from(k, mark);
    require_const_value(k, e, errs);
    if ((k->t->flags[e] & (NFL_DONE | NFL_BAD)) != NFL_DONE)
        return false;
    ConstValue v = k->t->konst[e];
    *bits = v.neg ? (uint64_t)0 - (uint64_t)v.mag : (uint64_t)v.mag;
    return true;
}

static bool const_cb(void *ctx, NodeId e, TypeId want, uint64_t *bits)
{
    return eval_const_arg(ctx, e, want, bits);
}

void resolve_env(Checker *k, ResolveEnv *env)
{
    *env = (ResolveEnv){ .file = k->file, .lookup_local = k->fn ? local_name_cb : NULL,
                         .eval_length = length_cb, .eval_const = const_cb, .eval_count = count_cb,
                         .local_const = k->fn ? local_const_cb : NULL, .ctx = k,
                         .generic = k->generic, .subst = k->subst, .self_type = 0 };
    /* `Self` in the body of a method or associated function (4.3). */
    if (k->fn && decl_get(k->c, k->fn)->kind == DK_FN && decl_get(k->c, k->fn)->owner
        && decl_get(k->c, decl_get(k->c, k->fn)->owner)->kind != DK_INTERFACE)
        env->self_type = owner_self_type(k->c, k->fn, decl_get(k->c, k->fn)->owner);
}

TypeId resolve_local_type(Checker *k, NodeId type_node)
{
    ResolveEnv env;
    resolve_env(k, &env);
    return resolve_type(k->c, &env, type_node);
}

TypeId resolve_local_target(Checker *k, NodeId type_node)
{
    ResolveEnv env;
    resolve_env(k, &env);
    env.target = true;
    return resolve_type(k->c, &env, type_node);
}

bool check_const_argument(Compiler *c, uint32_t file, NodeId expr, TypeId want, uint64_t *bits)
{
    Checker k;
    checker_init(&k, c, file, 0);
    bool ok = eval_const_arg(&k, expr, want, bits);
    checker_finish(&k);
    return ok;
}

bool check_array_length(Compiler *c, uint32_t file, NodeId expr, const char *slug, uint64_t *len)
{
    Checker k;
    checker_init(&k, c, file, 0);
    bool ok = eval_length(&k, expr, slug, len);
    checker_finish(&k);
    return ok;
}

struct SubtreeWalk {
    const Ast *ast;
    Vec(NodeId) nodes;
    Arena *arena;
};

static void subtree_child(void *ctx, NodeId child)
{
    struct SubtreeWalk *w = ctx;
    vec_push(w->arena, &w->nodes, child);
}

TypeId check_param_count(Compiler *c, uint32_t file, DeclId generic, const TypeId *subst, NodeId expr)
{
    Checker k;
    checker_init(&k, c, file, 0);
    /* The expression is checked in the file's tables, where it may also
     * be part of a generic body: its nodes' entries are saved, cleared
     * for this check, and restored after it. An expression is small. */
    struct SubtreeWalk w = { k.ast, { 0 }, &c->arena };
    vec_push(&c->arena, &w.nodes, expr);
    for (uint32_t i = 0; i < w.nodes.len && i < 4096; i++)
        ast_children(k.ast, w.nodes.items[i], subtree_child, &w);
    uint32_t nn = w.nodes.len;
    FileTables *t = k.t, saved = { nn, arena_alloc(&c->arena, nn * sizeof *t->type),
                                   arena_alloc(&c->arena, nn * sizeof *t->coerce),
                                   arena_alloc(&c->arena, nn * sizeof *t->res),
                                   arena_alloc(&c->arena, nn * sizeof *t->konst),
                                   arena_alloc(&c->arena, nn * sizeof *t->exact), arena_alloc(&c->arena, nn) };
    for (uint32_t i = 0; i < nn; i++) {
        NodeId x = w.nodes.items[i];
        saved.type[i] = t->type[x];
        saved.coerce[i] = t->coerce[x];
        saved.res[i] = t->res[x];
        saved.konst[i] = t->konst[x];
        saved.exact[i] = t->exact[x];
        saved.flags[i] = t->flags[x];
        t->type[x] = 0;
        t->coerce[x] = 0;
        memset(&t->res[x], 0, sizeof t->res[x]);
        memset(&t->konst[x], 0, sizeof t->konst[x]);
        memset(&t->exact[x], 0, sizeof t->exact[x]);
        t->flags[x] = 0;
    }
    k.generic = generic;
    k.subst = subst;
    TypeId count = check_count(&k, expr);
    checker_finish(&k);
    for (uint32_t i = 0; i < nn; i++) {
        NodeId x = w.nodes.items[i];
        t->type[x] = saved.type[i];
        t->coerce[x] = saved.coerce[i];
        t->res[x] = saved.res[i];
        t->konst[x] = saved.konst[i];
        t->exact[x] = saved.exact[i];
        t->flags[x] = saved.flags[i];
    }
    return count;
}

/* ---- The driver ---------------------------------------------------------------------- */

/* ---- Finite instantiation (8.4): the report ---------------------------------------- */

static int root_cmp(const void *x, const void *y)
{
    const InstRoot *a = x, *b = y;
    if (a->file != b->file)
        return a->file < b->file ? -1 : 1;
    return a->at < b->at ? -1 : a->at > b->at;
}

/* Whether an error `slug` is reported on the line of node `at` of file
 * `file` already. */
static bool reported_on_line(Compiler *c, uint32_t file, uint32_t line, const char *slug)
{
    for (uint32_t i = 0; i < c->diags.len; i++) {
        const Diagnostic *d = &c->diags.items[i];
        if (d->file == file && d->line == line && !strcmp(d->slug, slug))
            return true;
    }
    return false;
}

/* The errors of the instances the uses need (8.4): the bits of each node
 * flow to the nodes that made it, but not into a node beyond a limit,
 * where the walk on that path ends. Each error is reported once at each
 * use, outside every generic body or naming no type parameter, that
 * leads to it; a lane count or a computed count out of range, one of
 * them, the lane count first. */
static void inst_graph_report(Compiler *c)
{
    InstGraph *g = &c->prog->igraph;
    uint32_t n = g->bits.len, ne = g->edges.len;
    if (!n || !g->roots.len)
        return;
    uint8_t *total = arena_alloc(&c->arena, n + 1);
    memcpy(total, g->bits.items, n);
    /* The makers of each node: by[start[j] .. start[j + 1]). */
    uint32_t *start = arena_alloc(&c->arena, (n + 2) * sizeof *start);
    uint32_t *by = arena_alloc(&c->arena, (ne + 1) * sizeof *by);
    for (uint32_t e = 0; e < ne; e++)
        start[(uint32_t)g->edges.items[e] + 1]++;
    for (uint32_t j = 0; j < n; j++)
        start[j + 1] += start[j];
    uint32_t *fill = arena_alloc(&c->arena, (n + 1) * sizeof *fill);
    memcpy(fill, start, n * sizeof *fill);
    for (uint32_t e = 0; e < ne; e++)
        by[fill[(uint32_t)g->edges.items[e]]++] = (uint32_t)(g->edges.items[e] >> 32);
    uint32_t *work = arena_alloc(&c->arena, (n + 1) * sizeof *work), top = 0;
    bool *queued = arena_alloc(&c->arena, n + 1);
    for (uint32_t j = 0; j < n; j++)
        if (total[j]) {
            work[top++] = j;
            queued[j] = true;
        }
    while (top) {
        uint32_t j = work[--top];
        queued[j] = false;
        for (uint32_t q = start[j]; q < start[j + 1]; q++) {
            uint32_t m = by[q];
            if ((g->bits.items[m] & IB_LIMITS) || (total[m] | total[j]) == total[m])
                continue;
            total[m] |= total[j];
            if (!queued[m]) {
                queued[m] = true;
                work[top++] = m;
            }
        }
    }
    InstRoot *roots = arena_alloc(&c->arena, (g->roots.len + 1) * sizeof *roots);
    uint32_t nr = 0;
    for (uint32_t i = 0; i < g->roots.len; i++)
        if (total[g->roots.items[i].node])
            roots[nr++] = g->roots.items[i];
    qsort(roots, nr, sizeof *roots, root_cmp);
    /* Beyond the number of instances this compiler supports, every
     * instance made later is beyond it too: reported once, at the first
     * use that leads there outside the standard library if there is one. */
    uint32_t many_at = UINT32_MAX;
    for (uint32_t i = 0; i < nr; i++)
        if ((total[roots[i].node] & IB_MANY)
            && (many_at == UINT32_MAX || (file_in_std(c, roots[many_at].file) && !file_in_std(c, roots[i].file))))
            many_at = i;
    for (uint32_t i = 0; i < nr;) {
        uint8_t bits = 0;
        uint32_t j = i;
        for (; j < nr && !root_cmp(&roots[i], &roots[j]); j++)
            bits |= total[roots[j].node];
        const Ast *ast = file_ast(c, roots[i].file);
        uint32_t line = ast_span(ast, roots[i].at).line;
        static const struct {
            uint8_t bit;
            const char *slug;
        } kinds[] = {
            { IB_TOO_LARGE, "instantiation-too-large" }, { IB_DEEP, "type-too-deep" },
            { IB_COMPLEX, "type-too-complex" }, { IB_MANY, "too-many-instances" },
            { IB_LANES, "invalid-builtin-type-argument" }, { IB_COUNT, "constant-overflow" },
        };
        if (bits & IB_LANES)
            bits &= (uint8_t)~IB_COUNT;
        if (!(many_at >= i && many_at < j))
            bits &= (uint8_t)~IB_MANY;
        for (uint32_t k = 0; k < sizeof kinds / sizeof *kinds; k++) {
            if (!(bits & kinds[k].bit) || reported_on_line(c, roots[i].file, line, kinds[k].slug))
                continue;
            switch (kinds[k].bit) {
            case IB_TOO_LARGE:
                diag_at(c, ast, roots[i].at, kinds[k].slug,
                        "this use needs an instance whose type arguments are deeper than %d (8.4)", INST_MAX_DEPTH);
                break;
            case IB_DEEP:
                diag_at(c, ast, roots[i].at, kinds[k].slug,
                        "this use needs an instance that needs a type deeper than %d (3.10, 8.4)", TYPE_MAX_DEPTH);
                break;
            case IB_COMPLEX:
                diag_at(c, ast, roots[i].at, kinds[k].slug,
                        "this use needs an instance that needs a type larger than 4,096 parts (3.10, 8.4)");
                break;
            case IB_MANY:
                diag_at(c, ast, roots[i].at, kinds[k].slug,
                        "this use needs more instances of generic declarations than this compiler supports "
                        "(8.4, an implementation limit)");
                break;
            default:
                diag_at(c, ast, roots[i].at, kinds[k].slug, "%s",
                        kinds[k].bit == IB_LANES ? LANE_ERROR_TEXT : COUNT_ERROR_TEXT);
                break;
            }
        }
        i = j;
    }
}

CheckResult *check_program(Compiler *c)
{
    Program *p = c->prog;
    grow_state(c);
    struct CheckState *cs = state(c);
    /* The file of every field, for evaluating defaults. */
    cs->field_file = arena_alloc(&c->arena, (p->fields.len + 1) * sizeof *cs->field_file);
    cs->field_owner = arena_alloc(&c->arena, (p->fields.len + 1) * sizeof *cs->field_owner);
    for (DeclId d = 1; d < p->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        if (dp->kind == DK_STRUCT || dp->kind == DK_UNION) {
            for (uint32_t i = 0; i < dp->count; i++) {
                cs->field_file[dp->first + i] = dp->file;
                cs->field_owner[dp->first + i] = d;
            }
        } else if (dp->kind == DK_ENUM) {
            for (uint32_t i = 0; i < dp->count; i++) {
                Variant *v = decl_variant(c, d, i);
                for (uint32_t f = 0; f < v->field_count; f++) {
                    cs->field_file[v->first_field + f] = dp->file;
                    cs->field_owner[v->first_field + f] = d;
                }
            }
        }
    }
    for (DeclId d = 1; d < p->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        switch (dp->kind) {
        case DK_ENUM:
            enum_values(c, d);
            break;
        case DK_STRUCT: case DK_UNION:
            for (uint32_t i = 0; i < dp->count; i++) {
                ConstValue v;
                field_default_value(c, dp->first + i, &v);
            }
            break;
        case DK_CONST: case DK_LET: case DK_VAR: case DK_TASK_LOCAL:
            eval_decl(c, d);
            break;
        case DK_ONCE_LET:
            check_once_let(c, d);
            break;
        default:
            break;
        }
    }
    for (uint32_t f = 0; f < p->files.len; f++) {
        const Ast *ast = file_ast(c, f);
        if (!ast || !ast->root)
            continue;
        ListId items = ast_node(ast, ast->root)->b;
        uint32_t ni = ast_list_len(ast, items);
        for (uint32_t i = 0; i < ni; i++) {
            NodeId decl = ast_node(ast, ast_list(ast, items)[i])->b;
            const Node *dn = ast_node(ast, decl);
            if (dn->kind != N_STATIC_ASSERT)
                continue;
            Checker k;
            checker_init(&k, c, f, 0);
            uint32_t cfrom = k.consts.len;
            check_expect(&k, dn->a, TY_BOOL);
            if (dn->b)
                check_expect(&k, dn->b, TY_STR);
            eval_consts_from(&k, cfrom);
            if ((k.t->flags[dn->a] & NFL_CONST) && !(k.t->flags[dn->a] & NFL_BAD)) {
                ConstValue cv = coerced_const(&k, dn->a);
                if (cv.kind == CV_BOOL && !cv.mag)
                    kerr(&k, decl, "static-assert-failed", "static_assert condition evaluated to false");
            }
        }
    }
    /* The build cache: which declarations this run checks, and which it
     * takes from earlier runs (incr.h). */
    if (c->incr) {
        incr_plan(c);
        /* The run starts again with more modules loaded (incr.h). */
        if (incr_restarting(c))
            return cs->result;
    }
    for (DeclId d = 1; d < p->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        if (dp->kind != DK_FN || d >= cs->ndecls || cs->result->bodies[d])
            continue;
        const Ast *ast = file_ast(c, dp->file);
        if (!(ast_node(ast, dp->node)->flags & NF_HAS_BODY) || dp->type == TY_ERROR)
            continue;
        uint32_t unit = c->incr ? incr_body_begin(c, d) : 0;
        if (unit == UINT32_MAX)
            continue;
        check_body(c, d, NULL, 0);
        if (unit)
            incr_body_end(c);
    }
    /* Kernel recursion and specialization depth (12.2). */
    kernel_graph_check(c);
    /* The instantiations of generic functions, as the bodies checked so
     * far and the instantiations themselves use them: the walk of 8.4,
     * which ends on each path at an instance beyond a limit, and so
     * terminates. A body without errors in its declaration checks
     * without errors in each instantiation (8.4); one that does not is
     * beyond this compiler. After errors elsewhere they are checked only
     * for the errors that the uses making them report, of lane counts,
     * computed counts and the limits of 8.4, and no code is made. */
    if (c->unimplemented)
        return cs->result;
    InstGraph *ig = &p->igraph;
    bool errors_only = c->error_count != 0;
    DeclId scanned = 1;
    for (uint32_t i = 0;; i++) {
        /* The `drop` of each closed instantiation of a generic type with
         * one, as instantiations appear: an instance the type needs,
         * whether or not a value of it is destroyed (7.4, 8.4; DESIGN.md
         * 5.6). */
        for (; scanned < p->decls.len; scanned++) {
            Decl *dp = decl_get(c, scanned);
            if (!dp->generic || dp->beyond || type_is_open(c, dp->type))
                continue;
            if (dp->kind == DK_DISTINCT)
                continue;
            uint32_t tnode = inst_type_node(c, scanned);
            if (decl_get(c, dp->generic)->drop) {
                DeclId dd = decl_get(c, dp->generic)->drop;
                inst_edge(c, tnode, inst_add(c, dd, dp->targs, decl_get(c, dp->generic)->ntparams,
                                             decl_get(c, dd)->file, decl_get(c, dd)->node));
            }
            /* Its `format` too, which a conversion to `dyn Format` or to
             * `Error` reaches through a method table (9.5): made for the
             * code, not needed by the type (8.4). */
            dp = decl_get(c, scanned);
            TypeId fsig;
            DeclId fm = find_method(c, FILE_ANY, dp->type, intern(&c->names, "format", 6), &fsig);
            if (fm && decl_get(c, fm)->nprefix == decl_get(c, dp->generic)->ntparams && decl_get(c, fm)->ntparams == decl_get(c, fm)->nprefix)
                (void)inst_add(c, fm, dp->targs, decl_get(c, dp->generic)->ntparams, decl_get(c, fm)->file,
                               decl_get(c, fm)->node);
        }
        if (i >= cs->inst.len)
            break;
        PendingInstance pi = cs->inst.items[i];
        /* The concrete body was checked as a declaration above. */
        if (pi.beyond || specialized_body(c, pi.fn, pi.args, pi.n))
            continue;
        (void)generic_body(c, pi.fn);
        uint32_t ndiags = c->diags.len, errs = c->error_count, lanes = c->lane_errors, counts = c->count_errors;
        c->deep_types = 0;
        c->complex_types = 0;
        ig->cur = pi.node + 1;
        CheckedBody *b = check_body(c, pi.fn, pi.args, pi.targs);
        ig->cur = 0;
        if (c->incr && !errors_only)
            incr_note_instance(c, pi.fn, pi.args, pi.n);
        if (c->lane_errors != lanes || c->count_errors != counts) {
            /* A vector lane count outside 2 to 64, or a count that
             * overflows, reached through generic bodies: reported at the
             * uses outside them (inst_graph_report). */
            inst_mark(c, pi.node, c->lane_errors != lanes ? IB_LANES : IB_COUNT);
            c->diags.len = ndiags;
            c->error_count = errs;
            c->lane_errors = lanes;
            c->count_errors = counts;
            continue;
        }
        if (c->deep_types || c->complex_types || (ig->bits.items[pi.node] & IB_LIMITS)) {
            /* A type deeper than 64 or larger than 4,096 that the
             * instance needs: reported at the uses that lead to it
             * (8.4). */
            inst_mark(c, pi.node, (c->deep_types ? IB_DEEP : 0) | (c->complex_types ? IB_COMPLEX : 0));
            c->diags.len = ndiags;
            c->error_count = errs;
            continue;
        }
        if (errors_only) {
            c->diags.len = ndiags;
            c->error_count = errs;
            continue;
        }
        if (c->error_count != errs) {
            c->diags.len = ndiags;
            c->error_count = errs;
            /* Beyond the number of instances supported, the instances
             * after it are made without fields (8.4). */
            if (ig->many)
                continue;
            not_implemented(c, file_ast(c, pi.file), pi.at,
                            "an instantiation that does not check like its generic function");
            continue;
        }
        if (b)
            vec_push(&c->arena, &cs->result->instances, b);
    }
    inst_graph_report(c);
    if (c->lane_errors || c->count_errors) {
        /* An out-of-range lane count or an overflowing count no use was
         * found for. */
        c->lane_errors = c->count_errors = 0;
        tool_fail("not-implemented",
                  "not implemented yet: a vector lane count or a count out of range from an instantiation");
        c->unimplemented++;
    }
    return cs->result;
}

/* The node of instance fn[args], first used at node `at` of `file`,
 * added to check unless known (8.2). An instance beyond a limit is not
 * checked (8.4): its type arguments deeper than 32, or than 64, or
 * larger than 4,096, or beyond the number of instances this compiler
 * supports. */
static uint32_t inst_add(Compiler *c, DeclId fn, const TypeId *args, uint32_t n, uint32_t file, NodeId at)
{
    struct CheckState *cs = state(c);
    TypeId *key = arena_alloc(&c->arena, (n + 1) * sizeof *key);
    key[0] = type_constarg(c, TY_U32, fn);
    memcpy(key + 1, args, n * sizeof *args);
    TypeId kt = type_targs(c, key, n + 1);
    uint32_t found;
    if (u32map_get(&cs->inst_keys, kt, &found))
        return cs->inst.items[found].node;
    uint8_t bits = inst_limit_bits(c, args, n);
    if (!bits && cs->inst.len >= INST_MAX_COUNT)
        bits = IB_MANY;
    uint32_t idx = cs->inst.len, node = inst_fn_node(c, idx);
    u32map_put(&c->arena, &cs->inst_keys, kt, idx);
    vec_push(&c->arena, &cs->inst, ((PendingInstance){ fn, key + 1, n, type_targs(c, args, n), file, at, node,
                                                         bits != 0 }));
    if (bits)
        inst_mark(c, node, bits);
    return node;
}

/* A use of fn[args] at node `at` of `file`, outside every generic body
 * or naming no type parameter, or of a generic type (incr.h's seeds). */
void check_enqueue_use(Compiler *c, DeclId fn, const TypeId *args, uint32_t n, uint32_t file, NodeId at)
{
    if (decl_get(c, fn)->kind != DK_FN) {
        TypeId t = instantiate_type(c, fn, args);
        if (t != TY_ERROR)
            inst_root_type(c, file, at, t);
        return;
    }
    inst_root(c, file, at, inst_add(c, fn, args, n, file, at));
}

void enqueue_instance(Checker *k, NodeId at, DeclId fn, const TypeId *args, uint32_t n)
{
    Compiler *c = k->c;
    /* Before the check for a known instance: the build cache keeps every
     * use a unit makes, which a later run replays (incr.h). */
    if (c->cur_unit)
        incr_note_seed(c, fn, args, n, k->file, at);
    uint32_t node = inst_add(c, fn, args, n, k->file, at);
    /* In an instance, one it needs; elsewhere a use (8.4). */
    if (!k->subst)
        inst_root(c, k->file, at, node);
    else if (c->prog->igraph.cur)
        inst_edge(c, c->prog->igraph.cur - 1, node);
}

/* ---- Literals ---------------------------------------------------------------------------- */

bool parse_int_literal(const char *s, size_t len, bool byte, unsigned __int128 *out)
{
    if (byte) {
        /* b'x', b'\n', b'\xFF' (2.7) */
        if (len < 4 || s[0] != 'b' || s[1] != '\'' || s[len - 1] != '\'')
            return false;
        const char *p = s + 2;
        size_t n = len - 3;
        if (n == 1) {
            *out = (unsigned char)p[0];
            return true;
        }
        if (n == 2 && p[0] == '\\') {
            switch (p[1]) {
            case 'n': *out = '\n'; return true;
            case 'r': *out = '\r'; return true;
            case 't': *out = '\t'; return true;
            case '0': *out = 0; return true;
            case '\\': *out = '\\'; return true;
            case '\'': *out = '\''; return true;
            case '"': *out = '"'; return true;
            default: return false;
            }
        }
        if (n == 4 && p[0] == '\\' && p[1] == 'x') {
            unsigned v = 0;
            for (int i = 2; i < 4; i++) {
                char ch = p[i];
                int d = ch >= '0' && ch <= '9' ? ch - '0'
                      : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                      : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
                if (d < 0)
                    return false;
                v = v * 16 + (unsigned)d;
            }
            *out = v;
            return true;
        }
        return false;
    }
    unsigned base = 10;
    size_t i = 0;
    if (len > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
        base = s[1] == 'x' ? 16 : s[1] == 'o' ? 8 : 2;
        i = 2;
    }
    unsigned __int128 v = 0, max = ~(unsigned __int128)0;
    bool any = false;
    for (; i < len; i++) {
        char ch = s[i];
        if (ch == '_')
            continue;
        unsigned d = ch >= '0' && ch <= '9' ? (unsigned)(ch - '0')
                   : ch >= 'a' && ch <= 'f' ? (unsigned)(ch - 'a' + 10)
                   : ch >= 'A' && ch <= 'F' ? (unsigned)(ch - 'A' + 10) : 99;
        if (d >= base)
            return false;
        if (v > (max - d) / base)
            return false;
        v = v * base + d;
        any = true;
    }
    *out = v;
    return any;
}

bool int_literal_exact(Compiler *c, Sym spelling, bool byte, Exact *out)
{
    const char *s = sym_text(&c->names, spelling);
    size_t len = sym_len(&c->names, spelling);
    if (byte) {
        unsigned __int128 v;
        if (!parse_int_literal(s, len, true, &v))
            return false;
        *out = exact_from_u128(c, false, v);
        return true;
    }
    unsigned base = 10;
    if (len > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
        base = s[1] == 'x' ? 16 : s[1] == 'o' ? 8 : 2;
        s += 2;
        len -= 2;
    }
    Big b;
    if (!big_parse(c, s, len, base, &b))
        return false;
    *out = exact_int(b);
    return true;
}

/* Writes the UTF-8 encoding of scalar `v`. */
static void put_utf8(Compiler *c, void *vbuf, uint32_t v)
{
    Vec(char) *b = vbuf;
    if (v < 0x80) {
        vec_push(&c->arena, b, (char)v);
    } else if (v < 0x800) {
        vec_push(&c->arena, b, (char)(0xC0 | v >> 6));
        vec_push(&c->arena, b, (char)(0x80 | (v & 0x3F)));
    } else if (v < 0x10000) {
        vec_push(&c->arena, b, (char)(0xE0 | v >> 12));
        vec_push(&c->arena, b, (char)(0x80 | ((v >> 6) & 0x3F)));
        vec_push(&c->arena, b, (char)(0x80 | (v & 0x3F)));
    } else {
        vec_push(&c->arena, b, (char)(0xF0 | v >> 18));
        vec_push(&c->arena, b, (char)(0x80 | ((v >> 12) & 0x3F)));
        vec_push(&c->arena, b, (char)(0x80 | ((v >> 6) & 0x3F)));
        vec_push(&c->arena, b, (char)(0x80 | (v & 0x3F)));
    }
}

static int hex_digit(char ch)
{
    return ch >= '0' && ch <= '9' ? ch - '0'
         : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
         : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

uint32_t decode_char_literal(Compiler *c, Sym spelling)
{
    const unsigned char *s = (const unsigned char *)sym_text(&c->names, spelling);
    uint32_t len = sym_len(&c->names, spelling);
    if (len < 3)
        return 0;
    const unsigned char *p = s + 1;
    if (p[0] == '\\') {
        switch (p[1]) {
        case 'n': return '\n';
        case 'r': return '\r';
        case 't': return '\t';
        case '0': return 0;
        case 'x': return (uint32_t)(hex_digit((char)p[2]) * 16 + hex_digit((char)p[3]));
        case 'u': {
            uint32_t v = 0;
            for (uint32_t i = 3; i < len && p[i] != '}'; i++)
                v = v * 16 + (uint32_t)hex_digit((char)p[i]);
            return v;
        }
        default: return p[1];
        }
    }
    if (p[0] < 0x80)
        return p[0];
    if ((p[0] & 0xE0) == 0xC0)
        return (uint32_t)(p[0] & 0x1F) << 6 | (p[1] & 0x3F);
    if ((p[0] & 0xF0) == 0xE0)
        return (uint32_t)(p[0] & 0x0F) << 12 | (uint32_t)(p[1] & 0x3F) << 6 | (p[2] & 0x3F);
    return (uint32_t)(p[0] & 0x07) << 18 | (uint32_t)(p[1] & 0x3F) << 12
         | (uint32_t)(p[2] & 0x3F) << 6 | (p[3] & 0x3F);
}

Sym decode_string_literal(Compiler *c, Sym spelling)
{
    const char *s = sym_text(&c->names, spelling);
    size_t len = sym_len(&c->names, spelling);
    size_t i = 0;
    bool raw = false;
    while (i < len && (s[i] == 'c' || s[i] == 'b' || s[i] == 'r')) {
        raw |= s[i] == 'r';
        i++;
    }
    size_t hashes = 0;
    while (i < len && s[i] == '#') {
        hashes++;
        i++;
    }
    i++;                                    /* the opening quote */
    size_t end = len - hashes - 1;          /* the closing quote */
    Vec(char) b = { 0 };
    while (i < end) {
        char ch = s[i++];
        if (raw || ch != '\\') {
            vec_push(&c->arena, &b, ch);
            continue;
        }
        char e = s[i++];
        switch (e) {
        case 'n': vec_push(&c->arena, &b, '\n'); break;
        case 'r': vec_push(&c->arena, &b, '\r'); break;
        case 't': vec_push(&c->arena, &b, '\t'); break;
        case '0': vec_push(&c->arena, &b, '\0'); break;
        case 'x': {
            int v = hex_digit(s[i]) * 16 + hex_digit(s[i + 1]);
            i += 2;
            vec_push(&c->arena, &b, (char)v);
            break;
        }
        case 'u': {
            uint32_t v = 0;
            i++;                            /* '{' */
            while (i < end && s[i] != '}')
                v = v * 16 + (uint32_t)hex_digit(s[i++]);
            i++;                            /* '}' */
            put_utf8(c, &b, v);
            break;
        }
        default: vec_push(&c->arena, &b, e); break;     /* \\ \" \' */
        }
    }
    return intern(&c->names, b.items ? b.items : "", b.len);
}
