/* The overlap rule of spec 7.3, 7.4 and 7.5; see memcheck.h.
 *
 * The rules follow the machine-checked model of compiler/BunnyHopper/Spec/
 * Memory/Core.lean (`CallOk`): an operand is a path with a mode; two
 * operands of one call conflict when they overlap and one of them is
 * `mut` or `move`; every conflict needs a side that is copied, chosen by
 * the resolution order of 7.3 (the read operand that can be copied, then
 * the `mut` operand, the later of two); a copied `mut` operand never
 * overlaps a later `mut` operand passed by reference; the places a
 * function literal, a block, an arm or a loop body names are operands
 * that are never copied, so the operand they conflict with is; and a
 * nested call's `mut` and `move` operands, and an assignment's right
 * side's, never overlap an operand fixed before them (K below). */
#include "memcheck.h"

#include <string.h>

#include "program.h"
#include "types.h"

enum { MD_READ, MD_MUT, MD_MOVE };
/* How an expression's value is used where it occurs. */
enum { U_READ, U_CONSUME, U_MUT, U_MOVE };

/* Path steps: field i, tuple element i, "some element". `*b` of a box and
 * a handle add none: a step through one is a step in its target. */
#define ST_FIELD(i) ((uint32_t)(i) << 2)
#define ST_TUPLE(i) (((uint32_t)(i) << 2) | 1u)
#define ST_ELEM 2u
#define MAX_STEPS 48

typedef struct MPlace {
    uint32_t root;
    bool global;
    bool gvar;                  /* a module-level `var` or `task_local var` */
    uint32_t syn;               /* the local written at its root, + 1 */
    bool slice;                 /* a slice or view of the place's elements */
    bool nomove;                /* nothing can be moved out of it (7.2) */
    uint32_t n;
    uint32_t steps[MAX_STEPS];
} MPlace;

typedef struct MOp {
    uint32_t root;
    uint32_t first, n;          /* in MC.steps */
    NodeId node;
    TypeId type;
    uint8_t mode;
    bool byref;                 /* a place passed by reference */
    bool slice;
    bool plaincopy;             /* a plain or counted value given to `move`: a copy */
    bool copied;
    uint32_t pos;               /* of a literal's or block's operand: the call's operands before it */
} MOp;

typedef struct Bind {
    bool set;
    uint32_t root;
    uint32_t first, n;
} Bind;

typedef Vec(MOp) OpVec;

typedef struct Region {
    uint32_t start, end;        /* a local declared in here is the region's own */
    OpVec caps;
} Region;

/* A `scope` statement of the body (11.2): the places lent to its tasks,
 * operands of the whole statement from their `spawn` on. */
typedef struct LFrame {
    uint32_t handle;            /* the local of the scope's handle */
    uint32_t start, end;        /* its span: a local declared in it is its own */
    uint32_t loops;             /* the loops around it */
    OpVec lent;
} LFrame;

typedef struct MC {
    Compiler *c;
    const Ast *ast;
    const CheckedBody *cb;
    bool report;
    Arena *a;
    Vec(uint32_t) steps;
    OpVec stack;                /* the operands fixed by enclosing calls */
    uint32_t kbase;             /* K is stack[kbase .. len) */
    Vec(Region) regions;
    Bind *bind;
    uint32_t *ldecl;
    U32Map lnode;               /* declaration node -> local + 1 */
    U32Map *flags;
    U32Map reported;
    int depth;
    Vec(LFrame) frames;
    uint32_t loops;             /* the loops around the current statement */
    NodeId spawn;               /* the spawn whose call mc_call checks next */
} MC;

/* The decisions of the body memcheck_body last ran on. */
static struct {
    const CheckedBody *cb;
    Arena arena;
    U32Map flags;
} cur;

/* Lines (file << 20 ^ line, and the file and line) of `overlapping-arguments`
 * errors, for memcheck_filter_diags. */
static Vec(uint32_t) err_lines;

static const Node *nd(MC *m, NodeId n) { return ast_node(m->ast, n); }

static TypeId ntype(MC *m, NodeId n) { return m->cb->node_type[n]; }

static void set_flag(MC *m, NodeId n, uint32_t f)
{
    uint32_t v = 0;
    u32map_get(m->flags, n, &v);
    u32map_put(m->a, m->flags, n, v | f);
}

static void err(MC *m, NodeId at, const char *msg)
{
    uint32_t v;
    if (!m->report || u32map_get(&m->reported, at, &v))
        return;
    u32map_put(m->a, &m->reported, at, 1);
    diag_at(m->c, m->ast, at, "overlapping-arguments", "%s", msg);
    Span s = ast_span(m->ast, at);
    vec_push_heap(&err_lines, s.file);
    vec_push_heap(&err_lines, s.line);
}

/* ---- Places -------------------------------------------------------------- */

static void push_step(MPlace *p, uint32_t s)
{
    if (p->n < MAX_STEPS)
        p->steps[p->n++] = s;   /* deeper steps are dropped: a shorter path overlaps more */
}

static bool is_view_method(uint32_t bm)
{
    return bm >= BM_RESHAPE && bm <= BM_SPLIT_COLS && bm != BM_EXTENT && bm != BM_STRIDE
           && bm != BM_IS_CONTIGUOUS;
}

static bool global_place(MC *m, DeclId d, MPlace *p)
{
    DeclKind k = (DeclKind)decl_get(m->c, d)->kind;
    if (k != DK_LET && k != DK_VAR && k != DK_ONCE_LET && k != DK_TASK_LOCAL)
        return false;
    p->global = true;
    p->gvar = k == DK_VAR || k == DK_TASK_LOCAL;
    p->root = d;
    p->n = 0;
    p->syn = 0;
    p->nomove = true;
    return true;
}

