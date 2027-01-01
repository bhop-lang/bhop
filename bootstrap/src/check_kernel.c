/* Kernel code (spec 12.1, 12.2). See
 * bootstrap/DESIGN.md section 7.12.
 *
 * Once a body is checked (checker_finish), one walk over its syntax tree,
 * reading the checker's final types and resolutions, finds its kernel
 * code: the body of a `kernel fn`, and every
 * function literal passed to a closure parameter of a kernel function.
 * There it reports what the kernel subset forbids (non-kernel-type,
 * non-kernel-call, non-kernel-operation), and writes to read-only captures
 * of a kernel callback (kernel-closure-mutable-capture). The walk
 * visits each node once, and its tables are maps and sorted arrays, so it
 * is linear in the body up to a logarithm.
 *
 * Recursion and the depth of closure specializations are properties of
 * the whole program. The walk records the edges of the kernel call graph
 * in Program.kernel_edges (calls, functions passed as closures, and calls
 * that specialize a kernel function for the closures they pass), and
 * kernel_graph_check, after every body, finds the cycles (Tarjan's
 * components) and the longest chains of specializations (in topological
 * order). Both are linear in the edges. The build cache keeps each unit's
 * edges with its record (incr_unit.c). */
#include "check_internal.h"
#include "types.h"

#include <stdlib.h>
#include <string.h>

/* ---- Kernel-compatible types (3.1, 12.2) ------------------------------------------- */

/* The view structs being checked, innermost first: one met again is
 * compatible as far as this check goes (its other fields decide). */
typedef struct KcStack {
    TypeId t;
    const struct KcStack *up;
} KcStack;

static bool kc_rec(Compiler *c, TypeId t, const KcStack *depth)
{
    if (!t || t == TY_ERROR)
        return true;
    const Type *ty = type_get(c, t);
    switch (ty->kind) {
    case TY_STR: case TY_CSTR: case TY_ANYERROR: case TY_FORMATTER: case TY_DYN: case TY_SHARED:
    case TY_BUF:
        return false;
    case TY_UNTYPED_INT: case TY_UNTYPED_FLOAT: case TY_VOID: case TY_NEVER:
        return true;
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_ARRAY:
        return kc_rec(c, ty->a, depth);
    case TY_ERRUNION:
        return kc_rec(c, ty->a, depth) && kc_rec(c, (TypeId)ty->n, depth);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (!kc_rec(c, type_list(c, t)[i], depth))
                return false;
        return true;
    case TY_FN: {
        /* A borrowed closure over kernel-compatible types; not a block
         * (12.2). */
        if (ty->flags & TYF_BLOCK)
            return false;
        uint32_t n = type_fn_param_count(c, t);
        for (uint32_t i = 0; i < n; i++)
            if (!kc_rec(c, type_fn_param(c, t, i), depth))
                return false;
        return kc_rec(c, type_fn_ret(c, t), depth);
    }
    default:
        return type_class(c, t) == TC_PLAIN;
    }
}

static bool kernel_type(Compiler *c, TypeId t)
{
    uint32_t v;
    if (!t || t == TY_ERROR)
        return true;
    if (u32map_get(&c->prog->kernel_types, t, &v))
        return v - 1;
    bool ok = kc_rec(c, t, NULL);
    u32map_put(&c->arena, &c->prog->kernel_types, t, 1u + ok);
    return ok;
}

/* Whether d is explicitly declared kernel (12.1). */
bool decl_is_kernel(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    if (dp->kind != DK_FN)
        return false;
    const Ast *ast = file_ast(c, dp->file);
    return ast && (ast_node(ast, dp->node)->flags & NF_KERNEL) != 0;
}

/* ---- The walk ------------------------------------------------------------------------ */

/* A function literal being walked; sum indexes KW.sums. */
typedef struct LitCtx {
    NodeId lit;
    uint32_t first_local;
    uint32_t sum;
} LitCtx;

/* Captured writes of a literal, forbidden when it is passed to a kernel
 * function. Reads and storage-part identities need no summary. */
typedef struct LitSum {
    Vec(NodeId) writes;
} LitSum;

/* A non-kernel-call or non-kernel-type report of the statement being
 * walked, kept until the statement ends: a non-kernel-operation in the
 * same statement takes precedence (12.2, diagnostics.md). */
typedef struct PendingErr {
    NodeId at;
    const char *slug, *msg;
} PendingErr;

enum { KW_MAX_DEPTH = 200000 };

typedef struct KW {
    Checker *k;
    Compiler *c;
    const Ast *ast;
    CheckedBody *b;
    FileTables *t;
    DeclId fn;
    bool fn_kernel;
    bool kernel;                    /* in kernel code */
    uint32_t kfloor;                /* locals below are the enclosing code's, read
                                       as slices when they are containers */
    NodeId stmt;
    bool stmt_reported;
    bool stmt_op;                   /* non-kernel-operation reported in this statement */
    Vec(PendingErr) pending;        /* this statement's other reports, outermost first */
    U32Map lit_stmt;                /* `let` bound FN_LIT -> its BINDING statement */
    U32Map lit_kernel;              /* FN_LIT -> 1: walked as kernel code */
    uint8_t *bad;                   /* by local: a parameter reported at the function */
    Vec(LitCtx) lits;
    U32Map let_init;                /* local + 1 -> its FN_LIT or function name */
    U32Map dep;                     /* FN_LIT -> 1: it depends on fn's specialization
                                       (note_local) */
    Vec(LitSum) sums;
    U32Map lit_sum;                 /* FN_LIT -> index in sums + 1 */
    U32Map reported;                /* node -> 1: kernel-closure-mutable-capture there */
    uint32_t pend_base;             /* the statement's first entry in pending */
    uint32_t depth;
    Vec(NodeId) spine;              /* binary chains being walked (kw_expr) */
} KW;

static void kw_expr(KW *w, NodeId e);
static void kw_stmt(KW *w, NodeId s);
static void child_cb(void *ctx, NodeId ch);
static void kw_block(KW *w, NodeId b);

static const Node *nd(KW *w, NodeId n) { return ast_node(w->ast, n); }

static TypeId ty_of(KW *w, NodeId n)
{
    return w->t->type[n];
}

static void kernel_err(KW *w, NodeId at, const char *slug, const char *msg)
{
    kerr(w->k, at, slug, "%s", msg);
}

/* non-kernel-call and non-kernel-type: kept until the statement ends,
 * and dropped when it is reported as non-kernel-operation. */
static void subset_err(KW *w, NodeId at, const char *slug, const char *msg)
{
    if (!w->stmt) {
        kernel_err(w, at, slug, msg);
        return;
    }
    if (w->stmt_op)
        return;
    vec_push(&w->c->arena, &w->pending, ((PendingErr){ at, slug, msg }));
}

/* non-kernel-type, once per statement (12.2). */
static void bad_type(KW *w)
{
    if (w->stmt_reported || !w->stmt)
        return;
    w->stmt_reported = true;
    subset_err(w, w->stmt, "non-kernel-type",
               "kernel code uses only kernel-compatible types: no `str`, `shared`, `dyn`, owned "
               "collections or allocation");
}

static void check_node_type(KW *w, NodeId n)
{
    if (!w->kernel)
        return;
    TypeId t = ty_of(w, n), co = w->t->coerce[n];
    if (!kernel_type(w->c, t) || (co && !kernel_type(w->c, co)))
        bad_type(w);
}

static bool is_local_res(KW *w, NodeId n, uint32_t *l)
{
    Res r = w->t->res[n];
    if (r.kind != RES_LOCAL || r.id >= w->b->locals.len)
        return false;
    *l = r.id;
    return true;
}

/* A container of the enclosing code, read as a slice (11.6, 12.2). */
static bool enclosing_container(KW *w, uint32_t l)
{
    if (l >= w->kfloor)
        return false;
    TypeId t = w->b->locals.items[l].type;
    return std_seq_elem(w->c, t, NULL) != 0 && kernel_type(w->c, std_seq_elem(w->c, t, NULL));
}

/* An owned collection or array of kernel-compatible elements, which
 * kernel code reads as a slice when it is of the enclosing code. */