/* The path of e, if e is a place (7.3 "Places"). */
static bool place(MC *m, NodeId e, MPlace *p, int depth)
{
    if (!e || depth > 400)
        return false;
    const Node *n = nd(m, e);
    if (m->cb->node_const[e].kind != CV_NONE || (m->cb->node_flags[e] & NODE_UNWRAP))
        return false;
    Res r = m->cb->node_res[e];
    switch (n->kind) {
    case N_PAREN: case N_UNWRAP:
        return place(m, n->a, p, depth + 1);
    case N_NAME: case N_SELF_VALUE:
        if (r.kind == RES_LOCAL) {
            if (r.id >= m->cb->locals.len || m->cb->locals.items[r.id].kind == LK_CONST)
                return false;
            p->global = p->gvar = false;
            p->syn = r.id + 1;
            p->slice = false;
            const LocalInfo *li = &m->cb->locals.items[r.id];
            p->nomove = li->kind == LK_MUT_PARAM || (li->is_param && li->param_index < decl_get(m->c, m->cb->fn)->count
                                                     && decl_param(m->c, m->cb->fn, li->param_index)->mode != PM_MOVE);
            const Bind *b = &m->bind[r.id];
            if (b->set) {
                p->nomove = true;
                p->root = b->root;
                p->n = 0;
                for (uint32_t i = 0; i < b->n; i++)
                    push_step(p, m->steps.items[b->first + i]);
            } else {
                p->root = r.id;
                p->n = 0;
            }
            return true;
        }
        if (r.kind == RES_DECL)
            return global_place(m, r.id, p);
        return false;
    case N_MEMBER:
        if (r.kind == RES_DECL)
            return global_place(m, r.id, p);
        if (r.kind == RES_FIELD) {
            if (!place(m, n->a, p, depth + 1))
                return false;
            if (m->cb->node_flags[n->a] & NODE_DEREF)
                p->nomove = true;
            push_step(p, ST_FIELD(r.id));
            return true;
        }
        if (r.kind == RES_SWIZZLE && r.id == 1) {
            if (!place(m, n->a, p, depth + 1))
                return false;
            push_step(p, ST_FIELD(0x1000 + (r.aux & 3)));
            return true;
        }
        return false;
    case N_TUPLE_INDEX:
        if (!place(m, n->a, p, depth + 1))
            return false;
        push_step(p, ST_TUPLE(r.id));
        return true;
    case N_INDEX: {
        if (!place(m, n->a, p, depth + 1))
            return false;
        uint32_t na = ast_list_len(m->ast, n->b);
        if (na && nd(m, ast_list(m->ast, n->b)[0])->kind == N_RANGE)
            p->slice = true;
        push_step(p, ST_ELEM);
        p->nomove = true;
        return true;
    }
    case N_UNARY: {
        if (n->op != UOP_DEREF)
            return false;
        TypeId t = ntype(m, n->a);
        if (!t || (!box_target(m->c, t) && type_kind(m->c, type_underlying(m->c, t)) != TY_SHARED
                   && type_kind(m->c, type_underlying(m->c, t)) != TY_BORROW))
            return false;       /* a raw pointer's target is no place of this function */
        if (!place(m, n->a, p, depth + 1))
            return false;
        p->nomove = true;
        return true;
    }
    case N_CALL: {
        /* A view made of a place is the place of its elements (7.3). */
        Res cr = m->cb->node_res[n->a];
        const Node *cn = nd(m, n->a);
        if (cr.kind != RES_BUILTIN_METHOD || !is_view_method(cr.id) || cn->kind != N_MEMBER)
            return false;
        if (!place(m, cn->a, p, depth + 1))
            return false;
        if (!p->n || p->steps[p->n - 1] != ST_ELEM)
            push_step(p, ST_ELEM);
        p->slice = true;
        return true;
    }
    default:
        return false;
    }
}

static void ex(MC *m, NodeId e, int use);

/* The index expressions of place e, evaluated when it is fixed (and a
 * view method's arguments), in order. */
static void place_subs(MC *m, NodeId e, int depth)
{
    if (!e || depth > 400)
        return;
    const Node *n = nd(m, e);
    switch (n->kind) {
    case N_PAREN: case N_UNWRAP: case N_MEMBER: case N_TUPLE_INDEX: case N_UNARY:
        if (n->kind == N_MEMBER && m->cb->node_res[e].kind == RES_DECL)
            return;
        place_subs(m, n->a, depth + 1);
        return;
    case N_INDEX:
        place_subs(m, n->a, depth + 1);
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->b); i++)
            ex(m, ast_list(m->ast, n->b)[i], U_READ);
        return;
    case N_CALL:
        place_subs(m, nd(m, n->a)->a, depth + 1);
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->b); i++)
            ex(m, ast_list(m->ast, n->b)[i], U_READ);
        return;
    default:
        return;
    }
}

static uint32_t intern_steps(MC *m, const MPlace *p)
{
    uint32_t first = m->steps.len;
    for (uint32_t i = 0; i < p->n; i++)
        vec_push(m->a, &m->steps, p->steps[i]);
    return first;
}

static MOp make_op(MC *m, const MPlace *p, NodeId node, TypeId t, uint8_t mode)
{
    MOp o = { .root = p->root, .n = p->n, .node = node, .type = t, .mode = mode, .slice = p->slice };
    o.first = intern_steps(m, p);
    return o;
}

static bool overlap(MC *m, const MOp *a, const MOp *b)
{
    if (a->root != b->root)
        return false;
    uint32_t k = a->n < b->n ? a->n : b->n;
    for (uint32_t i = 0; i < k; i++)
        if (m->steps.items[a->first + i] != m->steps.items[b->first + i])
            return false;
    return true;
}

static bool writes(const MOp *o) { return o->mode != MD_READ; }

static bool conflict(MC *m, const MOp *a, const MOp *b)
{
    return (writes(a) || writes(b)) && overlap(m, a, b);
}

/* Between operands a and b of one call, a fixed first: an operand after
 * a `move` operand that names the moved binding or a part of it is the
 * move checker's `use-after-move` (kir.c), and only that is reported
 * (7.3): `f(move x, move x)`, `f(move x, x.name)`. */
static bool own_conflict(MC *m, const MOp *a, const MOp *b)
{
    return a->mode != MD_MOVE && conflict(m, a, b);
}

/* A `move` operand ends its place, so the operands before it that
 * overlap it cannot be resolved by copying: `f(x.name, move x)` is
 * `overlapping-arguments` (7.3), unless the earlier one is already a copy. */
static bool move_conflict(MC *m, const MOp *a, const MOp *b)
{
    /* An argument for a `move` parameter written without `move`, of a
     * plain or counted value, is a copy made when it is fixed. */
    return b->mode == MD_MOVE && !a->plaincopy && own_conflict(m, a, b);
}

/* The kind of t as this body's module sees it: a type of another module
 * that hides its kind is owned (3.1). */
static TypeClass mc_class(MC *m, TypeId t)
{
    if (!m->cb->targs && type_hidden_kind(m->c, decl_get(m->c, m->cb->fn)->file, t))
        return TC_OWNED;
    return type_class(m->c, t);
}

static bool is_copy(const MOp *o) { return o->copied || o->plaincopy; }

/* Between operand cap of a literal or block of a call and the call's
 * operand number i, o: the places of a literal stand where it is written
 * in argument order, those of a block after every argument, so one that
 * names a binding moved by an operand before it is `use-after-move`
 * (kir.c), and only that is reported (7.3). */
static bool cap_conflict(MC *m, const MOp *cap, const MOp *o, uint32_t i)
{
    return !(o->mode == MD_MOVE && i < cap->pos) && conflict(m, cap, o);
}

/* "An operand *can be copied* when it is passed by reference, holds a
 * plain or counted value and is not a slice or view." */
static bool copyable(MC *m, const MOp *o)
{
    if (!o->byref || o->slice || !o->type)
        return false;
    TypeClass k = mc_class(m, o->type);
    return k == TC_PLAIN || k == TC_MANAGED;
}

/* An occurrence of place p, used as `mode`, in the regions whose bodies
 * contain it: an operand of each region that does not declare its root. */
static void lent_check(MC *m, const MPlace *p, NodeId node, uint8_t mode);

static void occur(MC *m, const MPlace *p, NodeId node, uint8_t mode)
{
    if (!p->global && p->syn)
        lent_check(m, p, node, mode);
    if (p->global || !p->syn || !m->regions.len)
        return;
    uint32_t off = m->ldecl[p->syn - 1];
    MOp o = { 0 };
    bool made = false;
    for (uint32_t i = 0; i < m->regions.len; i++) {
        Region *r = &m->regions.items[i];
        if (off >= r->start && off < r->end)
            continue;
        if (!made) {
            o = make_op(m, p, node, ntype(m, node), mode);
            made = true;
        }
        vec_push(m->a, &r->caps, o);
    }
}

/* A use of place p, as `mode`, in the block of a `scope` statement after
 * a `spawn` lent an overlapping place to a task: a conflict when either
 * changes it (11.2). */
static void lent_check(MC *m, const MPlace *p, NodeId node, uint8_t mode)
{
    for (uint32_t f = 0; f < m->frames.len; f++) {
        const LFrame *fr = &m->frames.items[f];
        for (uint32_t i = 0; i < fr->lent.len; i++) {
            const MOp *l = &fr->lent.items[i];
            if (l->root != p->root || (l->mode == MD_READ && mode == MD_READ))
                continue;
            uint32_t k = l->n < p->n ? l->n : p->n, j = 0;
            while (j < k && m->steps.items[l->first + j] == p->steps[j])
                j++;
            if (j < k)
                continue;
            err(m, node, l->mode == MD_MUT
                             ? "this place overlaps one lent `mut` to a task of the enclosing scope, which the "
                               "block cannot use until the scope ends (11.2, 7.3)"
                             : "this changes or moves a place that overlaps one lent to a task of the enclosing "
                               "scope for reading, until the scope ends (11.2, 7.3)");
            return;
        }
    }
}

static bool is_fn_type(MC *m, TypeId t)
{
    return t && type_kind(m->c, type_underlying(m->c, t)) == TY_FN;
}

/* The places that spawn sp lends to its task (11.2): its operands
 * stack[base ..] passed by reference and the places of the function
 * literals given to it, when the spawn can lend them and they are not
 * copied, from now to the end of the target scope. A `fn` parameter
 * passed on is lent `mut`. A `mut` lend in a loop inside the scope
 * conflicts with the one of the iteration before. */
static void lend_register(MC *m, NodeId sp, uint32_t base, const OpVec *caps)
{
    Res sr = m->cb->node_res[sp];
    if (sr.kind != RES_LOCAL || !(sr.aux & SPF_FRAME) || (sr.aux & (SPF_MOVED | SPF_LIT)))
        return;
    LFrame *fr = NULL;
    for (uint32_t f = m->frames.len; f-- > 0;)
        if (m->frames.items[f].handle == sr.id) {
            fr = &m->frames.items[f];
            break;
        }
    if (!fr)
        return;
    uint32_t n = m->stack.len - base;
    uint32_t nc = caps ? caps->len : 0;
    for (uint32_t i = 0; i < n + nc; i++) {
        MOp o = i < n ? m->stack.items[base + i] : caps->items[i - n];
        if (i < n && (o.mode == MD_MOVE || is_copy(&o) || !o.byref))
            continue;
        if (o.mode == MD_MOVE)
            o.mode = MD_MUT;
        uint32_t off = o.root < m->cb->locals.len ? m->ldecl[o.root] : 0;
        if (off >= fr->start && off < fr->end)
            continue;               /* not lent: moved, or task-lend-inside-scope */
        if (i < n && is_fn_type(m, o.type))
            o.mode = MD_MUT;
        if (i < n && o.mode == MD_READ && copyable(m, &o))
            continue;               /* copied at the spawn */
        if (o.mode == MD_MUT && m->loops > fr->loops)
            err(m, o.node, "a `spawn` in a loop lends this place `mut` again in each iteration, while the "
                           "task of the iteration before may still use it (11.2, 7.3)");
        vec_push(m->a, &fr->lent, o);
    }
}

static uint8_t use_mode(MC *m, int use, TypeId t)
{
    switch (use) {
    case U_MUT:
        return MD_MUT;
    case U_MOVE:
        (void)t;
        return MD_MOVE;         /* a written `move e`, whatever its type (7.3) */
    case U_CONSUME:
        return t && mc_class(m, t) == TC_OWNED ? MD_MOVE : MD_READ;
    default:
        return MD_READ;
    }
}

/* ---- Regions: literals, blocks, arms and loop bodies --------------------- */

static void region_push(MC *m, NodeId at)
{
    Span s = ast_span(m->ast, at);
    Region r = { .start = s.start, .end = s.end };
    vec_push(m->a, &m->regions, r);
}

static OpVec region_pop(MC *m)
{
    return m->regions.items[--m->regions.len].caps;
}

static void st(MC *m, NodeId s);
static void any(MC *m, NodeId n, int use);

/* The body of a function literal or a block: it runs inside the call it
 * is given to, later, so nothing that encloses it is fixed for it. */
static void lit_body(MC *m, NodeId body)
{
    uint32_t kb = m->kbase;
    m->kbase = m->stack.len;
    any(m, body, U_CONSUME);
    m->kbase = kb;
}

/* The nested rule: a `mut` or `move` operand never overlaps an operand
 * fixed before it by an enclosing call or assignment. */