static bool container_type(KW *w, TypeId t)
{
    TypeId el = std_seq_elem(w->c, t, NULL);
    return el && kernel_type(w->c, el);
}

/* The field path (12.2) that a place with steps chain[0..n) (outermost
 * first) from local l starts with: fields of structs and elements of
 * tuples held directly, never through a reference, a `shared`, an optional
 * or an index. Returns the index in chain of its outermost step (n for
 * the local alone). */
static uint32_t chain_path(KW *w, const NodeId *chain, uint32_t n)
{
    Compiler *c = w->c;
    uint32_t pe = n;
    for (uint32_t i = n; i-- > 0;) {
        NodeId x = chain[i];
        const Node *xn = nd(w, x);
        if (xn->kind == N_PAREN) {
            /* `*s` of a handle, which the checker makes a paren over a
             * dereferenced operand, ends the path. */
            if ((w->t->flags[xn->a] & NFL_DEREF) && w->t->coerce[xn->a])
                break;
            pe = i;
            continue;
        }
        Res r = w->t->res[x];
        TypeId bt = ty_of(w, xn->a);
        bool direct = bt && !(w->t->flags[xn->a] & NFL_DEREF) && !w->t->coerce[xn->a];
        if (direct && xn->kind == N_MEMBER && r.kind == RES_FIELD
            && (type_kind(c, bt) == TY_STRUCT || type_kind(c, bt) == TY_PAYLOAD)) {
            /* Direct struct field: keep extending the typed path. */
        } else if (direct && xn->kind == N_TUPLE_INDEX && r.kind == RES_TUPLE_FIELD
                   && type_kind(c, bt) == TY_TUPLE) {
            /* Direct tuple field: keep extending the typed path. */
        } else {
            break;
        }
        pe = i;
    }
    return pe;
}

/* Whether e is, as a whole, a field path of the enclosing code whose
 * value is a container read as a slice (11.6, 12.2), such as `xs` or
 * `self.xs`. */
static bool enclosing_path_container(KW *w, NodeId e)
{
    Vec(NodeId) chain = { 0 };
    NodeId cur = e;
    for (;;) {
        const Node *cn = nd(w, cur);
        if (cn->kind != N_PAREN && cn->kind != N_TUPLE_INDEX
            && !(cn->kind == N_MEMBER && w->t->res[cur].kind == RES_FIELD))
            break;
        vec_push(&w->c->arena, &chain, cur);
        cur = cn->a;
    }
    uint32_t l;
    if ((nd(w, cur)->kind != N_NAME && nd(w, cur)->kind != N_SELF_VALUE) || !is_local_res(w, cur, &l))
        return false;
    if (!chain.len)
        return enclosing_container(w, l);
    return chain_path(w, chain.items, chain.len) == 0 && l < w->kfloor
        && container_type(w, ty_of(w, e));
}

static void check_local_type(KW *w, uint32_t l)
{
    if (w->kernel && !kernel_type(w->c, w->b->locals.items[l].type))
        bad_type(w);
}

/* A closure parameter of the kernel function being walked. */
static bool closure_param(KW *w, uint32_t l)
{
    const LocalInfo *li = &w->b->locals.items[l];
    return w->fn_kernel && li->is_param && type_kind(w->c, li->type) == TY_FN && !type_is_block(w->c, li->type);
}

static void edge(KW *w, DeclId to, NodeId at, uint8_t flags)
{
    Compiler *c = w->c;
    vec_push(&c->arena, &c->prog->kernel_edges,
             ((KernelEdge){ .from = w->fn, .to = to, .file = w->k->file, .at = at, .flags = flags }));
}

/* Local l is named in the literals being walked. Those it is outside of
 * depend on the specialization of the function (12.2) when it is a
 * closure parameter of it or a `let` local bound to a function literal:
 * they are then a different closure in each specialization. */
static void note_local(KW *w, uint32_t l)
{
    uint32_t init;
    if (!w->lits.len)
        return;
    if (!closure_param(w, l)
        && !(u32map_get(&w->let_init, l + 1, &init) && nd(w, init)->kind == N_FN_LIT))
        return;
    for (uint32_t i = 0; i < w->lits.len; i++)
        if (l < w->lits.items[i].first_local)
            u32map_put(&w->c->arena, &w->dep, w->lits.items[i].lit, 1);
}

/* The position of closure parameter l among the closure parameters of
 * the function being walked. */
static uint32_t closure_param_index(KW *w, uint32_t l)
{
    Compiler *c = w->c;
    TypeId ft = decl_get(c, w->fn)->type;
    uint32_t pi = w->b->locals.items[l].param_index, j = 0;
    if (type_kind(c, ft) != TY_FN)
        return UINT32_MAX;
    for (uint32_t i = 0; i < pi && i < type_fn_param_count(c, ft); i++)
        j += type_kind(c, type_fn_param(c, ft, i)) == TY_FN;
    return j;
}

/* The closure argument of the function literal lit of the function
 * being walked. */
static KernelCArg lit_carg(KW *w, NodeId lit)
{
    uint32_t num = fn_lit_number(w->c, w->fn, lit), f;
    if (num == UINT32_MAX)
        return (KernelCArg){ KA_UNK, 0, 0 };
    return (KernelCArg){ KA_LIT, (uint8_t)u32map_get(&w->dep, lit, &f), num };
}

enum { PL_READ, PL_WRITE, PL_LEN };

/* A place `e`, read, written or lent mutably (PL_WRITE, at node `at`), or
 * only its length read (PL_LEN). Walks index expressions, checks the
 * typed field path and records writes to captured locals. */
static void kw_place(KW *w, NodeId e, uint8_t mode, NodeId at)
{
    Compiler *c = w->c;
    /* The steps from e to the root, however many (no cap: a place of
     * any depth is checked). */
    NodeId small[64], *chain = small;
    uint32_t n = 0, cap = 64;
    NodeId cur = e;
    for (;;) {
        const Node *cn = nd(w, cur);
        bool step = (cn->kind == N_PAREN) || (cn->kind == N_MEMBER && w->t->res[cur].kind == RES_FIELD)
                    || (cn->kind == N_MEMBER && w->t->res[cur].kind == RES_SWIZZLE) || cn->kind == N_TUPLE_INDEX
                    || cn->kind == N_INDEX || cn->kind == N_UNWRAP || (cn->kind == N_UNARY && cn->op == UOP_DEREF);
        if (!step)
            break;
        if (n == cap) {
            NodeId *bigger = arena_alloc(&c->arena, (size_t)cap * 2 * sizeof *bigger);
            memcpy(bigger, chain, (size_t)n * sizeof *chain);
            chain = bigger;
            cap *= 2;
        }
        chain[n++] = cur;
        cur = cn->a;
    }
    NodeId root = cur;
    uint32_t l;
    bool local = (nd(w, root)->kind == N_NAME || nd(w, root)->kind == N_SELF_VALUE) && is_local_res(w, root, &l);
    /* The field path the place starts with (12.2): kernel code uses it,
     * not the shorter paths it extends, and its steps are checked as
     * one value below. */
    uint32_t pe = n;
    if (local)
        pe = chain_path(w, chain, n);
    /* The index expressions are read wherever they are. */
    for (uint32_t i = 0; i < n; i++) {
        if (i < pe)
            check_node_type(w, chain[i]);
        if (nd(w, chain[i])->kind == N_INDEX) {
            const Node *in = nd(w, chain[i]);
            for (uint32_t j = 0; j < ast_list_len(w->ast, in->b); j++)
                kw_expr(w, ast_list(w->ast, in->b)[j]);
        }
    }
    if (!local) {
        if (!n) {
            /* Not a place (a method or variant member, ...): its parts,
             * which kw_expr would hand back here. */
            check_node_type(w, root);
            ast_children(w->ast, root, child_cb, w);
        } else {
            kw_expr(w, root);
        }
        return;
    }
    /* The root, a local, and the field path from it: a container of
     * the enclosing code is read as a slice (11.6, 12.2). */
    if (!w->bad || !w->bad[l]) {
        if (pe == n) {
            if (!enclosing_container(w, l))
                check_local_type(w, l);
        } else if (w->kernel) {
            TypeId pt = ty_of(w, chain[pe]);
            if (!(l < w->kfloor && container_type(w, pt)) && !kernel_type(w->c, pt))
                bad_type(w);
        }
    }
    note_local(w, l);
    if (mode == PL_WRITE)
        for (uint32_t i = 0; i < w->lits.len; i++)
            if (l < w->lits.items[i].first_local) {
                LitSum *ls = &w->sums.items[w->lits.items[i].sum];
                vec_push(&c->arena, &ls->writes, at);
            }
}