static void check_nested(MC *m, const MOp *o, uint32_t kend, const char *what)
{
    if (!writes(o))
        return;
    for (uint32_t k = m->kbase; k < kend; k++)
        if (overlap(m, o, &m->stack.items[k])) {
            err(m, o->node, what);
            return;
        }
}

/* ---- Calls ----------------------------------------------------------------- */

static bool is_kind(MC *m, NodeId n, NodeKind k) { return n && nd(m, n)->kind == k; }

/* Copy decisions and errors for the operands stack[base ..] of one call
 * and the operands `caps` of its literals and block. */
static void resolve(MC *m, uint32_t base, OpVec *caps)
{
    MOp *ops = m->stack.items + base;
    uint32_t n = m->stack.len - base;
    for (bool changed = true; changed;) {
        changed = false;
        for (uint32_t j = 0; j < n; j++) {
            for (uint32_t i = 0; i < j; i++) {
                MOp *a = &ops[i], *b = &ops[j];
                if (!own_conflict(m, a, b) || move_conflict(m, a, b))
                    continue;
                bool ca = is_copy(a), cb = is_copy(b);
                if (ca && cb)
                    continue;
                if (ca) {
                    /* A copied `mut` operand and a later one by reference:
                     * the later one is copied too, if it can be. */
                    if (a->mode == MD_MUT && b->mode == MD_MUT && copyable(m, b)) {
                        b->copied = true;
                        changed = true;
                    }
                    continue;
                }
                if (cb)
                    continue;
                MOp *pick = NULL;
                if (a->mode == MD_READ && copyable(m, a))
                    pick = a;
                else if (b->mode == MD_READ && copyable(m, b))
                    pick = b;
                else if (a->mode == MD_MUT && b->mode == MD_READ && copyable(m, a))
                    pick = a;
                else if (b->mode == MD_MUT && a->mode == MD_READ && copyable(m, b))
                    pick = b;
                else if (a->mode == MD_MUT && b->mode == MD_MUT && copyable(m, b))
                    pick = b;
                if (pick) {
                    pick->copied = true;
                    changed = true;
                }
            }
        }
        for (uint32_t ci = 0; caps && ci < caps->len; ci++)
            for (uint32_t i = 0; i < n; i++)
                if (cap_conflict(m, &caps->items[ci], &ops[i], i) && !is_copy(&ops[i]) && copyable(m, &ops[i])) {
                    ops[i].copied = true;
                    changed = true;
                }
    }
    for (uint32_t j = 0; j < n; j++) {
        for (uint32_t i = 0; i < j; i++) {
            MOp *a = &ops[i], *b = &ops[j];
            if (!own_conflict(m, a, b))
                continue;
            bool ca = is_copy(a), cb = is_copy(b);
            if (move_conflict(m, a, b))
                err(m, b->node, "this `move` operand ends a place that an earlier operand of the call overlaps "
                                "(7.3)");
            else if (!ca && !cb)
                err(m, b->node, "this operand overlaps an earlier operand of the call, one of them may be changed, "
                                "and neither can be copied: only a plain or counted value passed by reference is "
                                "copied (7.3)");
            else if (ca && !cb && a->mode == MD_MUT && b->mode == MD_MUT)
                err(m, b->node, "a copied `mut` operand overlaps this later `mut` operand, which is changed in "
                                "place (7.3)");
        }
    }
    for (uint32_t ci = 0; caps && ci < caps->len; ci++)
        for (uint32_t i = 0; i < n; i++) {
            const MOp *cap = &caps->items[ci];
            if (!cap_conflict(m, cap, &ops[i], i))
                continue;
            if (!is_copy(&ops[i])) {
                err(m, cap->node, "the function literal or block given to this call names a place "
                                  "that overlaps an operand of the call, one of them may be changed, "
                                  "and the operand cannot be copied (7.3, 7.5)");
                break;
            }
            /* The place a block or literal names is never the copied
             * operand: a copied `mut` operand before one it changes in
             * place is the conflict of 7.3. */
            if (ops[i].mode == MD_MUT && writes(cap) && i < cap->pos) {
                err(m, cap->node, "the function literal or block given to this call changes in place a place "
                                  "that an earlier `mut` operand of the call overlaps, and the block's place is "
                                  "never the copied operand (7.3, 7.5)");
                break;
            }
        }
    /* Nested in an enclosing call's argument or an assignment's right side. */
    for (uint32_t i = 0; i < n; i++)
        check_nested(m, &ops[i], base, "this call changes or moves a place that overlaps an operand fixed before "
                                       "it, by an enclosing call or assignment (7.3)");
    for (uint32_t ci = 0; caps && ci < caps->len; ci++)
        check_nested(m, &caps->items[ci], base, "this call changes or moves a place that overlaps an operand fixed "
                                                "before it, by an enclosing call or assignment (7.3)");
    for (uint32_t i = 0; i < n; i++) {
        if (ops[i].copied)
            set_flag(m, ops[i].node, MC_COPY);
        /* A counted copy for a `move` parameter is not the last use of
         * its local while an earlier operand by reference overlaps it. */
        if (ops[i].plaincopy && mc_class(m, ops[i].type) == TC_MANAGED)
            for (uint32_t k = 0; k < i; k++)
                if (ops[k].byref && !ops[k].copied && overlap(m, &ops[k], &ops[i])) {
                    set_flag(m, ops[i].node, MC_KEEP);
                    break;
                }
    }
}