/* Reports the writes of a literal passed to a kernel function's closure
 * parameter to what it captures (12.2). */
static void report_capture_writes(KW *w, NodeId lit)
{
    uint32_t si;
    if (!u32map_get(&w->lit_sum, lit, &si))
        return;
    const LitSum *sum = &w->sums.items[si - 1];
    for (uint32_t i = 0; i < sum->writes.len; i++) {
        NodeId at = sum->writes.items[i];
        uint32_t seen;
        if (u32map_get(&w->reported, at, &seen))
            continue;
        u32map_put(&w->c->arena, &w->reported, at, 1);
        kernel_err(w, at, "kernel-closure-mutable-capture",
                   "a closure passed to a kernel function cannot modify its read-only captures");
    }
}

static void kw_fn_lit(KW *w, NodeId e, bool kernel, bool passed)
{
    Res r = w->t->res[e];
    if (r.kind != RES_CLOSURE || r.id >= w->b->closures.len) {
        return;
    }
    const ClosureInfo *ci = &w->b->closures.items[r.id];
    bool saved_kernel = w->kernel;
    uint32_t saved_floor = w->kfloor;
    if (kernel && !w->kernel)
        w->kfloor = ci->first_local;
    w->kernel |= kernel;
    if (w->kernel)
        u32map_put(&w->c->arena, &w->lit_kernel, e, 1);
    uint32_t si;
    if (u32map_get(&w->lit_sum, e, &si)) {
        w->sums.items[si - 1].writes.len = 0;
    } else {
        vec_push(&w->c->arena, &w->sums, ((LitSum){ 0 }));
        si = w->sums.len;
        u32map_put(&w->c->arena, &w->lit_sum, e, si);
    }
    vec_push(&w->c->arena, &w->lits, ((LitCtx){ e, ci->first_local, si - 1 }));
    const Node *n = nd(w, e);
    for (uint32_t i = 0; i < ci->nparams; i++)
        check_local_type(w, ci->first_local + i);
    if (n->flags & NF_ARROW)
        kw_expr(w, n->c);
    else
        kw_block(w, n->c);
    w->lits.len--;
    w->kernel = saved_kernel;
    w->kfloor = saved_floor;
    (void)passed;
}

/* A function used as a value in kernel code: a pass, a call of it from
 * this function for recursion (12.2). */
static void fn_value_use(KW *w, NodeId e, DeclId d)
{
    if (w->kernel && decl_is_kernel(w->c, d))
        edge(w, d, e, KE_PASS);
}

/* An argument for a closure parameter of a kernel function (12.2), and
 * the closure it passes. */
static KernelCArg kw_closure_arg(KW *w, NodeId a)
{
    Compiler *c = w->c;
    NodeId e = a;
    while (nd(w, e)->kind == N_PAREN)
        e = nd(w, e)->a;
    const Node *n = nd(w, e);
    Res r = w->t->res[e];
    if (n->kind == N_FN_LIT) {
        kw_fn_lit(w, e, true, true);
        report_capture_writes(w, e);
        return lit_carg(w, e);
    }
    if ((n->kind == N_NAME || n->kind == N_MEMBER) && r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN) {
        if (!decl_is_kernel(c, r.id)) {
            subset_err(w, e, "non-kernel-call",
                       "a closure passed to a kernel function is a kernel function, a function literal or a "
                       "closure parameter of the kernel function passing it");
            return (KernelCArg){ KA_UNK, 0, 0 };
        }
        edge(w, r.id, e, KE_PASS);
        return (KernelCArg){ KA_FN, 0, r.id };
    }
    uint32_t l;
    if (n->kind == N_NAME && is_local_res(w, e, &l)) {
        note_local(w, l);
        if (closure_param(w, l)) {
            uint32_t j = closure_param_index(w, l);
            return (KernelCArg){ j == UINT32_MAX ? KA_UNK : KA_PAR, 1, j };
        }
        uint32_t init;
        if (u32map_get(&w->let_init, l + 1, &init)) {
            if (nd(w, init)->kind == N_FN_LIT) {
                uint32_t seen, bs;
                /* A literal bound in code that is not kernel code is
                 * checked as kernel code at its first pass (12.2), its
                 * reports placed on its own statement. */
                if (!u32map_get(&w->lit_kernel, init, &seen)) {
                    NodeId saved_stmt = w->stmt;
                    bool saved_rep = w->stmt_reported;
                    if (u32map_get(&w->lit_stmt, init, &bs)) {
                        w->stmt = bs;
                        w->stmt_reported = false;
                    }
                    kw_fn_lit(w, init, true, true);
                    w->stmt = saved_stmt;
                    w->stmt_reported = saved_rep;
                }
                report_capture_writes(w, init);

                return lit_carg(w, init);
            }
            Res ir = w->t->res[init];
            edge(w, ir.id, e, KE_PASS);
            return (KernelCArg){ KA_FN, 0, ir.id };
        }
    }
    /* Any other closure (a `var` local, which may hold another closure
     * by now, a field, a call's result): its body is not known here. */
    kernel_err(w, e, "kernel-closure-unknown", w->kernel
               ? "in kernel code, a closure passed to a kernel function is a function literal, the name of "
                 "a kernel function, a closure parameter of this kernel function, or a `let` local bound to "
                 "a literal or a kernel function's name, so that its body is known as kernel code"
               : "from code that is not kernel code, a closure passed to a kernel function is a function "
                 "literal, the name of a kernel function, or a `let` local bound to one of these, so that "
                 "its body is checked as kernel code");
    return (KernelCArg){ KA_UNK, 0, 0 };
}

/* non-kernel-operation, at each forbidden form or access (`unsafe { v }`
 * of a module-level `var` is two); the statement's non-kernel-call and
 * non-kernel-type reports are dropped (12.2). */
static void operation(KW *w, NodeId at)
{
    if (!w->kernel)
        return;
    if (w->stmt) {
        w->stmt_op = true;
        w->pending.len = w->pend_base;
    }
    kernel_err(w, at, "non-kernel-operation",
               "kernel code does not use `unsafe`, `defer`, `scope`, `spawn`, `select`, blocking "
               "operations or module-level variables");
}

/* A blocking operation of the standard library (11.1): `Task.join`, and a
 * function whose error type conforms to `Cancel` (11.3: every error type
 * of a blocking operation can represent cancellation), such as
 * `time.sleep` and task runtime operations. */
static bool blocking_fn(KW *w, DeclId d)
{
    Compiler *c = w->c;
    const Decl *dp = decl_get(c, d);
    if (!file_in_std(c, dp->file))
        return false;
    if (dp->owner && dp->owner == c->prog->task_decl && !strcmp(sym_text(&c->names, dp->name), "join"))
        return true;
    TypeId rt = dp->base;
    if (!rt || type_kind(c, rt) != TY_ERRUNION)
        return false;
    TypeId et = type_err(c, rt);
    return et != TY_ERROR && satisfies(c, vis_file(w->k), et, type_iface(c, 0, PI_CANCEL, NULL, 0));
}