/* Argument a for a parameter of mode pm and type pt (0: unknown). */
static void arg_operand(MC *m, NodeId a, ParamMode pm, TypeId pt, OpVec *caps)
{
    NodeId x = a;
    bool marker = false, explicit_move = false;
    if (is_kind(m, a, N_MUT_ARG)) {
        marker = true;
        x = nd(m, a)->a;
    } else if (is_kind(m, a, N_UNARY) && nd(m, a)->op == UOP_MOVE) {
        explicit_move = true;
        x = nd(m, a)->a;
    }
    NodeId lx = x;
    while (is_kind(m, lx, N_PAREN))
        lx = nd(m, lx)->a;
    if (is_kind(m, lx, N_FN_LIT) && pt && type_kind(m->c, pt) == TY_FN) {
        /* A literal given to a `fn` parameter runs during the call: the
         * places it names are operands of the call (7.5). */
        region_push(m, lx);
        lit_body(m, nd(m, lx)->c);
        OpVec got = region_pop(m);
        /* A decorated function's body is a literal that carries the
         * decorator's span (decorate.c): its conflicts are reported at
         * the decorator. */
        Span ls = ast_span(m->ast, lx);
        for (uint32_t i = 0; i < got.len; i++) {
            Span cs = ast_span(m->ast, got.items[i].node);
            if (cs.file != ls.file || cs.start < ls.start || cs.start >= ls.end)
                got.items[i].node = lx;
            vec_push(m->a, caps, got.items[i]);
        }
        return;
    }
    MPlace p;
    if (!place(m, x, &p, 0)) {
        ex(m, a, explicit_move ? U_CONSUME : marker ? U_MUT : pm == PM_MOVE ? U_CONSUME : U_READ);
        return;
    }
    place_subs(m, x, 0);
    TypeId t = ntype(m, x);
    TypeClass k = t ? mc_class(m, t) : TC_OWNED;
    uint8_t mode = MD_READ;
    bool byref = false, plaincopy = false;
    if (explicit_move) {
        /* A written `move e` ends its place whatever its type (5.14, 7.3). */
        mode = MD_MOVE;
    } else if (marker || pm == PM_MUT) {
        mode = MD_MUT;
        byref = true;
    } else if (pm == PM_MOVE) {
        /* "An argument for a `move` parameter written without `move`,
         * whose value is plain or counted, is a copy (7.1), and counts as
         * a read operand" (7.3). */
        if (k == TC_PLAIN || k == TC_MANAGED)
            plaincopy = true;
        else
            mode = MD_MOVE;
    } else {
        byref = true;
    }
    /* A `move` operand that cannot be moved out of its place is
     * move-out-of-place (lowering), and an overlap it makes is reported
     * beside it: two rules (7.3). */
    occur(m, &p, x, mode);
    if (p.global) {
        if (p.gvar && byref)
            set_flag(m, a, MC_GLOBAL);
        return;
    }
    MOp o = make_op(m, &p, a, t, mode);
    o.byref = byref;
    o.plaincopy = plaincopy;
    o.slice = p.slice || k == TC_SECOND_CLASS || (pt && mc_class(m, pt) == TC_SECOND_CLASS);
    vec_push(m->a, &m->stack, o);
}

static void mc_call(MC *m, NodeId e)
{
    Compiler *c = m->c;
    const Node *n = nd(m, e);
    NodeId sp = m->spawn;
    m->spawn = 0;
    NodeId callee = n->a;
    Res r = m->cb->node_res[callee];
    uint32_t na = ast_list_len(m->ast, n->b);
    const uint32_t *args = ast_list(m->ast, n->b);
    NodeId recv = 0;
    ParamMode recv_mode = PM_BORROW;
    TypeId recv_type = 0;
    TypeId ft = 0;
    DeclId d = 0;
    uint32_t poff = 0;
    bool builtin = false;
    NodeId cn = callee;
    if (is_kind(m, cn, N_INDEX))
        cn = nd(m, cn)->a;
    if (r.kind == RES_METHOD) {
        d = r.id;
        ft = decl_get(c, d)->type;
        if (decl_get(c, d)->count && decl_param(c, d, 0)->is_self && is_kind(m, cn, N_MEMBER)) {
            recv = nd(m, cn)->a;
            recv_mode = decl_param(c, d, 0)->mode;
            recv_type = decl_param(c, d, 0)->type;
            poff = 1;
        }
    } else if (r.kind == RES_BUILTIN_METHOD || r.kind == RES_DYN_METHOD || r.kind == RES_CONSTRAINT_METHOD) {
        if (is_kind(m, cn, N_MEMBER) && m->cb->node_res[nd(m, cn)->a].kind != RES_TYPE
            && !(r.kind == RES_BUILTIN_METHOD && r.aux)) {
            recv = nd(m, cn)->a;
            if (r.kind == RES_DYN_METHOD) {
                TypeId rt = ntype(m, recv);
                IfaceMethod im;
                if (rt && type_kind(c, rt) == TY_DYN && iface_method(c, type_elem(c, rt), rt, r.id, &im)) {
                    ft = im.type;
                    poff = 1;
                    recv_mode = type_fn_param_mode(c, ft, 0);
                }
            }
        }
    } else if (r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN) {
        d = r.id;
        ft = decl_get(c, d)->type;
    } else if (r.kind == RES_BUILTIN) {
        builtin = true;
    } else if (r.kind != RES_TYPE) {
        /* A function value, evaluated before the arguments (5.1). */
        ex(m, callee, U_READ);
        TypeId t = ntype(m, callee);
        if (t && (type_kind(c, t) == TY_FN || type_kind(c, t) == TY_EXTFN))
            ft = t;
    }
    uint32_t base = m->stack.len;
    OpVec caps = { 0 };
    if (recv)
        arg_operand(m, recv, recv_mode, recv_type, &caps);
    bool pack = false;
    for (uint32_t i = 0; i < na; i++) {
        NodeId a = args[i];
        ParamMode pm = PM_BORROW;
        TypeId pt = 0;
        if (builtin) {
            pm = is_kind(m, a, N_MUT_ARG) ? PM_MUT
               : (r.id == BI_SHARE || r.id == BI_UNSHARE || (r.id == BI_REPLACE && i == 1)) ? PM_MOVE
               : PM_BORROW;
        } else if (ft && !pack) {
            uint32_t idx = poff + i;
            if (idx < type_fn_param_count(c, ft)) {
                pm = type_fn_param_mode(c, ft, idx);
                pt = type_fn_param(c, ft, idx);
                if (d && idx < decl_get(c, d)->count && decl_param(c, d, idx)->pack)
                    pack = true;
            }
        } else if (is_kind(m, a, N_MUT_ARG)) {
            pm = PM_MUT;
        }
        if (pack)
            pm = PM_BORROW;
        uint32_t c0 = caps.len;
        arg_operand(m, a, pm, pack ? 0 : pt, &caps);
        for (uint32_t ci = c0; ci < caps.len; ci++)
            caps.items[ci].pos = m->stack.len - base;
    }
    if (n->c && is_kind(m, n->c, N_BLOCK_ARG)) {
        region_push(m, n->c);
        lit_body(m, nd(m, n->c)->b);
        OpVec got = region_pop(m);
        for (uint32_t i = 0; i < got.len; i++) {
            got.items[i].pos = m->stack.len - base;
            vec_push(m->a, &caps, got.items[i]);
        }
    }
    resolve(m, base, &caps);
    if (sp)
        lend_register(m, sp, base, &caps);
    m->stack.len = base;
}