static void kw_call(KW *w, NodeId e)
{
    Compiler *c = w->c;
    const Node *n = nd(w, e);
    NodeId callee = n->a;
    Res r = w->t->res[callee];
    NodeId mem = callee;
    if (nd(w, mem)->kind == N_INDEX && (r.kind == RES_METHOD || r.kind == RES_DECL))
        mem = nd(w, mem)->a;    /* explicit type arguments: `f[T](...)`, `x.m[T](...)` */
    bool has_recv = (r.kind == RES_METHOD || r.kind == RES_BUILTIN_METHOD || r.kind == RES_DYN_METHOD)
                    && nd(w, mem)->kind == N_MEMBER && w->t->res[nd(w, mem)->a].kind != RES_TYPE;
    NodeId recv = has_recv ? nd(w, mem)->a : 0;
    DeclId d = (r.kind == RES_METHOD || (r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN)) ? r.id : 0;
    bool kern = d && decl_is_kernel(c, d);
    uint32_t na = ast_list_len(w->ast, n->b);
    const uint32_t *args = ast_list(w->ast, n->b);
    check_node_type(w, e);

    /* The receiver: written by `mut self`, its length read by `len`. */
    bool len_only = false;
    if (has_recv) {
        uint8_t mode = PL_READ;
        if (r.kind == RES_BUILTIN_METHOD && r.id == BM_LEN)
            mode = PL_LEN;
        else if (d && type_kind(c, decl_get(c, d)->type) == TY_FN
                 && type_fn_param_count(c, decl_get(c, d)->type) > 0
                 && type_fn_param_mode(c, decl_get(c, d)->type, 0) == PM_MUT)
            mode = PL_WRITE;
        if (d && mode == PL_READ && !kern) {
            /* `len` of a container of the enclosing code, read as a slice. */
            const char *name = sym_text(&c->names, decl_get(c, d)->name);
            if (strcmp(name, "len") == 0 && enclosing_path_container(w, recv)) {
                len_only = true;
                mode = PL_LEN;
            }
        }
        if (w->kernel && type_kind(c, type_underlying(c, ty_of(w, recv))) == TY_PARAM && r.kind != RES_BUILTIN_METHOD)
            not_implemented(c, w->ast, e, "a method of a type parameter in kernel code");
        kw_place(w, recv, mode, e);
    }

    /* The callee. */
    if (r.kind == RES_LOCAL && r.id < w->b->locals.len)
        note_local(w, r.id);
    if (w->kernel) {
        bool ok = true;
        if (d) {
            ok = kern || len_only || !kernel_type(c, ty_of(w, e));
        } else if (r.kind == RES_LOCAL) {
            uint32_t l = r.id, init;
            ok = closure_param(w, l) || u32map_get(&w->let_init, l + 1, &init);
            if (!ok) {
                /* A parameter of a function literal in kernel code. */
                for (uint32_t i = 0; i < w->lits.len; i++) {
                    const LitCtx *lc = &w->lits.items[i];
                    const ClosureInfo *ci = &w->b->closures.items[w->t->res[lc->lit].id];
                    ok |= l >= ci->first_local && l < ci->first_local + ci->nparams;
                }
            }

        } else if (r.kind == RES_BUILTIN || r.kind == RES_BUILTIN_METHOD || r.kind == RES_TYPE
                   || r.kind == RES_DYN_METHOD) {
            ok = true;      /* types decide: `share` and `dyn` are not kernel types */
        } else {
            ok = false;
        }
        /* A block parameter of the kernel function itself, and a
         * `shared fn` value, which is not of a kernel-compatible type. */
        bool own_block = r.kind == RES_LOCAL && w->fn_kernel && w->b->locals.items[r.id].is_param
                         && type_is_block(c, w->b->locals.items[r.id].type);
        bool shared_fn = r.kind == RES_LOCAL
                         && type_kind(c, type_underlying(c, w->b->locals.items[r.id].type)) == TY_SHARED;
        if (shared_fn)
            bad_type(w);
        else if (!ok && d && blocking_fn(w, d))
            operation(w, e);
        else if (!ok && w->stmt && !own_block && type_is_block(w->c, w->t->type[callee]))
            kernel_err(w, e, "parameter-only-type",
                       "a block of the enclosing function cannot be called in kernel code, which may run on "
                       "other threads (5.15)");
        else if (!ok)
            subset_err(w, e, "non-kernel-call", "kernel code calls only kernel functions");
        if (kern)
            edge(w, d, e, KE_CALL);
    }
    if (r.kind == RES_NONE && nd(w, callee)->kind != N_NAME && nd(w, callee)->kind != N_MEMBER)
        kw_expr(w, callee);

    /* The arguments: a string literal is the format of `kprint` or the
     * message of `panic`. */
    bool fmt_arg = r.kind == RES_BUILTIN && (r.id == BI_KPRINT || r.id == BI_PANIC);
    TypeId ft = d ? decl_get(c, d)->type : 0;
    if (ft && type_kind(c, ft) != TY_FN)
        ft = 0;     /* an error type, already reported */
    uint32_t off = (d && has_recv) ? 1 : 0;
    uint32_t np = ft ? type_fn_param_count(c, ft) : 0;
    bool spec = false;
    /* What it passes to the closure parameters, in order: nested calls
     * record theirs meanwhile. */
    KernelCArg small[8], *cargs = small;
    uint32_t ncargs = 0;
    if (kern && na > 8)
        cargs = arena_alloc(&c->arena, na * sizeof *cargs);
    for (uint32_t i = 0; i < na; i++) {
        NodeId a = args[i];
        const Node *an = nd(w, a);
        if (fmt_arg && i == 0 && (an->kind == N_STRING_LIT || (ty_of(w, a) == TY_STR && (w->t->flags[a] & NFL_CONST))))
            continue;
        TypeId pt = (ft && i + off < np) ? type_fn_param(c, ft, i + off) : 0;
        if (kern && pt && type_kind(c, pt) == TY_FN) {
            spec = true;
            cargs[ncargs++] = kw_closure_arg(w, a);
            continue;
        }
        if (an->kind == N_MUT_ARG) {
            check_node_type(w, a);
            kw_place(w, an->a, PL_WRITE, a);
            continue;
        }
        kw_expr(w, a);
    }
    if (spec) {
        Program *p = c->prog;
        edge(w, d, e, KE_SPEC);
        KernelEdge *ke = &p->kernel_edges.items[p->kernel_edges.len - 1];
        ke->args = p->kernel_cargs.len;
        ke->nargs = ncargs;
        for (uint32_t i = 0; i < ncargs; i++)
            vec_push(&c->arena, &p->kernel_cargs, cargs[i]);
    }
}

static void bind_locals(KW *w, NodeId p, int depth)
{
    if (!p || depth > 200)
        return;
    const Node *n = nd(w, p);
    uint32_t l;
    switch (n->kind) {
    case N_BIND_NAME: case N_FOR_VAR:
        if (is_local_res(w, p, &l))
            check_local_type(w, l);
        return;
    case N_PAT_PATH: case N_PAT_DOT: {
        Res r = w->t->res[p];
        if (r.aux && r.aux - 1 < w->b->locals.len)
            check_local_type(w, r.aux - 1);
        return;
    }
    default:
        break;
    }
    if (n->kind == N_BIND_TUPLE || n->kind == N_FOR_TUPLE || n->kind == N_PAT_TUPLE)
        for (uint32_t i = 0; i < ast_list_len(w->ast, n->a); i++)
            bind_locals(w, ast_list(w->ast, n->a)[i], depth + 1);
}

static void child_cb(void *ctx, NodeId ch)
{
    kw_expr((KW *)ctx, ch);
}


static void kw_expr(KW *w, NodeId e)
{
    if (!e)
        return;
    Compiler *c = w->c;
    if (++w->depth > KW_MAX_DEPTH || stack_deep()) {
        /* The checker reports nesting-too-deep well before this; never
         * accept what was not walked. */
        kernel_err(w, e, "nesting-too-deep", "the expression is nested too deeply");
        w->depth--;
        return;
    }
    const Node *n = nd(w, e);
    Res r = w->t->res[e];
    if (r.kind == RES_TYPE || r.kind == RES_MODULE || (n->kind >= N_TYPE_OPTIONAL && n->kind <= N_SELF_TYPE)) {
        w->depth--;
        return;
    }
    switch (n->kind) {
    case N_NAME: case N_SELF_VALUE: {
        uint32_t l;
        if (is_local_res(w, e, &l)) {
            kw_place(w, e, PL_READ, e);
        } else if (r.kind == RES_DECL) {
            const Decl *dp = decl_get(c, r.id);
            if (dp->kind == DK_VAR || dp->kind == DK_TASK_LOCAL || dp->kind == DK_ONCE_LET)
                operation(w, e);
            else if (dp->kind == DK_FN)
                fn_value_use(w, e, r.id);
            check_node_type(w, e);
        } else {
            check_node_type(w, e);
        }
        break;
    }
    case N_MEMBER:
        if (r.kind == RES_DECL) {
            const Decl *dp = decl_get(c, r.id);
            if (dp->kind == DK_VAR || dp->kind == DK_TASK_LOCAL || dp->kind == DK_ONCE_LET)
                operation(w, e);
            else if (dp->kind == DK_FN)
                fn_value_use(w, e, r.id);
            check_node_type(w, e);
            break;
        }
        kw_place(w, e, PL_READ, e);
        break;
    case N_INDEX: case N_TUPLE_INDEX: case N_PAREN: case N_UNWRAP:
        kw_place(w, e, PL_READ, e);
        break;
    case N_UNARY:
        if (n->op == UOP_DEREF) {
            kw_place(w, e, PL_READ, e);
        } else {
            check_node_type(w, e);
            kw_expr(w, n->a);
        }
        break;
    case N_MUT_ARG:
        check_node_type(w, e);
        kw_place(w, n->a, PL_WRITE, e);
        break;
    case N_CALL:
        kw_call(w, e);
        break;
    case N_FN_LIT:
        check_node_type(w, e);
        kw_fn_lit(w, e, false, false);
        break;
    case N_CAST:
        check_node_type(w, e);
        kw_expr(w, n->a);
        break;
    case N_COMPOSITE:
        check_node_type(w, e);
        for (uint32_t i = 0; i < ast_list_len(w->ast, n->b); i++)
            kw_expr(w, ast_list(w->ast, n->b)[i]);
        break;
    case N_ARRAY_LIT:
        check_node_type(w, e);
        for (uint32_t i = 0; i < ast_list_len(w->ast, n->c); i++)
            kw_expr(w, ast_list(w->ast, n->c)[i]);
        break;
    case N_STRING_LIT:
        check_node_type(w, e);
        break;
    case N_UNSAFE_EXPR:
        operation(w, e);
        check_node_type(w, e);
        kw_block(w, n->a);
        break;
    case N_SPAWN:
        operation(w, e);
        check_node_type(w, e);
        ast_children(w->ast, e, child_cb, w);
        break;
    case N_BLOCK:
        kw_block(w, e);
        break;
    case N_MATCH_EXPR: case N_MATCH_STMT:
        check_node_type(w, e);
        kw_expr(w, n->a);
        for (uint32_t i = 0; i < ast_list_len(w->ast, n->b); i++) {
            NodeId arm = ast_list(w->ast, n->b)[i];
            const Node *an = nd(w, arm);
            for (uint32_t j = 0; j < ast_list_len(w->ast, an->a); j++)
                bind_locals(w, ast_list(w->ast, an->a)[j], 0);
            kw_expr(w, an->b);
            if (n->kind == N_MATCH_STMT)
                kw_stmt(w, an->c);
            else
                kw_expr(w, an->c);
        }
        break;
    case N_CATCH:
        check_node_type(w, e);
        kw_expr(w, n->a);
        bind_locals(w, n->b, 0);
        kw_expr(w, n->c);
        break;
    case N_TRY: case N_FAIL:
        check_node_type(w, e);
        kw_expr(w, n->a);
        break;
    case N_RETURN: case N_BREAK: case N_CONTINUE:
        kw_expr(w, n->a);
        break;
    case N_PAT_PATH: case N_PAT_DOT: case N_PAT_TUPLE: case N_PAT_LIT: case N_PAT_RANGE: case N_PAT_NULL:
    case N_BIND_NAME: case N_BIND_TUPLE:
        bind_locals(w, e, 0);
        break;
    case N_BINARY: {
        /* A chain is not nesting (diagnostics.md, nesting-too-deep): its
         * left spine is walked iteratively, in the order the recursion
         * would take (each node, then its left side, then its right). */
        uint32_t base = w->spine.len;
        NodeId x = e;
        while (nd(w, x)->kind == N_BINARY && w->t->res[x].kind != RES_TYPE) {
            check_node_type(w, x);
            vec_push(&c->arena, &w->spine, x);
            x = nd(w, x)->a;
        }
        kw_expr(w, x);
        while (w->spine.len > base) {
            NodeId b = w->spine.items[--w->spine.len];
            kw_expr(w, nd(w, b)->b);
        }
        break;
    }
    default:
        check_node_type(w, e);
        ast_children(w->ast, e, child_cb, w);
        break;
    }
    w->depth--;
}

static void kw_stmt(KW *w, NodeId s)
{
    if (!s)
        return;
    Compiler *c = w->c;
    NodeId saved_stmt = w->stmt;
    bool saved_rep = w->stmt_reported, saved_op = w->stmt_op;
    uint32_t saved_base = w->pend_base;
    w->stmt = s;
    w->stmt_reported = false;
    w->stmt_op = false;
    w->pend_base = w->pending.len;
    const Node *n = nd(w, s);
    switch (n->kind) {
    case N_BINDING: {
        bind_locals(w, n->a, 0);
        NodeId init = n->c;
        while (init && nd(w, init)->kind == N_PAREN)
            init = nd(w, init)->a;
        uint32_t l;
        /* Only a `let` is known: a `var` may be reassigned (12.2). */
        if (init && n->op == BK_LET && nd(w, n->a)->kind == N_BIND_NAME && is_local_res(w, n->a, &l)
            && type_kind(c, w->b->locals.items[l].type) == TY_FN) {
            Res ir = w->t->res[init];
            if (nd(w, init)->kind == N_FN_LIT
                || ((nd(w, init)->kind == N_NAME || nd(w, init)->kind == N_MEMBER) && ir.kind == RES_DECL
                    && decl_is_kernel(c, ir.id))) {
                u32map_put(&c->arena, &w->let_init, l + 1, init);
                if (nd(w, init)->kind == N_FN_LIT)
                    u32map_put(&c->arena, &w->lit_stmt, init, s);
            }
        }
        kw_expr(w, n->c);
        break;
    }
    case N_ASSIGN:
        kw_place(w, n->a, PL_WRITE, s);
        kw_expr(w, n->b);
        break;
    case N_EXPR_STMT:
        kw_expr(w, n->a);
        break;
    case N_BLOCK:
        kw_block(w, s);
        break;
    case N_UNSAFE_STMT:
        operation(w, s);
        kw_block(w, n->a);
        break;
    case N_IF_STMT:
        for (uint32_t i = 0; i < ast_list_len(w->ast, n->a); i++) {
            NodeId arm = ast_list(w->ast, n->a)[i];
            const Node *an = nd(w, arm);
            if (an->flags & NF_LET) {
                for (uint32_t j = 0; j < ast_list_len(w->ast, an->a); j++)
                    bind_locals(w, ast_list(w->ast, an->a)[j], 0);
                kw_expr(w, an->c);
            } else {
                kw_expr(w, an->a);
            }
            kw_block(w, an->b);
        }
        kw_block(w, n->b);
        break;
    case N_WHILE:
        kw_expr(w, n->a);
        kw_block(w, n->b);
        break;
    case N_FOR: {
        LoopRecord lr = ast_loop_record(w->ast, s);
        bool mut = false;
        for (uint32_t i = 0; i < ast_list_len(w->ast, lr.vars); i++) {
            NodeId v = ast_list(w->ast, lr.vars)[i];
            mut |= nd(w, v)->kind == N_FOR_VAR && (nd(w, v)->flags & NF_MUT);
            bind_locals(w, v, 0);
        }
        if (mut)
            kw_place(w, n->a, PL_WRITE, s);
        else
            kw_expr(w, n->a);
        kw_block(w, n->b);
        break;
    }
    case N_MATCH_STMT:
        kw_expr(w, s);
        break;
    case N_DEFER: case N_ERRDEFER:
        operation(w, s);
        if (n->kind == N_ERRDEFER)
            kw_stmt(w, n->b);
        else
            kw_stmt(w, n->a);
        break;
    case N_SELECT: case N_SCOPE: case N_PARALLEL:
        operation(w, s);
        ast_children(w->ast, s, child_cb, w);
        break;
    case N_ASSERT: case N_STATIC_ASSERT: case N_ASM:
        kw_expr(w, n->a);
        break;
    default:
        kw_expr(w, s);
        break;
    }
    /* The statement's own reports, unless an operation took precedence
     * (then pending was cut back already). */
    for (uint32_t i = w->pend_base; i < w->pending.len; i++)
        kernel_err(w, w->pending.items[i].at, w->pending.items[i].slug, w->pending.items[i].msg);
    w->pending.len = w->pend_base;
    w->stmt = saved_stmt;
    w->stmt_reported = saved_rep;
    w->stmt_op = saved_op;
    w->pend_base = saved_base;
}