/* ---- match, if let and for (7.4) ---------------------------------------------- */

static void bind_local(MC *m, uint32_t l, const MPlace *p)
{
    if (l >= m->cb->locals.len)
        return;
    m->bind[l].set = true;
    m->bind[l].root = p->root;
    m->bind[l].n = p->n;
    m->bind[l].first = intern_steps(m, p);
}

/* The bindings of pattern pat over place p: each refers to its part. */
static void bind_pattern(MC *m, NodeId pat, MPlace *p, int depth)
{
    if (!pat || depth > 200)
        return;
    const Node *n = nd(m, pat);
    if (n->kind == N_PAT_TUPLE) {
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++) {
            MPlace q = *p;
            push_step(&q, ST_TUPLE(i));
            bind_pattern(m, ast_list(m->ast, n->a)[i], &q, depth + 1);
        }
        return;
    }
    if (n->kind != N_PAT_PATH && n->kind != N_PAT_DOT)
        return;
    Res r = m->cb->node_res[pat];
    if (r.aux)
        bind_local(m, r.aux - 1, p);
    if (n->b)
        bind_pattern(m, n->b, p, depth + 1);    /* a variant's payload: the same place */
}

static void bind_for_vars(MC *m, NodeId v, MPlace *p, int depth)
{
    if (!v || depth > 200)
        return;
    const Node *n = nd(m, v);
    if (n->kind == N_FOR_VAR) {
        uint32_t l;
        if (u32map_get(&m->lnode, v, &l))
            bind_local(m, l - 1, p);
        return;
    }
    if (n->kind == N_FOR_TUPLE)
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++) {
            MPlace q = *p;
            push_step(&q, ST_TUPLE(i));
            bind_for_vars(m, ast_list(m->ast, n->a)[i], &q, depth + 1);
        }
}

static bool for_var_mut(MC *m, NodeId v, int depth)
{
    if (!v || depth > 200)
        return false;
    const Node *n = nd(m, v);
    if (n->kind == N_FOR_VAR)
        return (n->flags & NF_MUT) != 0;
    if (n->kind == N_FOR_TUPLE)
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++)
            if (for_var_mut(m, ast_list(m->ast, n->a)[i], depth + 1))
                return true;
    return false;
}

/* The operand x of a statement `stmt` that binds parts of it, as an
 * operand of a call whose block is the arms or body, read or `mut`:
 * the places the body names conflict with it, resolved by copying the
 * operand when it holds a plain or counted value (MC_SNAP). Returns the
 * region opened for the body, which the caller fills and closes with
 * bind_close; false when the operand is a value or moved. */
static bool bind_open(MC *m, NodeId stmt, NodeId x, bool mut, bool moving, MPlace *p)
{
    if (moving || !place(m, x, p, 0)) {
        ex(m, x, moving ? U_MOVE : U_CONSUME);
        return false;
    }
    place_subs(m, x, 0);
    occur(m, p, x, mut ? MD_MUT : MD_READ);
    if (p->global) {
        if (p->gvar)
            set_flag(m, x, mut ? MC_SNAP | MC_SNAP_BACK : MC_SNAP);
        return false;
    }
    region_push(m, stmt);
    return true;
}

static void bind_close(MC *m, NodeId x, bool mut, const MPlace *p)
{
    OpVec caps = region_pop(m);
    MOp o = make_op(m, p, x, ntype(m, x), mut ? MD_MUT : MD_READ);
    o.byref = true;
    o.slice = p->slice || (o.type && mc_class(m, o.type) == TC_SECOND_CLASS);
    bool snap = false;
    for (uint32_t i = 0; i < caps.len; i++) {
        if (!conflict(m, &caps.items[i], &o))
            continue;
        if (copyable(m, &o))
            snap = true;
        else
            err(m, caps.items[i].node, "the body names a place that overlaps the operand it binds, one of them "
                                       "may be changed, and the operand cannot be copied (7.4)");
    }
    if (snap)
        set_flag(m, x, mut ? MC_SNAP | MC_SNAP_BACK : MC_SNAP);
    uint32_t kend = m->stack.len;
    check_nested(m, &o, kend, "this changes a place that overlaps an operand fixed before it, by an enclosing "
                              "call or assignment (7.3)");
    for (uint32_t i = 0; i < caps.len; i++)
        check_nested(m, &caps.items[i], kend, "this changes or moves a place that overlaps an operand fixed "
                                               "before it, by an enclosing call or assignment (7.3)");
}

static void operand_of(MC *m, NodeId *x, bool *mut, bool *moving)
{
    if (is_kind(m, *x, N_MUT_ARG)) {
        *mut = true;
        *x = nd(m, *x)->a;
    }
    if (is_kind(m, *x, N_UNARY) && nd(m, *x)->op == UOP_MOVE)
        *moving = true;
}

static void mc_match(MC *m, NodeId e, int use)
{
    const Node *n = nd(m, e);
    NodeId x = n->a;
    bool mut = (n->flags & NF_MUT) != 0, moving = (m->cb->node_flags[e] & NODE_MOVING) != 0;
    operand_of(m, &x, &mut, &moving);
    MPlace p;
    bool open = bind_open(m, e, x, mut, moving, &p);
    for (uint32_t i = 0; i < ast_list_len(m->ast, n->b); i++) {
        NodeId arm = ast_list(m->ast, n->b)[i];
        const Node *an = nd(m, arm);
        if (open)
            for (uint32_t j = 0; j < ast_list_len(m->ast, an->a); j++)
                bind_pattern(m, ast_list(m->ast, an->a)[j], &p, 0);
        ex(m, an->b, U_READ);
        any(m, an->c, use);
    }
    if (open)
        bind_close(m, x, mut, &p);
}

/* An `if let` arm: its pattern binds parts of its value (7.4). */
static void mc_iflet(MC *m, NodeId arm, int use)
{
    const Node *an = nd(m, arm);
    NodeId x = an->c;
    bool mut = (an->flags & NF_MUT) != 0, moving = (m->cb->node_flags[arm] & NODE_MOVING) != 0;
    operand_of(m, &x, &mut, &moving);
    MPlace p;
    bool open = bind_open(m, arm, x, mut, moving, &p);
    if (open)
        for (uint32_t j = 0; j < ast_list_len(m->ast, an->a); j++)
            bind_pattern(m, ast_list(m->ast, an->a)[j], &p, 0);
    any(m, an->b, use);
    if (open)
        bind_close(m, x, mut, &p);
}