static void kw_block(KW *w, NodeId b)
{
    if (!b)
        return;
    const Node *n = nd(w, b);
    if (n->kind != N_BLOCK) {
        kw_stmt(w, b);
        return;
    }
    if (++w->depth > KW_MAX_DEPTH || stack_deep()) {
        kernel_err(w, b, "nesting-too-deep", "the block is nested too deeply");
        w->depth--;
        return;
    }
    for (uint32_t i = 0; i < ast_list_len(w->ast, n->a); i++)
        kw_stmt(w, ast_list(w->ast, n->a)[i]);
    kw_expr(w, n->b);
    w->depth--;
}

/* Any function body may call a kernel function with a literal callback,
 * so every body is walked to check kernel contracts. */
void check_kernel_body(Checker *k)
{
    Compiler *c = k->c;
    if (!k->body || !k->fn || k->subst)
        return;
    const Decl *dp = decl_get(c, k->fn);
    if (dp->kind != DK_FN || (dp->attrs & DA_EXTERN))
        return;
    const Node *fnode = ast_node(k->ast, dp->node);
    if (!fnode->b)
        return;
    KW w = { .k = k, .c = c, .ast = k->ast, .b = k->body, .t = k->t, .fn = k->fn };
    w.fn_kernel = (fnode->flags & NF_KERNEL) != 0;
    if (w.fn_kernel) {
        /* The signature (12.2): reported once at the function. */
        bool bad = false;
        w.bad = arena_alloc(&c->arena, k->body->locals.len + 1);
        for (uint32_t i = 0; i < k->body->locals.len; i++) {
            const LocalInfo *li = &k->body->locals.items[i];
            if (li->is_param && !kernel_type(c, li->type)) {
                w.bad[i] = 1;
                bad = true;
            }
        }
        TypeId ret = dp->base;
        if (ret && type_kind(c, ret) == TY_ERRUNION)
            kerr(k, dp->node, "kernel-error-union", "a kernel function cannot return an error union");
        else if (ret && !kernel_type(c, ret))
            bad = true;
        for (uint32_t i = 0; i < dp->ntparams; i++)
            if (!dp->tparams[i].const_type && type_class(c, type_param(c, k->fn, i)) != TC_PLAIN)
                bad = true;
        if (bad)
            kerr(k, dp->node, "non-kernel-type",
                 "a kernel function takes and returns only kernel-compatible types, and its type "
                 "parameters are constrained by `Plain`");
        w.kernel = true;
    }
    kw_block(&w, fnode->b);
}

/* ---- The kernel call graph (12.2) ------------------------------------------------------- */

#define KERNEL_MAX_SPECIALIZATION 16
#define KERNEL_MAX_SPECIALIZATIONS 256

/* The closures specializations tell apart (12.2), interned as tuples of
 * numbers so that equal closures, and equal lists of them, have equal
 * numbers: a kernel function by name [SPZ_FN, d], closure parameter j of
 * a function compiled once, as itself [SPZ_PAR, f, j], function literal
 * number k of function f [SPZ_LIT, f, k, s], s the list of the closures
 * of f's specialization when the literal depends on them and the empty
 * list otherwise, and a list of closures [SPZ_LIST, closures ...]. */
enum { SPZ_FN = 1, SPZ_PAR, SPZ_LIT, SPZ_LIST };

typedef Vec(uint32_t) SpzVec;

typedef struct SpzTab {
    Arena *arena;
    SpzVec pool;                    /* the tuples' elements */
    SpzVec off;                     /* tuple t is pool[off[t] .. off[t + 1]) */
    SpzVec next;                    /* chains of tuples by hash: tuple + 1 */
    SpzVec emark, vmark;            /* by tuple: the call, and the function, it
                                       was last counted for */
    U32Map head;                    /* hash -> the first tuple of its chain + 1 */
} SpzTab;

static uint32_t spz_intern(SpzTab *t, const uint32_t *x, uint32_t n)
{
    uint32_t h = hash_bytes(x, n * sizeof *x), k = 0;
    if (!h)
        h = 1;
    if (u32map_get(&t->head, h, &k))
        for (uint32_t i = k; i; i = t->next.items[i - 1]) {
            uint32_t o = t->off.items[i - 1];
            if (t->off.items[i] - o == n && !memcmp(t->pool.items + o, x, n * sizeof *x))
                return i - 1;
        }
    uint32_t id = t->next.len;
    for (uint32_t i = 0; i < n; i++)
        vec_push_heap(&t->pool, x[i]);
    vec_push_heap(&t->off, t->pool.len);
    vec_push_heap(&t->next, k);
    vec_push_heap(&t->emark, 0);
    vec_push_heap(&t->vmark, 0);
    u32map_put(t->arena, &t->head, h, id + 1);
    return id;
}

/* The list of closures call e in function f passes in f's specialization
 * sigma (a list), in scratch. */
static uint32_t spz_args(Compiler *c, SpzTab *t, SpzVec *scratch, DeclId f, const KernelEdge *e,
                         uint32_t sigma, uint32_t empty)
{
    scratch->len = 0;
    vec_push_heap(scratch, SPZ_LIST);
    for (uint32_t i = 0; i < e->nargs; i++) {
        const KernelCArg *a = &c->prog->kernel_cargs.items[e->args + i];
        uint32_t k;
        if (a->kind == KA_PAR) {
            k = t->pool.items[t->off.items[sigma] + 1 + a->v];
        } else if (a->kind == KA_FN) {
            uint32_t x[2] = { SPZ_FN, a->v };
            k = spz_intern(t, x, 2);
        } else {
            uint32_t x[4] = { SPZ_LIT, f, a->v, a->dep ? sigma : empty };
            k = spz_intern(t, x, 4);
        }
        vec_push_heap(scratch, k);
    }
    return spz_intern(t, scratch->items, scratch->len);
}

/* The depth and the number of the specializations of kernel functions
 * (12.2), over the calls that pass closures (KE_SPEC) of the functions
 * verts, by vertex: kern, a kernel function; cyclic, on a cycle of kernel
 * calls; from and to, the ends of each edge.
 *
 * A function no call specializes is compiled once, as itself, at depth
 * 0. The specializations a call makes are the distinct lists of closures
 * it passes in the specializations of the function it is in; when it
 * passes none that depends on them, that is one, and starts a chain at
 * depth 1, and otherwise the chain goes one level deeper. A function's
 * specializations are those its calls make. The functions are visited
 * in an order in which the calls that specialize one come from those
 * visited before it (Kahn's), and a call is counted at its callee.
 *
 * A function's specializations are not kept (and its calls that depend
 * on them make none known, and are not reported) when a call that makes
 * more than KERNEL_MAX_SPECIALIZATIONS of it specializes it, which is
 * that call's error, or when calls not seen here may specialize it: a
 * kernel function used as a value. So a function has at most
 * KERNEL_MAX_SPECIALIZATIONS per call of it, and the work is linear in
 * the program that many times over: no more than the specialized bodies
 * the program compiles to. The calls of and from functions on cycles,
 * and those that pass a closure not known or of the wrong number, make
 * none. Depths are kept as sets, capped at 17, which tell 16 from the
 * rest. */
static void kernel_spz_check(Compiler *c, const DeclId *verts, uint32_t nv, const uint8_t *kern,
                             const uint8_t *cyclic, const uint32_t *from, const uint32_t *to)
{
    Program *p = c->prog;
    uint32_t ne = p->kernel_edges.len;
    uint32_t *np = arena_alloc(&c->arena, (nv + 1) * sizeof *np);
    uint8_t *opq = arena_alloc(&c->arena, nv + 1);
    for (uint32_t v = 0; v < nv; v++) {
        TypeId ft = decl_get(c, verts[v])->type;
        if (!kern[v] || type_kind(c, ft) != TY_FN)
            continue;
        for (uint32_t i = 0; i < type_fn_param_count(c, ft); i++)
            np[v] += type_kind(c, type_fn_param(c, ft, i)) == TY_FN;
    }
    /* The live calls: those that make specializations. */
    uint8_t *live = arena_alloc(&c->arena, ne + 1);
    uint32_t *indeg = arena_alloc(&c->arena, (nv + 1) * sizeof *indeg);
    uint32_t *ostart = arena_alloc(&c->arena, (nv + 2) * sizeof *ostart);
    uint32_t *istart = arena_alloc(&c->arena, (nv + 2) * sizeof *istart);
    for (uint32_t i = 0; i < ne; i++) {
        const KernelEdge *e = &p->kernel_edges.items[i];
        if (e->flags & KE_PASS)
            opq[to[i]] = 1;
        if (!(e->flags & KE_SPEC) || cyclic[from[i]] || cyclic[to[i]] || e->nargs != np[to[i]])
            continue;
        bool ok = true;
        for (uint32_t k = 0; k < e->nargs && ok; k++) {
            const KernelCArg *a = &p->kernel_cargs.items[e->args + k];
            ok = a->kind != KA_UNK && (a->kind != KA_PAR || a->v < np[from[i]]);
        }
        if (!ok)
            continue;
        live[i] = 1;
        ostart[from[i] + 1]++;
        istart[to[i] + 1]++;
        indeg[to[i]]++;
    }
    for (uint32_t v = 0; v < nv; v++) {
        ostart[v + 1] += ostart[v];
        istart[v + 1] += istart[v];
    }
    uint32_t *oadj = arena_alloc(&c->arena, (ostart[nv] + 1) * sizeof *oadj);
    uint32_t *iadj = arena_alloc(&c->arena, (istart[nv] + 1) * sizeof *iadj);
    uint32_t *ofill = arena_alloc(&c->arena, (nv + 1) * sizeof *ofill);
    uint32_t *ifill = arena_alloc(&c->arena, (nv + 1) * sizeof *ifill);
    for (uint32_t i = 0; i < ne; i++)
        if (live[i]) {
            oadj[ostart[from[i]] + ofill[from[i]]++] = i;
            iadj[istart[to[i]] + ifill[to[i]]++] = i;
        }

    SpzTab t = { .arena = &c->arena };
    vec_push_heap(&t.off, 0);
    SpzVec scratch = { 0 }, sets = { 0 };
    uint32_t empty;
    {
        uint32_t x = SPZ_LIST;
        empty = spz_intern(&t, &x, 1);
    }
    uint32_t *sstart = arena_alloc(&c->arena, (nv + 1) * sizeof *sstart);
    uint32_t *slen = arena_alloc(&c->arena, (nv + 1) * sizeof *slen);
    uint8_t *known = arena_alloc(&c->arena, nv + 1);
    uint32_t *dmask = arena_alloc(&c->arena, (nv + 1) * sizeof *dmask);
    uint32_t *queue = arena_alloc(&c->arena, (nv + 1) * sizeof *queue);
    const uint32_t deep = 1u << KERNEL_MAX_SPECIALIZATION, cap = 1u << (KERNEL_MAX_SPECIALIZATION + 1);
    uint32_t qh = 0, qt = 0, stamp = 0;
    for (uint32_t v = 0; v < nv; v++)
        if (!indeg[v] && !cyclic[v])
            queue[qt++] = v;
    while (qh < qt) {
        uint32_t v = queue[qh++];
        uint32_t vstamp = ++stamp;
        bool ok = !opq[v];
        sstart[v] = sets.len;
        if (istart[v] == istart[v + 1]) {
            /* Compiled once, as itself. */
            dmask[v] = 1;
            scratch.len = 0;
            vec_push_heap(&scratch, SPZ_LIST);
            for (uint32_t j = 0; j < np[v]; j++) {
                uint32_t x[3] = { SPZ_PAR, verts[v], j };
                uint32_t k = spz_intern(&t, x, 3);
                vec_push_heap(&scratch, k);
            }
            uint32_t s0 = spz_intern(&t, scratch.items, scratch.len);
            vec_push_heap(&sets, s0);
        }
        for (uint32_t q = istart[v]; q < istart[v + 1]; q++) {
            uint32_t i = iadj[q], u = from[i];
            const KernelEdge *e = &p->kernel_edges.items[i];
            bool dep = false;
            for (uint32_t k = 0; k < e->nargs; k++) {
                const KernelCArg *a = &p->kernel_cargs.items[e->args + k];
                dep |= a->kind == KA_PAR || (a->kind == KA_LIT && a->dep);
            }
            /* Its depths. */
            if (dep) {
                uint32_t m = dmask[u] << 1;
                if (m & (cap << 1))
                    m = (m & ~(cap << 1)) | cap;
                dmask[v] |= m;
                if (kern[u] && (dmask[u] & deep))
                    diag_at(c, file_ast(c, e->file), e->at, "kernel-specialization-too-deep",
                            "this call makes a chain of kernel closure specializations deeper than %d",
                            KERNEL_MAX_SPECIALIZATION);
            } else {
                dmask[v] |= 2;
            }
            /* Its specializations. */
            if (!dep) {
                uint32_t r = spz_args(c, &t, &scratch, verts[u], e, empty, empty);
                if (ok && t.vmark.items[r] != vstamp) {
                    t.vmark.items[r] = vstamp;
                    vec_push_heap(&sets, r);
                }
                continue;
            }
            if (!known[u]) {
                ok = false;
                continue;
            }
            uint32_t estamp = ++stamp, n = 0;
            for (uint32_t k = 0; k < slen[u] && n <= KERNEL_MAX_SPECIALIZATIONS; k++) {
                uint32_t r = spz_args(c, &t, &scratch, verts[u], e, sets.items[sstart[u] + k], empty);
                if (t.emark.items[r] == estamp)
                    continue;
                t.emark.items[r] = estamp;
                n++;
                if (ok && t.vmark.items[r] != vstamp) {
                    t.vmark.items[r] = vstamp;
                    vec_push_heap(&sets, r);
                }
            }
            if (n > KERNEL_MAX_SPECIALIZATIONS) {
                ok = false;
                if (kern[u])
                    diag_at(c, file_ast(c, e->file), e->at, "kernel-specialization-too-many",
                            "this call makes more than %d specializations of its kernel function: one for each "
                            "distinct combination of closures it passes in the specializations of the function "
                            "it is in", KERNEL_MAX_SPECIALIZATIONS);
            }
        }
        if (!ok)
            sets.len = sstart[v];
        known[v] = ok;
        slen[v] = sets.len - sstart[v];
        for (uint32_t q = ostart[v]; q < ostart[v + 1]; q++) {
            uint32_t w = to[oadj[q]];
            if (--indeg[w] == 0)
                queue[qt++] = w;
        }
    }
    vec_free_heap(&t.pool);
    vec_free_heap(&t.off);
    vec_free_heap(&t.next);
    vec_free_heap(&t.emark);
    vec_free_heap(&t.vmark);
    vec_free_heap(&scratch);
    vec_free_heap(&sets);
}