static void mc_for(MC *m, NodeId s)
{
    const Node *n = nd(m, s);
    LoopRecord lr = ast_loop_record(m->ast, s);
    uint32_t nv = ast_list_len(m->ast, lr.vars);
    const uint32_t *vars = ast_list(m->ast, lr.vars);
    NodeId x = n->a;
    bool mut = false, moving = (m->cb->node_flags[s] & NODE_MOVING) != 0;
    for (uint32_t i = 0; i < nv; i++)
        mut |= for_var_mut(m, vars[i], 0);
    operand_of(m, &x, &mut, &moving);
    TypeId t = ntype(m, x);
    bool range = t && type_kind(m->c, type_underlying(m->c, t)) == TY_RANGE;
    MPlace p;
    bool open = false;
    if (range)
        ex(m, x, U_READ);
    else
        open = bind_open(m, s, x, mut, moving, &p);
    if (open && nv) {
        MPlace q = p;
        if (!q.n || q.steps[q.n - 1] != ST_ELEM || !q.slice)
            push_step(&q, ST_ELEM);
        /* `for (i, x in e)`: i is the index, a value. */
        bind_for_vars(m, vars[nv - 1], &q, 0);
    }
    m->loops++;
    st(m, n->b);
    m->loops--;
    if (open)
        bind_close(m, x, mut, &p);
}

/* ---- Statements and expressions ------------------------------------------------ */

static void mc_assign(MC *m, NodeId s)
{
    /* "An assignment evaluates its right side before it fixes its left
     * place (6.2), so its right side is not nested in it." */
    const Node *n = nd(m, s);
    NodeId lhs = n->a;
    ex(m, n->b, U_CONSUME);
    if (is_kind(m, lhs, N_NAME) && m->cb->node_res[lhs].kind == RES_NONE)
        return;                     /* `_ = e` */
    MPlace p;
    if (!place(m, lhs, &p, 0)) {
        ex(m, lhs, U_MUT);
        return;
    }
    place_subs(m, lhs, 0);
    occur(m, &p, lhs, MD_MUT);
}

static bool is_stmt_kind(uint16_t k)
{
    switch (k) {
    case N_BLOCK: case N_UNSAFE_STMT: case N_EXPR_STMT: case N_ASSIGN: case N_IF_STMT: case N_WHILE:
    case N_FOR: case N_MATCH_STMT: case N_SELECT: case N_SCOPE: case N_RETURN: case N_FAIL: case N_BREAK:
    case N_CONTINUE: case N_DEFER: case N_ERRDEFER: case N_ASSERT: case N_STATIC_ASSERT: case N_ASM: case N_BINDING:
        return true;
    default:
        return false;
    }
}

static void any(MC *m, NodeId n, int use)
{
    if (!n)
        return;
    if (is_stmt_kind(nd(m, n)->kind))
        st(m, n);
    else
        ex(m, n, use);
}

static void st(MC *m, NodeId s)
{
    if (!s || m->depth > 2000)
        return;
    m->depth++;
    const Node *n = nd(m, s);
    switch (n->kind) {
    case N_BLOCK:
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++)
            st(m, ast_list(m->ast, n->a)[i]);
        ex(m, n->b, U_CONSUME);
        break;
    case N_UNSAFE_STMT: case N_DEFER:
        any(m, n->a, U_READ);
        break;
    case N_ERRDEFER:
        any(m, n->b, U_READ);
        break;
    case N_EXPR_STMT: case N_ASSERT: case N_STATIC_ASSERT: case N_ASM:
        ex(m, n->a, U_READ);
        break;
    case N_RETURN: case N_FAIL:
        ex(m, n->a, U_CONSUME);
        break;
    case N_BINDING:
        ex(m, n->c, U_CONSUME);
        break;
    case N_ASSIGN:
        mc_assign(m, s);
        break;
    case N_IF_STMT:
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++) {
            NodeId arm = ast_list(m->ast, n->a)[i];
            if (nd(m, arm)->flags & NF_LET) {
                mc_iflet(m, arm, U_READ);
            } else {
                ex(m, nd(m, arm)->a, U_READ);
                any(m, nd(m, arm)->b, U_READ);
            }
        }
        any(m, n->b, U_READ);
        break;
    case N_WHILE:
        ex(m, n->a, U_READ);
        m->loops++;
        st(m, n->b);
        m->loops--;
        break;
    case N_FOR:
        mc_for(m, s);
        break;
    case N_MATCH_STMT:
        mc_match(m, s, U_READ);
        break;
    case N_SELECT:
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++) {
            const Node *an = nd(m, ast_list(m->ast, n->a)[i]);
            ex(m, an->b, U_READ);
            any(m, an->c, U_READ);
        }
        break;
    case N_SCOPE: {
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++)
            ex(m, nd(m, ast_list(m->ast, n->a)[i])->b, U_READ);
        Span ss = ast_span(m->ast, s);
        Res hr = m->cb->node_res[s];
        LFrame fr = { .handle = hr.kind == RES_LOCAL ? hr.id : UINT32_MAX, .start = ss.start, .end = ss.end,
                      .loops = m->loops };
        vec_push(m->a, &m->frames, fr);
        st(m, n->b);
        m->frames.len--;
        break;
    }
    case N_PARALLEL: {
        uint32_t nb = ast_list_len(m->ast, n->a);
        const uint32_t *binds = ast_list(m->ast, n->a);
        MPlace ps[32];
        NodeId ts[32];
        bool opened[32];
        uint32_t nopen = nb < 32 ? nb : 32;
        for (uint32_t i = 0; i < nb; i++) {
            const Node *bn = nd(m, binds[i]);
            NodeId src = bn->b;
            while (src && is_kind(m, src, N_PAREN))
                src = nd(m, src)->a;
            if (src && is_kind(m, src, N_CALL) && ast_list_len(m->ast, nd(m, src)->b) == 1
                && is_kind(m, nd(m, src)->a, N_MEMBER)) {
                NodeId target = nd(m, nd(m, src)->a)->a;
                NodeId sz = ast_list(m->ast, nd(m, src)->b)[0];
                ex(m, sz, U_READ);
                if (i < nopen) {
                    ts[i] = target;
                    opened[i] = bind_open(m, s, target, true, false, &ps[i]);
                }
            } else if (i < nopen) {
                opened[i] = false;
            }
        }
        st(m, n->b);
        for (uint32_t i = nopen; i-- > 0;)
            if (opened[i])
                bind_close(m, ts[i], true, &ps[i]);
        break;
    }
    default:
        if (!is_stmt_kind(n->kind))
            ex(m, s, U_READ);
        break;
    }
    m->depth--;
}