void kernel_graph_check(Compiler *c)
{
    Program *p = c->prog;
    uint32_t ne = p->kernel_edges.len;
    if (!ne)
        return;
    /* Vertices: the declarations the edges name. */
    U32Map vid = { 0 };
    Vec(DeclId) verts = { 0 };
    for (uint32_t i = 0; i < ne; i++) {
        DeclId ends[2] = { p->kernel_edges.items[i].from, p->kernel_edges.items[i].to };
        for (int k = 0; k < 2; k++) {
            uint32_t v;
            if (!u32map_get(&vid, ends[k], &v)) {
                u32map_put(&c->arena, &vid, ends[k], verts.len);
                vec_push(&c->arena, &verts, ends[k]);
            }
        }
    }
    uint32_t nv = verts.len;
    uint8_t *kern = arena_alloc(&c->arena, nv + 1);
    for (uint32_t v = 0; v < nv; v++)
        kern[v] = decl_is_kernel(c, verts.items[v]);
    uint32_t *from = arena_alloc(&c->arena, (ne + 1) * sizeof *from);
    uint32_t *to = arena_alloc(&c->arena, (ne + 1) * sizeof *to);
    for (uint32_t i = 0; i < ne; i++) {
        u32map_get(&vid, p->kernel_edges.items[i].from, &from[i]);
        u32map_get(&vid, p->kernel_edges.items[i].to, &to[i]);
    }
    /* Adjacency (CSR) of the call edges among kernel functions. */
    uint32_t *start = arena_alloc(&c->arena, (nv + 2) * sizeof *start);
    uint32_t *adj = arena_alloc(&c->arena, (ne + 1) * sizeof *adj);
    for (uint32_t i = 0; i < ne; i++)
        if ((p->kernel_edges.items[i].flags & (KE_CALL | KE_PASS)) && kern[from[i]] && kern[to[i]])
            start[from[i] + 1]++;
    for (uint32_t v = 0; v < nv; v++)
        start[v + 1] += start[v];
    uint32_t *fill = arena_alloc(&c->arena, (nv + 1) * sizeof *fill);
    for (uint32_t i = 0; i < ne; i++)
        if ((p->kernel_edges.items[i].flags & (KE_CALL | KE_PASS)) && kern[from[i]] && kern[to[i]])
            adj[start[from[i]] + fill[from[i]]++] = to[i];
    /* Tarjan's components, iteratively. */
    uint32_t *index = arena_alloc(&c->arena, (nv + 1) * sizeof *index);
    uint32_t *low = arena_alloc(&c->arena, (nv + 1) * sizeof *low);
    uint32_t *comp = arena_alloc(&c->arena, (nv + 1) * sizeof *comp);
    uint32_t *csize = arena_alloc(&c->arena, (nv + 1) * sizeof *csize);
    uint8_t *on = arena_alloc(&c->arena, nv + 1);
    uint32_t *stack = arena_alloc(&c->arena, (nv + 1) * sizeof *stack);
    uint32_t *cs_v = arena_alloc(&c->arena, (nv + 1) * sizeof *cs_v);
    uint32_t *cs_e = arena_alloc(&c->arena, (nv + 1) * sizeof *cs_e);
    uint32_t next = 1, sp = 0, ncomp = 0;
    for (uint32_t r = 0; r < nv; r++) {
        if (index[r])
            continue;
        uint32_t csp = 0;
        cs_v[csp] = r;
        cs_e[csp++] = start[r];
        index[r] = low[r] = next++;
        stack[sp++] = r;
        on[r] = 1;
        while (csp) {
            uint32_t v = cs_v[csp - 1];
            if (cs_e[csp - 1] < start[v + 1]) {
                uint32_t u = adj[cs_e[csp - 1]++];
                if (!index[u]) {
                    index[u] = low[u] = next++;
                    stack[sp++] = u;
                    on[u] = 1;
                    cs_v[csp] = u;
                    cs_e[csp++] = start[u];
                } else if (on[u] && index[u] < low[v]) {
                    low[v] = index[u];
                }
                continue;
            }
            if (low[v] == index[v]) {
                uint32_t u;
                do {
                    u = stack[--sp];
                    on[u] = 0;
                    comp[u] = ncomp;
                    csize[ncomp]++;
                } while (u != v);
                ncomp++;
            }
            csp--;
            if (csp && low[v] < low[cs_v[csp - 1]])
                low[cs_v[csp - 1]] = low[v];
        }
    }
    uint8_t *cyclic = arena_alloc(&c->arena, nv + 1);
    for (uint32_t i = 0; i < ne; i++) {
        const KernelEdge *e = &p->kernel_edges.items[i];
        if (!(e->flags & (KE_CALL | KE_PASS)) || !kern[from[i]] || !kern[to[i]])
            continue;
        if (comp[from[i]] == comp[to[i]] && (csize[comp[from[i]]] > 1 || from[i] == to[i])) {
            cyclic[from[i]] = 1;
            diag_at(c, file_ast(c, e->file), e->at, "kernel-recursion",
                    "kernel code is not recursive: this %s is on a cycle of kernel functions",
                    (e->flags & KE_CALL) ? "call" : "use of a kernel function as a closure");
        }
    }
    kernel_spz_check(c, verts.items, nv, kern, cyclic, from, to);
}

/* ---- Specializations (12.2; DESIGN.md 7.11) ------------------------------------------ */

bool kernel_specializes(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    if (dp->kind != DK_FN || !decl_is_kernel(c, d))
        return false;
    for (uint32_t i = 0; i < dp->count; i++) {
        const Param *p = decl_param(c, d, i);
        if (p->mode == PM_BORROW && type_kind(c, p->type) == TY_FN)
            return true;
    }
    return false;
}

/* The closure argument a names (TY_CLOSARG), or 0 when it is none this
 * compiler specializes for: a function literal, a kernel function, or a
 * closure parameter of the specialization being checked. */
static TypeId closure_of(Checker *k, NodeId a)
{
    Compiler *c = k->c;
    while (ast_node(k->ast, a)->kind == N_PAREN)
        a = ast_node(k->ast, a)->a;
    const Node *n = ast_node(k->ast, a);
    Res r = k->t->res[a];
    if (n->kind == N_FN_LIT) {
        uint32_t num = fn_lit_number(c, k->fn, a);
        if (num == UINT32_MAX)
            return 0;
        return type_closarg(c, k->fn, num, k->inst_args, k->ninst_args);
    }
    if ((n->kind == N_NAME || n->kind == N_MEMBER) && r.kind == RES_DECL) {
        const Decl *dp = decl_get(c, r.id);
        if (dp->kind != DK_FN || dp->ntparams || !decl_is_kernel(c, r.id))
            return 0;
        return type_closarg(c, r.id, CLOSARG_FN, NULL, 0);
    }
    if (n->kind == N_NAME && r.kind == RES_LOCAL && r.id < k->body->locals.len && k->nclosargs) {
        const LocalInfo *li = &k->body->locals.items[r.id];
        const Decl *fp = decl_get(c, k->fn);
        if (!li->is_param || li->param_index >= fp->count)
            return 0;
        /* Its closure: the one given to the specialization for it. */
        uint32_t j = 0;
        for (uint32_t i = 0; i < li->param_index; i++) {
            const Param *p = decl_param(c, k->fn, i);
            j += p->mode == PM_BORROW && type_kind(c, p->type) == TY_FN;
        }
        const Param *p = decl_param(c, k->fn, li->param_index);
        if (p->mode != PM_BORROW || type_kind(c, p->type) != TY_FN || j >= k->nclosargs)
            return 0;
        return k->closargs[j];
    }
    return 0;
}

void kernel_spec_finish(Checker *k)
{
    Compiler *c = k->c;
    if (!k->fn || (k->generic && !k->subst) || c->error_count != k->errors_at_start)
        return;
    for (uint32_t s = 0; s + 2 < k->kspecs.len; s += 3) {
        NodeId e = k->kspecs.items[s], callee = k->kspecs.items[s + 1];
        DeclId d = k->kspecs.items[s + 2];
        const Decl *dp = decl_get(c, d);
        const Node *n = ast_node(k->ast, e);
        uint32_t na = ast_list_len(k->ast, n->b);
        if (na > dp->count || dp->count - na > 1)
            continue;
        uint32_t off = dp->count - na;
        const uint32_t *args = ast_list(k->ast, n->b);
        TypeId *cl = arena_alloc(&c->arena, (dp->count + 1) * sizeof *cl);
        uint32_t m = 0;
        bool ok = true;
        for (uint32_t i = off; i < dp->count && ok; i++) {
            const Param *p = decl_param(c, d, i);
            if (p->mode != PM_BORROW || type_kind(c, p->type) != TY_FN)
                continue;
            cl[m] = closure_of(k, args[i - off]);
            ok = cl[m] && !type_is_open(c, cl[m]);
            m++;
        }
        if (!ok || !m)
            continue;
        TypeId ct = type_targs(c, cl, m);
        if (dp->ntparams) {
            u32map_put(&c->arena, &k->spec_args, callee, ct);
            continue;
        }
        k->t->res[callee].aux = ct;
        enqueue_instance(k, e, d, cl, m);
    }
}