static void inits(MC *m, ListId l)
{
    for (uint32_t i = 0; i < ast_list_len(m->ast, l); i++) {
        NodeId x = ast_list(m->ast, l)[i];
        ex(m, is_kind(m, x, N_NAMED_INIT) ? nd(m, x)->b : x, U_CONSUME);
    }
}

static void ex(MC *m, NodeId e, int use)
{
    if (!e || m->depth > 2000)
        return;
    const Node *n = nd(m, e);
    if (is_stmt_kind(n->kind)) {
        st(m, e);
        return;
    }
    m->depth++;
    MPlace p;
    switch (n->kind) {
    case N_NAME: case N_SELF_VALUE: case N_MEMBER: case N_TUPLE_INDEX: case N_INDEX: case N_UNARY:
    case N_UNWRAP: case N_PAREN: case N_CALL:
        if ((n->kind != N_UNARY || n->op == UOP_DEREF) && n->kind != N_PAREN && place(m, e, &p, 0)) {
            place_subs(m, e, 0);
            occur(m, &p, e, use_mode(m, use, ntype(m, e)));
            m->depth--;
            return;
        }
        break;
    default:
        break;
    }
    switch (n->kind) {
    case N_PAREN:
        ex(m, n->a, use);
        break;
    case N_TUPLE:
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++)
            ex(m, ast_list(m->ast, n->a)[i], U_CONSUME);
        break;
    case N_DOT_LIT:
        inits(m, n->a);
        break;
    case N_ARRAY_LIT:
        inits(m, n->c);
        break;
    case N_COMPOSITE:
        inits(m, n->b);
        break;
    case N_NAMED_INIT:
        ex(m, n->b, U_CONSUME);
        break;
    case N_FN_LIT:
        lit_body(m, n->c);
        break;
    case N_MATCH_EXPR:
        mc_match(m, e, use);
        break;
    case N_UNSAFE_EXPR:
        any(m, n->a, use);
        break;
    case N_IF_EXPR:
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++) {
            NodeId arm = ast_list(m->ast, n->a)[i];
            if (nd(m, arm)->flags & NF_LET) {
                mc_iflet(m, arm, use);
            } else {
                ex(m, nd(m, arm)->a, U_READ);
                any(m, nd(m, arm)->b, use);
            }
        }
        any(m, n->b, use);
        break;
    case N_BINARY: case N_RANGE:
        ex(m, n->a, U_READ);
        ex(m, n->b, U_READ);
        break;
    case N_IS:
        ex(m, n->a, U_READ);
        break;
    case N_COALESCE:
        ex(m, n->a, U_CONSUME);
        ex(m, n->b, U_CONSUME);
        break;
    case N_CATCH:
        ex(m, n->a, U_CONSUME);
        any(m, n->c, use);
        break;
    case N_CAST:
        ex(m, n->a, U_READ);
        break;
    case N_UNARY:
        ex(m, n->a, n->op == UOP_MOVE ? U_MOVE : U_READ);
        break;
    case N_SPAWN:
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->a); i++)
            ex(m, nd(m, ast_list(m->ast, n->a)[i])->b, U_READ);
        if (is_kind(m, n->b, N_CALL))
            m->spawn = e;
        ex(m, n->b, U_CONSUME);
        m->spawn = 0;
        break;
    case N_MEMBER: case N_TUPLE_INDEX: case N_TRY: case N_UNWRAP:
        ex(m, n->a, n->kind == N_TRY || n->kind == N_UNWRAP ? U_CONSUME : U_READ);
        break;
    case N_CHAIN:
        ex(m, n->a, use);
        break;
    case N_CALL:
        mc_call(m, e);
        break;
    case N_INDEX:
        ex(m, n->a, U_READ);
        for (uint32_t i = 0; i < ast_list_len(m->ast, n->b); i++)
            ex(m, ast_list(m->ast, n->b)[i], U_READ);
        break;
    case N_MUT_ARG:
        ex(m, n->a, U_MUT);
        break;
    case N_BLOCK_ARG:
        lit_body(m, n->b);
        break;
    default:
        break;
    }
    m->depth--;
}

/* ---- Driver -------------------------------------------------------------------- */

static void run(Compiler *c, const CheckedBody *cb, bool report)
{
    arena_release(&cur.arena);
    memset(&cur, 0, sizeof cur);
    cur.cb = cb;
    const Decl *d = decl_get(c, cb->fn);
    if (d->kind != DK_FN)
        return;
    const Ast *ast = file_ast(c, d->file);
    NodeId body = ast_node(ast, d->node)->b;
    if (!body)
        return;
    MC m = { .c = c, .ast = ast, .cb = cb, .report = report, .a = &cur.arena, .flags = &cur.flags };
    uint32_t nl = cb->locals.len;
    m.bind = arena_alloc(m.a, ((size_t)nl + 1) * sizeof *m.bind);
    m.ldecl = arena_alloc(m.a, ((size_t)nl + 1) * sizeof *m.ldecl);
    for (uint32_t l = 0; l < nl; l++) {
        NodeId dn = cb->locals.items[l].node;
        m.ldecl[l] = dn ? ast_span(ast, dn).start : 0;
        if (dn)
            u32map_put(m.a, &m.lnode, dn, l + 1);
    }
    st(&m, body);
}

void memcheck_body(Compiler *c, const CheckedBody *cb, bool report)
{
    run(c, cb, report);
}

uint32_t memcheck_flags(Compiler *c, const CheckedBody *cb, NodeId n)
{
    if (cur.cb != cb)
        run(c, cb, false);
    uint32_t v = 0;
    u32map_get(&cur.flags, n, &v);
    return v;
}

void memcheck_filter_diags(Compiler *c, uint32_t from)
{
    if (!err_lines.len)
        return;
    uint32_t w = from;
    for (uint32_t i = from; i < c->diags.len; i++) {
        Diagnostic d = c->diags.items[i];
        bool drop = false;
        if (d.severity == SEV_ERROR && d.slug && !strcmp(d.slug, "use-after-move"))
            for (uint32_t k = 0; k + 1 < err_lines.len && !drop; k += 2)
                drop = err_lines.items[k] == d.file && err_lines.items[k + 1] == d.line;
        if (drop) {
            c->error_count--;
            continue;
        }
        c->diags.items[w++] = d;
    }
    c->diags.len = w;
}
