/* Lowering: from checked bodies (check.h) to KIR (kir.h). See
 * bootstrap/DESIGN.md section 5.2.
 *
 * Expressions are flattened into temporaries in evaluation order (5.1):
 * operands left to right, the place of an assignment before its value.
 * Constant expressions are emitted as their values. Control flow becomes
 * blocks: `&&` and `||` branch, `if` and `match` expressions write a
 * result temporary, and a `match` tests its arms in order. */
#include "lower_internal.h"

#include <stdlib.h>

/* The place a `return` stores the result in: _0, or in a block the
 * enclosing function's _0, through the environment. */
static KirPlace ret_place(Lower *L)
{
    return L->blk ? L->blk_ret : kir_place_local(L->b, 0);
}

const Node *node(Lower *L, NodeId n)
{
    return ast_node(L->ast, n);
}

Span span(Lower *L, NodeId n)
{
    return ast_span(L->ast, n);
}

/* Whether e is lowered as its constant value. */
static bool folded(Lower *L, NodeId e)
{
    return L->cb->node_const[e].kind != CV_NONE;
}

/* In the trial lowering of a generic body (lower_program): a constant
 * expression whose value only an instantiation fixes, such as
 * `sizeof(T)`, a constant parameter or `T.MIN` (8.2), and what is
 * computed from it, also an untyped operand that takes its type and value
 * from one (`1` in `N - 1`): an opaque value (trial_opaque). */
static bool instance_value(Lower *L, NodeId e)
{
    return L->c->generic_trial && L->cb->node_const[e].kind == CV_NONE && (L->cb->node_flags[e] & NODE_CONST);
}

TypeId ntype(Lower *L, NodeId n)
{
    return L->cb->node_type[n];
}

LocalId temp(Lower *L, TypeId t, NodeId at)
{
    return kir_local(L->c, L->b, t, 0, span(L, at), false);
}

void assign(Lower *L, KirPlace p, KirRvalue rv, Span s)
{
    if (rv.kind == KR_USE && rv.nops == 1 && p.base_kind == KB_LOCAL && !p.nproj) {
        const KirOperand *o = &L->b->operands.items[rv.first_op];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && o->place.base_kind == KB_LOCAL && !o->place.nproj
            && L->b->locals.items[o->place.base].mut_closure)
            L->b->locals.items[p.base].mut_closure = true;
    }
    KirStmt st = { .kind = KS_ASSIGN, .place = p, .rv = rv, .span = s };
    kir_push(L->c, L->b, L->bb, st);
}

KirRvalue rv_ops(Lower *L, uint8_t kind, TypeId t, const KirOperand *ops, uint32_t n)
{
    KirRvalue rv = { .kind = kind, .type = t };
    rv.first_op = kir_operands(L->c, L->b, ops, n);
    rv.nops = n;
    return rv;
}

KirRvalue rv_use(Lower *L, KirOperand o)
{
    return rv_ops(L, KR_USE, o.type, &o, 1);
}

/* ---- Ownership (7.2, 7.4; DESIGN.md 5.6) --------------------------------------------- */

/* Whether a value of type t needs destruction: it is owned (3.1), which
 * a type is through a `drop` method somewhere in it. */
bool needs_drop(Lower *L, TypeId t)
{
    return t && t != TY_ERROR && type_needs_drop(L->c, t);
}

/* Whether t is a managed type that holds counted references: `shared
 * T`, and plain aggregates of them (3.5, 7.1). Copying such a
 * value retains every reference in it (KRF_RETAIN), and its owners
 * release them. */
static bool hidden_kind(Lower *L, TypeId t)
{
    /* An instance was checked at its definition, where a type parameter
     * is move-only already (8.4). */
    return !L->cb->targs && type_hidden_kind(L->c, decl_get(L->c, L->cb->fn)->file, t);
}

bool managed(Lower *L, TypeId t)
{
    return t && t != TY_ERROR && type_needs_drop(L->c, t) && type_class(L->c, t) == TC_MANAGED
           && !hidden_kind(L, t);
}

/* Whether values of type t are moved, not copied (7.2): owned values,
 * and second-class values that grant mutable access. The latter need no
 * destruction; only definite assignment follows their moves. */
bool tracked(Lower *L, TypeId t)
{
    if (!t || t == TY_ERROR)
        return false;
    if (type_kind(L->c, t) == TY_BORROW && !(type_get(L->c, t)->flags & TYF_MUT))
        return false;
    TypeClass k = type_class(L->c, t);
    /* (A type of another module that hides its kind is owned here, 3.1.) */
    return k == TC_OWNED || type_needs_drop(L->c, t) || (k == TC_SECOND_CLASS && type_grants_mut(L->c, t))
           || type_is_scoped(L->c, t) || hidden_kind(L, t);
}

/* The drop glue of type t (KirDropGlue), made on first use with the glue
 * of its parts; 0 for a type that needs no destruction. */
uint32_t drop_glue(Lower *L, TypeId t, int depth)
{
    Compiler *c = L->c;
    KirProgram *kp = L->kp;
    if (!needs_drop(L, t) || depth > 100)
        return 0;
    uint32_t id;
    if (u32map_get(&kp->drop_by_type, t, &id))
        return id;
    TypeKind tk = type_kind(c, t);
    if (tk == TY_DISTINCT || box_dyn_repr(c, t)) {
        /* A `Box[dyn I]` is destroyed as the `shared dyn I` it is. */
        id = drop_glue(L, tk == TY_DISTINCT ? type_underlying(c, t) : box_dyn_repr(c, t), depth + 1);
        u32map_put(&c->arena, &kp->drop_by_type, t, id);
        return id;
    }
    if (!kp->drops.len)
        vec_push(&c->arena, &kp->drops, ((KirDropGlue){ 0 }));
    InstId inst = 0;
    DeclId md = type_drop(c, t);
    if (md) {
        const Decl *tp = decl_get(c, type_decl(c, t));
        uint32_t np = decl_get(c, md)->nprefix;
        inst = kir_instance(c, kp, md, np ? tp->targs : NULL, np);
    }
    vec_push(&c->arena, &kp->drops, ((KirDropGlue){ t, inst }));
    id = kp->drops.len - 1;
    u32map_put(&c->arena, &kp->drop_by_type, t, id);
    switch (tk) {
    case TY_STRUCT: {
        const Decl *d = decl_get(c, type_decl(c, t));
        for (uint32_t i = 0; i < d->count; i++)
            drop_glue(L, decl_field(c, type_decl(c, t), i)->type, depth + 1);
        break;
    }
    case TY_PAYLOAD: case TY_ENUM: {
        DeclId dd = tk == TY_PAYLOAD ? (DeclId)type_get(c, t)->a : type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        for (uint32_t v = 0; v < d->count; v++) {
            if (tk == TY_PAYLOAD && v != (uint32_t)type_get(c, t)->n)
                continue;
            Variant *var = decl_variant(c, dd, v);
            for (uint32_t i = 0; i < var->field_count; i++)
                drop_glue(L, c->prog->fields.items[var->first_field + i].type, depth + 1);
        }
        break;
    }
    case TY_ARRAY: case TY_OPTIONAL:
        drop_glue(L, type_elem(c, t), depth + 1);
        break;
    case TY_ERRUNION:
        drop_glue(L, type_elem(c, t), depth + 1);
        drop_glue(L, type_err(c, t), depth + 1);
        break;
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            drop_glue(L, type_list(c, t)[i], depth + 1);
        break;
    default:
        break;
    }
    return id;
}

/* Makes local l an owner (KirLocal.owner): with a drop flag when its type
 * needs destruction, and a destruction scheduled at the end of the
 * current scope when `schedule`. */
static void make_owner(Lower *L, LocalId l, bool schedule)
{
    TypeId t = L->b->locals.items[l].type;
    if (!tracked(L, t))
        return;
    L->b->locals.items[l].owner = true;
    if (!needs_drop(L, t))
        return;
    LocalId f = kir_local(L->c, L->b, TY_BOOL, 0, L->b->locals.items[l].span, false);
    L->b->locals.items[f].is_flag = true;
    L->b->locals.items[l].flag = f;
    drop_glue(L, t, 0);
    if (schedule)
        vec_push(KIR_AR(L->c), &L->defers, ((DeferEntry){ .drop = l }));
}

/* A temporary that owns the fresh value it will hold. */
LocalId owning_temp(Lower *L, TypeId t, NodeId at)
{
    LocalId l = kir_local(L->c, L->b, t, 0, span(L, at), false);
    make_owner(L, l, true);
    return l;
}

/* Destroys the value at place p (7.4): through drop flag `flag`, or
 * unconditionally when flag is 0. */
void drop_place(Lower *L, KirPlace p, LocalId flag, Span s)
{
    uint32_t g = drop_glue(L, p.type, 0);
    if (!g)
        return;
    KirStmt st = { .kind = KS_DROP, .place = p, .aux = g, .local = flag, .span = s };
    kir_push(L->c, L->b, L->bb, st);
}

/* Destroys owner l if it holds a value. */
static void drop_local(Lower *L, LocalId l, Span s)
{
    if (L->b->locals.items[l].flag)
        drop_place(L, kir_place_local(L->b, l), L->b->locals.items[l].flag, s);
}

/* ---- Partial moves (7.2) ---- */

/* The type of the part of a value of type t that projection pj reaches,
 * when pj is a field or tuple element of a value that can be taken apart
 * (no `drop` method); else 0. */
static TypeId part_step(Lower *L, TypeId t, const KirProj *pj)
{
    Compiler *c = L->c;
    TypeKind k = type_kind(c, t);
    if (type_drop(c, t))
        return 0;
    if (pj->kind == KP_TUPLE && k == TY_TUPLE && pj->a < type_list_len(c, t))
        return type_list(c, t)[pj->a];
    if (pj->kind != KP_FIELD)
        return 0;
    if (k == TY_STRUCT && pj->a < decl_get(c, type_decl(c, t))->count)
        return decl_field(c, type_decl(c, t), pj->a)->type;
    if (k == TY_PAYLOAD) {
        Variant *var = decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
        if (pj->a < var->field_count)
            return c->prog->fields.items[var->first_field + pj->a].type;
    }
    return 0;
}

/* Whether place p is a part of an owner local that can be moved out on
 * its own (7.2): fields and tuple elements, at any depth, with no `drop`
 * method on the way. */
static bool movable_part(Lower *L, KirPlace p)
{
    if (p.base_kind != KB_LOCAL || !p.nproj
        || !(L->b->locals.items[p.base].owner || L->b->locals.items[p.base].user))
        return false;
    TypeId t = L->b->locals.items[p.base].type;
    for (uint32_t i = 0; i < p.nproj && t; i++)
        t = part_step(L, t, &L->b->projs.items[p.first_proj + i]);
    return t != 0;
}

/* Moves part p of an owner out (movable_part): the owner is then
 * partially moved, and destroyed field by field (finish_parts). */
static KirOperand move_part(Lower *L, KirPlace p)
{
    Compiler *c = L->c;
    uint32_t h = 0;
    u32map_get(&L->part_head, p.base + 1, &h);
    for (uint32_t i = h; i; i = L->b->parts.items[i - 1].next) {
        const KirPart *pt = &L->b->parts.items[i - 1];
        bool covers;
        if (pt->nproj == p.nproj && kir_part_overlaps(L->b, pt, &p, &covers))
            return kir_move(p);
    }
    KirPart np = { .owner = p.base, .first_proj = p.first_proj, .nproj = p.nproj, .type = p.type, .next = h };
    if (needs_drop(L, p.type)) {
        np.flag = kir_local(c, L->b, TY_BOOL, 0, L->b->locals.items[p.base].span, false);
        L->b->locals.items[np.flag].is_flag = true;
        drop_glue(L, p.type, 0);
    }
    vec_push(KIR_AR(c), &L->b->parts, np);
    u32map_put(&c->arena, &L->part_head, p.base + 1, L->b->parts.len);
    return kir_move(p);
}

/* The part of owner q.base whose path is q's, index + 1, or 0; *inside:
 * some part lies strictly inside q. */
static uint32_t part_at(Lower *L, KirPlace q, bool *inside)
{
    uint32_t h = 0, eq = 0;
    *inside = false;
    u32map_get(&L->part_head, q.base + 1, &h);
    for (uint32_t i = h; i; i = L->b->parts.items[i - 1].next) {
        const KirPart *pt = &L->b->parts.items[i - 1];
        bool covers;
        if (kir_part_overlaps(L->b, pt, &q, &covers) && covers) {
            if (pt->nproj == q.nproj)
                eq = i;
            else
                *inside = true;
        }
    }
    return eq;
}

static void push_stmt(Lower *L, KirBlock *blk, KirStmt st)
{
    vec_push(KIR_AR(L->c), &blk->stmts, st);
}

static void push_flag(Lower *L, KirBlock *blk, LocalId f, KirOperand v, Span s)
{
    KirStmt st = { .kind = KS_ASSIGN, .place = kir_place_local(L->b, f), .span = s };
    st.rv = (KirRvalue){ .kind = KR_USE, .type = TY_BOOL, .first_op = kir_operands(L->c, L->b, &v, 1), .nops = 1 };
    push_stmt(L, blk, st);
}

/* Destroys q, a place of a partially moved owner that contains parts,
 * field by field, the last first (7.4): each part through its own drop
 * flag, the rest through `flag` (copied into `scratch`, since a drop
 * clears its flag), or unconditionally when flag is 0. */
static void expand_drop(Lower *L, KirBlock *blk, KirPlace q, LocalId flag, LocalId scratch, Span s, int depth)
{
    Compiler *c = L->c;
    TypeId t = q.type;
    TypeKind k = type_kind(c, t);
    uint32_t n = k == TY_TUPLE ? type_list_len(c, t)
               : k == TY_STRUCT ? decl_get(c, type_decl(c, t))->count
               : k == TY_PAYLOAD ? decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n)->field_count
               : 0;
    for (uint32_t i = n; i-- > 0 && depth < 200;) {
        KirProj pj = { .kind = k == TY_TUPLE ? KP_TUPLE : KP_FIELD, .a = i };
        TypeId ft = part_step(L, t, &pj);
        if (!ft || !needs_drop(L, ft))
            continue;
        KirPlace qi = kir_place_project(c, L->b, q, pj, ft);
        bool inside;
        uint32_t eq = part_at(L, qi, &inside);
        if (eq) {
            LocalId pf = L->b->parts.items[eq - 1].flag;
            push_stmt(L, blk, (KirStmt){ .kind = KS_DROP, .place = qi, .aux = drop_glue(L, ft, 0), .local = pf,
                                         .span = s });
        } else if (inside) {
            expand_drop(L, blk, qi, flag, scratch, s, depth + 1);
            if (k == TY_PAYLOAD
                && c->prog->fields.items[decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n)
                                             ->first_field + i].indirect) {
                /* The box of an indirect field (4.4), its value destroyed
                 * part by part. */
                if (flag)
                    push_flag(L, blk, scratch, kir_copy(kir_place_local(L->b, flag)), s);
                KirStmt st = { .kind = KS_DROP, .place = qi, .aux = drop_glue(L, ft, 0), .local = flag ? scratch : 0,
                               .span = s };
                st.rv.op = KDROP_BOX;
                push_stmt(L, blk, st);
            }
        } else {
            if (flag)
                push_flag(L, blk, scratch, kir_copy(kir_place_local(L->b, flag)), s);
            push_stmt(L, blk, (KirStmt){ .kind = KS_DROP, .place = qi, .aux = drop_glue(L, ft, 0),
                                         .local = flag ? scratch : 0, .span = s });
        }
    }
}

/* Keeps the drop flags of the parts moved out on their own (KirPart) and
 * destroys partially moved owners field by field, after the body is
 * lowered: one pass over its statements. A part's flag is set where its
 * owner's flag is set or cleared (a whole assignment or move), cleared by
 * a move out of the part or a place containing it, and set by an
 * assignment to such a place. */
static void finish_parts(Lower *L)
{
    Compiler *c = L->c;
    KirBody *b = L->b;
    if (!b->parts.len)
        return;
    uint32_t nl = b->locals.len;
    LocalId *flag_owner = arena_alloc(KIR_AR(c), ((size_t)nl + 1) * sizeof *flag_owner);
    for (uint32_t i = 0; i < b->parts.len; i++) {
        LocalId o = b->parts.items[i].owner;
        if (b->locals.items[o].flag)
            flag_owner[b->locals.items[o].flag] = o + 1;
    }
    LocalId scratch = kir_local(c, b, TY_BOOL, 0, b->closing_brace, false);
    b->locals.items[scratch].is_flag = true;
    KirOperand f_false = kir_const(c, b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = 0 });
    KirOperand f_true = kir_const(c, b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = 1 });
    uint32_t scratch_h;
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        KirBlock old = b->blocks.items[bb];
        KirBlock *blk = &b->blocks.items[bb];
        blk->stmts.items = NULL;
        blk->stmts.len = blk->stmts.cap = 0;
        for (uint32_t si = 0; si < old.stmts.len; si++) {
            KirStmt s = old.stmts.items[si];
            if (s.kind == KS_DROP && s.place.base_kind == KB_LOCAL && u32map_get(&L->part_head, s.place.base + 1, &scratch_h)) {
                bool inside;
                uint32_t eq = part_at(L, s.place, &inside);
                if (eq) {
                    s.local = b->parts.items[eq - 1].flag;
                    if (s.local)
                        push_stmt(L, blk, s);
                    continue;
                }
                if (inside) {
                    expand_drop(L, blk, s.place, s.local, scratch, s.span, 0);
                    if (s.local)
                        push_flag(L, blk, s.local, f_false, s.span);
                    continue;
                }
            }
            push_stmt(L, blk, s);
            uint32_t first = s.kind == KS_ASSIGN ? s.rv.first_op : s.first_op;
            uint32_t n = s.kind == KS_ASSIGN ? s.rv.nops : s.kind == KS_DROP ? 0 : s.nops;
            for (uint32_t i = 0; i < n; i++) {
                KirPlace q = b->operands.items[first + i].place;
                if (b->operands.items[first + i].kind != KO_MOVE || q.base_kind != KB_LOCAL || !q.nproj)
                    continue;
                uint32_t h = 0;
                u32map_get(&L->part_head, q.base + 1, &h);
                for (uint32_t j = h; j; j = b->parts.items[j - 1].next) {
                    bool covers;
                    if (b->parts.items[j - 1].flag && kir_part_overlaps(b, &b->parts.items[j - 1], &q, &covers)
                        && covers)
                        push_flag(L, blk, b->parts.items[j - 1].flag, f_false, s.span);
                }
            }
            if (s.kind != KS_ASSIGN || s.place.base_kind != KB_LOCAL)
                continue;
            uint32_t h = 0;
            if (!s.place.nproj && s.place.base < nl && flag_owner[s.place.base]) {
                /* The owner's flag: set or cleared as a whole. */
                u32map_get(&L->part_head, flag_owner[s.place.base], &h);
                for (uint32_t j = h; j; j = b->parts.items[j - 1].next)
                    if (b->parts.items[j - 1].flag)
                        push_flag(L, blk, b->parts.items[j - 1].flag, kir_copy(s.place), s.span);
                continue;
            }
            if (!s.place.nproj)
                continue;
            u32map_get(&L->part_head, s.place.base + 1, &h);
            for (uint32_t j = h; j; j = b->parts.items[j - 1].next) {
                bool covers;
                if (b->parts.items[j - 1].flag && kir_part_overlaps(b, &b->parts.items[j - 1], &s.place, &covers)
                    && covers)
                    push_flag(L, blk, b->parts.items[j - 1].flag, f_true, s.span);
            }
        }
    }
}

/* Operand o of expression e used where its value is consumed: stored in
 * a binding, an aggregate or a result, passed to a `move` parameter. A
 * value that is moved, not copied, then leaves its owner: a whole local
 * or temporary. Moving out of anything else is `move-out-of-place`
 * (7.2): a field or element, a borrowed parameter, a pattern binding. */
static KirPlace consumed_place_impl(Lower *L, NodeId e, KirOperand o, NodeId at, bool require_marker);
static KirPlace consumed_place(Lower *L, NodeId e, KirOperand o, NodeId at);
static KirOperand take_part(Lower *L, KirPlace part, NodeId at);
static KirPlace opt_value(Lower *L, KirPlace v);

static bool is_place_syntax(Lower *L, NodeId e)
{
    if (!e)
        return false;
    while (node(L, e)->kind == N_PAREN)
        e = node(L, e)->a;
    const Node *n = node(L, e);
    if (n->flags & NF_FORWARD)
        return false;
    uint16_t k = n->kind;
    return k == N_NAME || k == N_SELF_VALUE || k == N_MEMBER || k == N_TUPLE_INDEX;
}

static KirOperand own_impl(Lower *L, NodeId e, KirOperand o, bool require_marker)
{
    uint32_t ow;
    if (o.kind == KO_COPY && o.place.base_kind == KB_LOCAL && o.place.nproj
        && L->b->projs.items[o.place.first_proj].kind == KP_DEREF
        && u32map_get(&L->deref_owner, o.place.base + 1, &ow)) {
        /* Through a `&T` name of a consuming loop: out of the local
         * that owns the element (bind_consumed). */
        o.place.base = ow - 1;
        o.place.first_proj++;
        o.place.nproj--;
    }
    if (o.kind == KO_COPY && o.place.base_kind == KB_LOCAL && !o.place.nproj
        && L->b->locals.items[o.place.base].mut_closure)
        return kir_move(o.place);
    if (o.kind == KO_COPY && managed(L, o.type)) {
        /* A managed value is copied by retaining it (7.1): a temporary
         * holding a fresh value moves it on; any other place is copied
         * into a temporary that owns the new reference. A copy of a whole
         * user local or parameter is a last-use candidate (KRF_LASTUSE),
         * a move when the local is dead after it (7.2, kir_analyze). */
        KirPlace p = o.place;
        const KirLocal *lc = p.base_kind == KB_LOCAL ? &L->b->locals.items[p.base] : NULL;
        if (lc && !p.nproj && lc->owner && !lc->user && !lc->is_param)
            return kir_move(p);
        LocalId t = owning_temp(L, o.type, e);
        KirRvalue rv = rv_use(L, o);
        rv.flags |= KRF_RETAIN;
        if (lc && !p.nproj && lc->owner && lc->user && !(L->cb->node_flags[e] & NODE_KEEP_OWNER)
            && !(memcheck_flags(L->c, L->cb, e) & MC_KEEP))
            rv.flags |= KRF_LASTUSE;
        assign(L, kir_place_local(L->b, t), rv, span(L, e));
        return kir_move(kir_place_local(L->b, t));
    }
    /* Forwarding lends a reference in a call or scoped constructor.
     * Its parent must resume when the derived reservation ends. */
    if (o.kind != KO_COPY || !tracked(L, o.type)
        || (type_kind(L->c, o.type) == TY_BORROW && (L->cb->node_flags[e] & NODE_KEEP_OWNER)))
        return o;
    KirPlace p = o.place;
    if (p.base_kind == KB_LOCAL && p.nproj == 0 && L->b->locals.items[p.base].owner) {
        if (require_marker && is_place_syntax(L, e) && L->b->locals.items[p.base].user && !type_is_scoped(L->c, o.type)) {
            Span sp = ast_span(L->ast, e);
            if (sp.file < L->c->files.len && !L->c->files.items[sp.file]->generated) {
                diag_at(L->c, L->ast, e, "missing-move-marker",
                        "a value of type `%s` is not copied implicitly; write `move` to move it",
                        type_name(L->c, o.type));
            }
        }
        return kir_move(p);
    }
    NodeId ux = e;
    while (node(L, ux)->kind == N_PAREN)
        ux = node(L, ux)->a;
    if (node(L, ux)->kind == N_UNWRAP && p.nproj
        && L->b->projs.items[p.first_proj + p.nproj - 1].kind == KP_OPT_VALUE) {
        /* `a!` used by value uses a by value, as `??` does (5.5, 7.2):
         * the optional, already tested, moves into a temporary whose
         * value moves on. So does a chain link `a?` whose payload a
         * `move self` method consumes (`lg.at(.Info)?.field(k, v)`,
         * std.md 10): on the null path nothing is moved. */
        KirPlace whole = p;
        whole.nproj--;
        whole.type = type_optional(L->c, p.type);
        KirPlace v = consumed_place_impl(L, node(L, ux)->a, kir_copy(whole), ux, require_marker);
        return own(L, ux, take_part(L, opt_value(L, v), ux));
    }
    NodeId nx = e;
    while (node(L, nx)->kind == N_PAREN)
        nx = node(L, nx)->a;
    if (e != L->mv_store_rhs && node(L, nx)->kind == N_NAME && L->cb->node_res[nx].kind == RES_LOCAL
        && L->cb->locals.items[L->cb->node_res[nx].id].kind == LK_MUT_PARAM
        && type_is_mut_view(L->c, o.type)) {
        /* A `mut` parameter of a mutable-view type is the caller's binding,
         * lent: its value is never moved out, only advanced in place with
         * a value derived from it (`s = s.split_at(1).1`, 7.5, 7.2). */
        diag_at(L->c, L->ast, e, "move-out-of-place",
                "a value of type `%s` is not copied implicitly, and cannot be moved out of a `mut` "
                "parameter, which is the caller's binding; assign the parameter a part of itself instead",
                type_name(L->c, o.type));
        return o;
    }
    if (!needs_drop(L, o.type) && type_class(L->c, o.type) == TC_SECOND_CLASS) {
        /* A value that grants mutable access, read out of a parameter, a
         * field or an element: lent again, like a reborrow, so the place
         * it came from is unusable while the copy is live (3.1, 7.5). */
        LocalId t = temp(L, o.type, e);
        assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, e));
        return kir_move(kir_place_local(L->b, t));
    }
    NodeId x = e;
    while (node(L, x)->kind == N_PAREN)
        x = node(L, x)->a;
    if (node(L, x)->kind == N_NAME && L->cb->node_res[x].kind == RES_LOCAL && L->captured
        && L->captured[L->cb->node_res[x].id]) {
        /* A capture: a `fn` literal borrows it, and a `shared fn` holds
         * it for every call (5.11). */
        diag_at(L->c, L->ast, e, "move-out-of-place",
                "a value of type `%s` is not copied implicitly, and cannot be moved out of a variable a "
                "function literal captures, which every call reads; clone it",
                type_name(L->c, o.type));
        return o;
    }
    if (movable_part(L, p)) {
        if (require_marker && is_place_syntax(L, e) && p.base_kind == KB_LOCAL && L->b->locals.items[p.base].user && !type_is_scoped(L->c, o.type)) {
            Span sp = ast_span(L->ast, e);
            if (sp.file < L->c->files.len && !L->c->files.items[sp.file]->generated) {
                diag_at(L->c, L->ast, e, "missing-move-marker",
                        "a value of type `%s` is not copied implicitly; write `move` to move it",
                        type_name(L->c, o.type));
            }
        }
        return move_part(L, p);     /* a field or tuple element of an owner (7.2) */
    }
    for (int guard = 0; guard < 100000; guard++) {
        const Node *xn = node(L, x);
        if (xn->kind == N_PAREN || xn->kind == N_TUPLE_INDEX
            || (xn->kind == N_MEMBER && L->cb->node_res[x].kind == RES_FIELD))
            x = xn->a;
        else
            break;
    }
    if (node(L, x)->kind == N_NAME && L->cb->node_res[x].kind == RES_LOCAL
        && loop_elem_local(&L->cb->locals.items[L->cb->node_res[x].id])) {
        /* A name of a loop over a place, or a part of it (6.5). */
        diag_at(L->c, L->ast, e, "move-out-of-place",
                "a value of type `%s` is not copied implicitly, and cannot be moved out of the variable of a "
                "loop over a place, which borrows its element%s",
                type_name(L->c, o.type),
                for_move_hint(L->c, L->ast, L->cb->locals.items[L->cb->node_res[x].id].lent_by));
        return o;
    }
    if (type_kind(L->c, o.type) == TY_PARAM && L->b && L->b->fn &&
        decl_get(L->c, L->b->fn)->owner == L->c->prog->map_decl &&
        !strcmp(sym_text(&L->c->names, decl_get(L->c, L->b->fn)->name), "get"))
        return o;
    diag_at(L->c, L->ast, e, "move-out-of-place",
            "a value of type `%s` is not copied implicitly, and can be moved only out of a local binding, "
            "a temporary or a field of one, not out of an element, a borrowed value or a part of a value "
            "with a `drop` method",
            type_name(L->c, o.type));
    return o;
}

KirOperand own(Lower *L, NodeId e, KirOperand o) { return own_impl(L, e, o, true); }
KirOperand own_implicit(Lower *L, NodeId e, KirOperand o) { return own_impl(L, e, o, false); }

/* Assigns an rvalue to a new temporary and returns a copy of it. A fresh
 * value of a type that is moved (anything but a copy of a place) makes
 * the temporary its owner, destroyed at the end of the statement unless
 * it is moved on (5.1). */
KirOperand to_temp(Lower *L, KirRvalue rv, NodeId at)
{
    bool copy = rv.kind == KR_USE && rv.nops == 1 && L->b->operands.items[rv.first_op].kind == KO_COPY;
    LocalId t = !copy && tracked(L, rv.type) ? owning_temp(L, rv.type, at) : temp(L, rv.type, at);
    assign(L, kir_place_local(L->b, t), rv, span(L, at));
    return kir_copy(kir_place_local(L->b, t));
}

/* The temporary receiving a call's result, or an `if` or `match`
 * expression's value. */
LocalId result_temp(Lower *L, TypeId t, NodeId at)
{
    return tracked(L, t) ? owning_temp(L, t, at) : temp(L, t, at);
}

void terminate(Lower *L, KirTerm t)
{
    kir_terminate(L->b, L->bb, t);
}

void go(Lower *L, BlockId target, Span s)
{
    terminate(L, (KirTerm){ .kind = KT_GOTO, .target = target, .span = s });
}

void branch(Lower *L, KirOperand cond, BlockId yes, BlockId no, Span s)
{
    KirTerm t = { .kind = KT_BRANCH, .target = yes, .other = no, .span = s };
    t.first_op = kir_operands(L->c, L->b, &cond, 1);
    t.nops = 1;
    terminate(L, t);
}

BlockId lower_new_block(Lower *L)
{
    return kir_block(L->c, L->b);
}

/* After a jump: code that follows is unreachable and goes to a fresh
 * block. */
void dead_block(Lower *L)
{
    L->bb = lower_new_block(L);
}

KirOperand usize_const(Lower *L, uint64_t v)
{
    return kir_const(L->c, L->b, TY_I64, (ConstValue){ .kind = CV_INT, .mag = v });
}

KirOperand bool_const(Lower *L, bool v)
{
    return kir_const(L->c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = v });
}

/* Panics with `kind` and message `msg` at span s unless cond holds: a
 * failed contract, assertion or refinement (14.2-14.4). */
static void fail_unless(Lower *L, KirOperand cond, const char *kind, const char *msg, Span s)
{
    Compiler *c = L->c;
    BlockId bad = lower_new_block(L), good = lower_new_block(L);
    branch(L, cond, good, bad, s);
    L->bb = bad;
    ConstValue mv = { .kind = CV_STR };
    mv.str = intern(&c->names, msg, strlen(msg));
    KirOperand mo = kir_const(c, L->b, TY_STR, mv);
    KirStmt st = { .kind = KS_PANIC, .span = s };
    st.format = intern(&c->names, kind, strlen(kind));
    st.first_op = kir_operands(c, L->b, &mo, 1);
    st.nops = 1;
    kir_push(c, L->b, L->bb, st);
    terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
    L->bb = good;
}

static void guard_cond(Lower *L, KirOperand cond, Span sp, BlockId reject_bb)
{
    if (reject_bb) {
        BlockId good = lower_new_block(L);
        branch(L, cond, good, reject_bb, sp);
        L->bb = good;
    } else {
        fail_unless(L, cond, "invalid-argument", "refinement predicate violated", sp);
    }
}

static KirOperand int_const_128(Lower *L, TypeId ty, __int128 v)
{
    ConstValue cv = { .kind = CV_INT };
    if (v < 0) {
        cv.neg = true;
        cv.mag = (unsigned __int128)(-(v + 1)) + 1;
    } else {
        cv.mag = (unsigned __int128)v;
    }
    return kir_const(L->c, L->b, ty, cv);
}

static KirOperand cmp_ops(Lower *L, uint16_t op, KirOperand a, KirOperand b, Span sp)
{
    Compiler *c = L->c;
    KirOperand ops[2] = { a, b };
    KirRvalue rv = { .kind = KR_BINARY, .op = op, .type = TY_BOOL,
                     .first_op = kir_operands(c, L->b, ops, 2), .nops = 2 };
    LocalId dst = kir_local(c, L->b, TY_BOOL, 0, sp, false);
    assign(L, kir_place_local(L->b, dst), rv, sp);
    return kir_copy(kir_place_local(L->b, dst));
}

static void lower_interval_guard(Lower *L, KirOperand val, IntegerInterval iv, Span sp, BlockId reject_bb)
{
    Compiler *c = L->c;
    TypeId ty = iv.base;
    if (ty == TY_NONE || ty == TY_STR)
        ty = TY_I64;
    if (val.type != ty) {
        KirRvalue cv = { .kind = KR_CAST, .type = ty,
                         .first_op = kir_operands(c, L->b, &val, 1), .nops = 1 };
        LocalId dst = kir_local(c, L->b, ty, 0, sp, false);
        assign(L, kir_place_local(L->b, dst), cv, sp);
        val = kir_copy(kir_place_local(L->b, dst));
    }
    IntegerInterval dom = ii_domain(c, ty);
    if (iv.lo > dom.lo)
        guard_cond(L, cmp_ops(L, BOP_GE, val, int_const_128(L, ty, iv.lo), sp), sp, reject_bb);
    if (iv.hi < dom.hi)
        guard_cond(L, cmp_ops(L, BOP_LE, val, int_const_128(L, ty, iv.hi), sp), sp, reject_bb);
    if (iv.nonzero)
        guard_cond(L, cmp_ops(L, BOP_NE, val, int_const_128(L, ty, 0), sp), sp, reject_bb);
    if (iv.mask != 0) {
        KirOperand mask_op = int_const_128(L, ty, (__int128)iv.mask);
        KirOperand ops[2] = { val, mask_op };
        KirRvalue rv = { .kind = KR_BINARY, .op = BOP_BIT_AND, .type = ty,
                         .first_op = kir_operands(c, L->b, ops, 2), .nops = 2 };
        LocalId dst = kir_local(c, L->b, ty, 0, sp, false);
        assign(L, kir_place_local(L->b, dst), rv, sp);
        KirOperand masked = kir_copy(kir_place_local(L->b, dst));
        guard_cond(L, cmp_ops(L, BOP_EQ, masked, int_const_128(L, ty, 0), sp), sp, reject_bb);
    }
}

void lower_refinement_guard(Lower *L, KirOperand val, DeclId d, Span sp, BlockId reject_bb)
{
    Compiler *c = L->c;
    if (!d)
        return;
    Decl *dp = decl_get(c, d);
    if (!dp->is_refinement)
        return;
    if (type_kind(c, dp->type) == TY_SLICE && dp->refinement.base == TY_I64) {
        KirRvalue rv = { .kind = KR_LEN, .type = TY_I64,
                         .first_op = kir_operands(c, L->b, &val, 1), .nops = 1 };
        LocalId len_l = kir_local(c, L->b, TY_I64, 0, sp, false);
        assign(L, kir_place_local(L->b, len_l), rv, sp);
        lower_interval_guard(L, kir_copy(kir_place_local(L->b, len_l)), dp->refinement, sp, reject_bb);
        return;
    }
    if (dp->refinement.base == TY_STR) {
        KirRvalue rv = { .kind = KR_LEN, .type = TY_I64,
                         .first_op = kir_operands(c, L->b, &val, 1), .nops = 1 };
        LocalId len_l = kir_local(c, L->b, TY_I64, 0, sp, false);
        assign(L, kir_place_local(L->b, len_l), rv, sp);
        lower_interval_guard(L, kir_copy(kir_place_local(L->b, len_l)), dp->refinement, sp, reject_bb);
        return;
    }
    if (dp->refinement.base != TY_NONE) {
        lower_interval_guard(L, val, dp->refinement, sp, reject_bb);
        return;
    }
    if (dp->record_rules.len > 0) {
        TypeId st_ty = type_underlying(c, dp->type);
        KirPlace base;
        if (val.kind == KO_COPY || val.kind == KO_MOVE) {
            base = val.place;
        } else {
            LocalId tmp = kir_local(c, L->b, val.type, 0, sp, false);
            assign(L, kir_place_local(L->b, tmp), rv_use(L, val), sp);
            base = kir_place_local(L->b, tmp);
        }
        base.type = st_ty;
        RecordRules rules = dp->record_rules;
        for (uint32_t k = 0; k < rules.len; k++) {
            RecordRule r = c->prog->record_rules.items[rules.start + k];
            if (r.lhs == UINT32_MAX)
                continue;
            KirPlace lp = kir_place_project(c, L->b, base, (KirProj){ .kind = KP_FIELD, .a = r.lhs }, r.field_ty);
            KirOperand lo = kir_copy(lp);
            TypeId cmp_ty = type_underlying(c, r.field_ty);
            if (lo.type != cmp_ty) {
                KirRvalue cv = { .kind = KR_CAST, .type = cmp_ty,
                                 .first_op = kir_operands(c, L->b, &lo, 1), .nops = 1 };
                LocalId dst = kir_local(c, L->b, cmp_ty, 0, sp, false);
                assign(L, kir_place_local(L->b, dst), cv, sp);
                lo = kir_copy(kir_place_local(L->b, dst));
            }
            KirOperand ro;
            if (r.rhs == UINT32_MAX) {
                ro = int_const_128(L, cmp_ty, r.constant);
            } else if (r.len_kind == 2) {
                KirPlace sp_f = kir_place_project(c, L->b, base, (KirProj){ .kind = KP_FIELD, .a = r.rhs }, TY_STR);
                KirOperand so = kir_copy(sp_f);
                KirRvalue rv = { .kind = KR_LEN, .type = TY_I64,
                                 .first_op = kir_operands(c, L->b, &so, 1), .nops = 1 };
                LocalId len_l = kir_local(c, L->b, TY_I64, 0, sp, false);
                assign(L, kir_place_local(L->b, len_l), rv, sp);
                ro = kir_copy(kir_place_local(L->b, len_l));
            } else {
                KirPlace rp = kir_place_project(c, L->b, base, (KirProj){ .kind = KP_FIELD, .a = r.rhs }, r.field_ty);
                ro = kir_copy(rp);
                if (ro.type != cmp_ty) {
                    KirRvalue cv = { .kind = KR_CAST, .type = cmp_ty,
                                     .first_op = kir_operands(c, L->b, &ro, 1), .nops = 1 };
                    LocalId dst = kir_local(c, L->b, cmp_ty, 0, sp, false);
                    assign(L, kir_place_local(L->b, dst), cv, sp);
                    ro = kir_copy(kir_place_local(L->b, dst));
                }
            }
            guard_cond(L, cmp_ops(L, r.op, lo, ro, sp), sp, reject_bb);
        }
    }
}

static void lower_param_pred_clause(Lower *L, const CheckedBody *cb, uint32_t from, uint32_t cur_i,
                                    KirOperand self_val, NodeId pred, Span sp)
{
    Compiler *c = L->c;
    if (!pred) return;
    const Node *e = node(L, ast_unparen(L->ast, pred));
    if (e->kind != N_BINARY) return;
    if (e->op == BOP_AND) {
        lower_param_pred_clause(L, cb, from, cur_i, self_val, e->a, sp);
        lower_param_pred_clause(L, cb, from, cur_i, self_val, e->b, sp);
        return;
    }
    TypeId self_ty = cb->locals.items[cur_i].type;
    if (type_kind(c, self_ty) == TY_SLICE) {
        IntegerInterval bounds;
        IntegerInterval sdom = ii_domain(c, TY_I64);
        sdom.lo = 0;
        if (predicate_bounds(c, L->ast, pred, sdom, 0, 1, &bounds)) {
            KirRvalue rv = { .kind = KR_LEN, .type = TY_I64,
                             .first_op = kir_operands(c, L->b, &self_val, 1), .nops = 1 };
            LocalId len_l = kir_local(c, L->b, TY_I64, 0, sp, false);
            assign(L, kir_place_local(L->b, len_l), rv, sp);
            lower_interval_guard(L, kir_copy(kir_place_local(L->b, len_l)), bounds, sp, 0);
            return;
        }
        if (e->op == BOP_EQ) {
            Sym ls = contract_method_len(c, L->ast, e->a, "len");
            Sym rs = contract_method_len(c, L->ast, e->b, "len");
            Sym self_sym = intern(&c->names, "self", 4);
            if (ls && rs && (ls == self_sym || rs == self_sym)) {
                Sym other = (ls == self_sym) ? rs : ls;
                for (uint32_t j = from; j < cur_i; j++) {
                    if (cb->locals.items[j].name == other) {
                        KirOperand o_val = kir_copy(kir_place_local(L->b, L->lmap[j]));
                        KirRvalue rv1 = { .kind = KR_LEN, .type = TY_I64,
                                          .first_op = kir_operands(c, L->b, &self_val, 1), .nops = 1 };
                        LocalId l1 = kir_local(c, L->b, TY_I64, 0, sp, false);
                        assign(L, kir_place_local(L->b, l1), rv1, sp);
                        KirRvalue rv2 = { .kind = KR_LEN, .type = TY_I64,
                                          .first_op = kir_operands(c, L->b, &o_val, 1), .nops = 1 };
                        LocalId l2 = kir_local(c, L->b, TY_I64, 0, sp, false);
                        assign(L, kir_place_local(L->b, l2), rv2, sp);
                        guard_cond(L, cmp_ops(L, BOP_EQ, kir_copy(kir_place_local(L->b, l1)),
                                              kir_copy(kir_place_local(L->b, l2)), sp), sp, 0);
                        return;
                    }
                }
            }
        }
        return;
    }
    TypeId u = type_underlying(c, self_ty);
    IntegerInterval dom = ii_domain(c, u);
    if (dom.base != TY_NONE) {
        IntegerInterval bounds;
        if (predicate_bounds(c, L->ast, pred, dom, 0, 0, &bounds)) {
            lower_interval_guard(L, self_val, bounds, sp, 0);
            return;
        }
        /* Scalar pair `self op earlier` or `earlier op self`. */
        const Node *a = node(L, ast_unparen(L->ast, e->a));
        const Node *b = node(L, ast_unparen(L->ast, e->b));
        bool a_self = (a->kind == N_SELF_VALUE || (a->kind == N_NAME && !strcmp(sym_text(&c->names, a->a), "self")));
        bool b_self = (b->kind == N_SELF_VALUE || (b->kind == N_NAME && !strcmp(sym_text(&c->names, b->a), "self")));
        if ((a_self != b_self) && ((a_self && b->kind == N_NAME) || (b_self && a->kind == N_NAME))) {
            Sym other = a_self ? b->a : a->a;
            uint16_t op = a_self ? e->op : swap_comparison(e->op);
            for (uint32_t j = from; j < cur_i; j++) {
                if (cb->locals.items[j].name == other) {
                    KirOperand o_val = kir_copy(kir_place_local(L->b, L->lmap[j]));
                    guard_cond(L, cmp_ops(L, op, self_val, o_val, sp), sp, 0);
                    return;
                }
            }
        }
        /* Index contract: `self [+ N] < earlier.len()`, `self <= earlier.len()`, `earlier.len() > self`. */
        NodeId lhs_id = e->a, rhs_id = e->b;
        uint16_t op = e->op;
        if (contract_method_len(c, L->ast, lhs_id, "len")) {
            lhs_id = e->b; rhs_id = e->a; op = swap_comparison(op);
        }
        Sym recv = contract_method_len(c, L->ast, rhs_id, "len");
        if (recv && (op == BOP_LT || op == BOP_LE)) {
            for (uint32_t j = from; j < cur_i; j++) {
                if (cb->locals.items[j].name == recv && type_kind(c, cb->locals.items[j].type) == TY_SLICE) {
                    KirOperand o_val = kir_copy(kir_place_local(L->b, L->lmap[j]));
                    KirRvalue rv = { .kind = KR_LEN, .type = TY_I64,
                                     .first_op = kir_operands(c, L->b, &o_val, 1), .nops = 1 };
                    LocalId len_l = kir_local(c, L->b, TY_I64, 0, sp, false);
                    assign(L, kir_place_local(L->b, len_l), rv, sp);
                    KirOperand lhs_v = self_val;
                    const Node *ln = node(L, ast_unparen(L->ast, lhs_id));
                    __int128 off = 0;
                    if (ln->kind == N_BINARY && ln->op == BOP_ADD && flow_literal(c, L->ast, ln->b, &off) && off > 0) {
                        KirOperand off_op = int_const_128(L, TY_I64, off);
                        KirOperand ops[2] = { self_val, off_op };
                        KirRvalue add_rv = { .kind = KR_BINARY, .op = BOP_ADD_WRAP, .type = TY_I64,
                                             .first_op = kir_operands(c, L->b, ops, 2), .nops = 2 };
                        LocalId sum_l = kir_local(c, L->b, TY_I64, 0, sp, false);
                        assign(L, kir_place_local(L->b, sum_l), add_rv, sp);
                        lhs_v = kir_copy(kir_place_local(L->b, sum_l));
                    }
                    guard_cond(L, cmp_ops(L, op, lhs_v, kir_copy(kir_place_local(L->b, len_l)), sp), sp, 0);
                    return;
                }
            }
        }
    }
}

static void lower_param_refinements(Lower *L, const CheckedBody *cb, uint32_t from, uint32_t to, bool is_closure)
{
    Compiler *c = L->c;
    if (!c->prog->has_refinements)
        return;
    uint32_t file = decl_get(c, cb->fn)->file;
    for (uint32_t i = from; i < to; i++) {
        const LocalInfo *li = &cb->locals.items[i];
        if ((!li->is_param && !is_closure) || li->kind == LK_MUT_PARAM || li->is_out_param)
            continue;
        if (!li->node)
            continue;
        const Node *pn = node(L, li->node);
        Span sp = ast_span(L->ast, li->node);
        KirOperand val = kir_copy(kir_place_local(L->b, L->lmap[i]));
        DeclId rd = 0;
        if ((pn->kind == N_PARAM || pn->kind == N_FN_PARAM) && pn->b)
            rd = refinement_type_decl(c, file, pn->b);
        if (!rd && type_kind(c, li->type) == TY_DISTINCT && decl_get(c, type_decl(c, li->type))->is_refinement)
            rd = type_decl(c, li->type);
        if (rd)
            lower_refinement_guard(L, val, rd, sp, 0);
        if (pn->kind == N_PARAM && pn->c)
            lower_param_pred_clause(L, cb, from, i, val, pn->c, sp);
    }
}

/* ---- Constants ---------------------------------------------------------------- */

static bool is_simd(Lower *L, TypeId t)
{
    TypeKind k = type_kind(L->c, type_underlying(L->c, t));
    return k == TY_VECTOR || k == TY_MATRIX || k == TY_COMPLEX;
}

KirOperand const_operand(Lower *L, TypeId t, ConstValue v, NodeId at, int depth)
{
    Compiler *c = L->c;
    /* Vectors, matrices and complex numbers are emitted whole. */
    if (v.kind != CV_AGGREGATE || depth > 100 || is_simd(L, t) || type_kind(c, t) == TY_OPTIONAL
        || type_kind(c, t) == TY_VOID)
        return kir_const(c, L->b, t, v);
    TypeId u = type_underlying(c, t);
    uint32_t n = v.nelems;
    KirOperand *ops = arena_alloc(KIR_AR(c), (n + 1) * sizeof *ops);
    uint16_t op = 0;
    for (uint32_t i = 0; i < n; i++) {
        TypeId et;
        switch (type_kind(c, u)) {
        case TY_ARRAY: et = type_elem(c, u); break;
        case TY_TUPLE: et = type_list(c, u)[i]; break;
        case TY_STRUCT: et = decl_field(c, type_decl(c, u), i)->type; break;
        case TY_ENUM: {
            Variant *var = decl_variant(c, type_decl(c, u), (uint32_t)v.mag);
            et = c->prog->fields.items[var->first_field + i].type;
            break;
        }
        case TY_PAYLOAD: {
            /* A variant literal where its payload type is expected (3.3). */
            Variant *var = decl_variant(c, (DeclId)type_get(c, u)->a, (uint32_t)type_get(c, u)->n);
            et = c->prog->fields.items[var->first_field + i].type;
            break;
        }
        default: et = TY_ERROR; break;
        }
        ops[i] = own(L, at, const_operand(L, et, v.elems[i], at, depth + 1));
    }
    if (type_kind(c, u) == TY_ENUM)
        op = (uint16_t)v.mag;
    KirRvalue rv = rv_ops(L, KR_AGGREGATE, t, ops, n);
    rv.op = op;
    return to_temp(L, rv, at);
}

/* ---- Places -------------------------------------------------------------------- */

static KirOperand lower_closure(Lower *L, NodeId e);
static void lower_parallel(Lower *L, NodeId s);
static void blk_leave(Lower *L, uint32_t code, NodeId at);
static void lower_stmt(Lower *L, NodeId s);
void lower_block(Lower *L, NodeId block);
static void run_defers(Lower *L, uint32_t from, DeferMode mode, NodeId at);
static void flush_temps(Lower *L, uint32_t mark, NodeId at);

/* The parts of a value of type t (7.5) are t itself, its fields, and the
 * elements of its tuples, arrays and optionals, at any depth; not what a
 * slice, view or reference refers to. A part may be of any type when t
 * has a type parameter, `dyn` or function value as a part, or an owned or
 * managed one (a List's elements, a `shared`'s object): its parts are not
 * known. Nothing here builds a type's set of parts, which would be O(k)
 * for a view struct nested k deep and O(n^2) in all (N12): whether the
 * parts are known is memoized per type, and whether U can be a part of t
 * per (U, t), each walk visiting a type once (iteratively, since nesting
 * may be deep). */
enum { PK_LEAF, PK_INNER, PK_ANY };

typedef struct PartFrame {
    TypeId t;
    uint32_t i, n;
    bool val;
} PartFrame;

/* Read parameters use value convention except `self` on a method that returns
 * a scoped type (7.10), which must preserve the receiver's address even for
 * `Plain` structs so returned references never point at a callee stack copy. */
bool lower_param_by_ref(Compiler *c, DeclId d, uint32_t i)
{
    if (!d || i != 0)
        return false;
    const Decl *dp = decl_get(c, d);
    if (dp->kind != DK_FN || dp->count == 0 || !decl_param(c, d, 0)->is_self
        || decl_param(c, d, 0)->mode != PM_BORROW)
        return false;
    TypeId ft = dp->type;
    if (!ft || type_kind(c, ft) != TY_FN)
        return false;
    return type_is_scoped(c, type_fn_ret(c, ft));
}

bool lower_fn_type_by_ref(Compiler *c, TypeId ft, uint32_t i)
{
    (void)c;
    (void)ft;
    (void)i;
    return false;
}

/* The place of a checker local. */
KirPlace local_place(Lower *L, uint32_t l)
{
    if (L->captured && L->captured[l])
        return L->capture[l];
    const LocalInfo *li = &L->cb->locals.items[l];
    KirPlace p = kir_place_local(L->b, L->lmap[l]);
    if (li->kind == LK_MUT_PARAM || li->kind == LK_ELEM_REF || li->kind == LK_ELEM_VIEW
        || L->b->locals.items[L->lmap[l]].by_ref)
        p = kir_place_project(L->c, L->b, p, (KirProj){ .kind = KP_DEREF }, li->type);
    return p;
}

/* A place holding the value of e: e's own place, or a temporary. */
KirPlace place_of(Lower *L, NodeId e)
{
    KirPlace p;
    if (lower_place(L, e, &p))
        return p;
    KirOperand o = lower_expr(L, e);
    if (o.kind == KO_COPY || o.kind == KO_MOVE)
        return o.place;
    LocalId t = temp(L, o.type, e);
    assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, e));
    return kir_place_local(L->b, t);
}

/* For a place p of a std container that converts to a slice (a List,
 * or a StringBuilder as bytes; std_seq_elem): a temporary slice (`[]mut
 * T` when mut) of its elements, from the fields `buf` and `size` of the
 * List (DESIGN.md 5.6). Any other place is p itself. */
static KirPlace seq_place_how(Lower *L, KirPlace p, bool mut, bool lend, NodeId at);

KirPlace seq_place(Lower *L, KirPlace p, bool mut, NodeId at)
{
    return seq_place_how(L, p, mut, false, at);
}

/* `lend`: the slice lends the elements as a whole (a `[]mut T` argument
 * or slice expression), which cgen checks as a write of the container's
 * place (KRF_MUT, emit_stmt_access); an index takes one element. */
static KirPlace seq_place_how(Lower *L, KirPlace p, bool mut, bool lend, NodeId at)
{
    Compiler *c = L->c;
    if (type_underlying(c, p.type) == TY_STR) {
        /* The storage view used after mapping scalar positions to bytes (5.7). */
        KirOperand o = kir_copy(p);
        KirRvalue rv = rv_ops(L, KR_BUF, type_slice(c, TY_U8, false), &o, 1);
        rv.op = KB_STR_BYTES;
        return to_temp(L, rv, at).place;
    }
    bool sb;
    /* A distinct type over a List is its List (3.3). */
    TypeId pt = type_underlying(c, p.type);
    TypeId et = std_seq_elem(c, pt, &sb);
    if (!et)
        return p;
    if (sb) {
        pt = decl_field(c, type_decl(c, pt), 0)->type;
        p = kir_place_project(c, L->b, p, (KirProj){ .kind = KP_FIELD, .a = 0 }, pt);
    }
    DeclId ld = type_decl(c, pt);
    KirOperand ops[2] = {
        kir_copy(kir_place_project(c, L->b, p, (KirProj){ .kind = KP_FIELD, .a = 0 }, decl_field(c, ld, 0)->type)),
        kir_copy(kir_place_project(c, L->b, p, (KirProj){ .kind = KP_FIELD, .a = 1 }, TY_I64)),
    };
    KirRvalue rv = rv_ops(L, KR_BUF, type_slice(c, et, mut), ops, 2);
    rv.op = KB_SLICE;
    if (mut && lend)
        rv.flags |= KRF_MUT;
    return to_temp(L, rv, at).place;
}

KirOperand len_of(Lower *L, KirPlace p, NodeId at)
{
    Compiler *c = L->c;
    p = seq_place(L, p, false, at);
    TypeId t = type_underlying(c, p.type);
    if (type_kind(c, t) == TY_ARRAY || type_kind(c, t) == TY_VECTOR)
        return usize_const(L, type_get(c, t)->n);
    if (type_kind(c, t) == TY_MATRIX)
        return usize_const(L, type_get(c, t)->n >> 8);
    KirOperand o = kir_copy(p);
    return to_temp(L, rv_ops(L, KR_LEN, TY_I64, &o, 1), at);
}

/* j + 1 for the end of an inclusive slice `i..=j`: j == usize max lies past
 * the end of any sequence, so it traps `index-out-of-bounds` before the
 * add could overflow (5.7; AC9). */
static KirOperand inclusive_end(Lower *L, KirOperand j, NodeId at)
{
    KirOperand ops[2] = { j, usize_const(L, (uint64_t)INT64_MAX) };
    KirStmt st = { .kind = KS_CHECK_BOUNDS, .span = span(L, at) };
    st.first_op = kir_operands(L->c, L->b, ops, 2);
    st.nops = 2;
    kir_push(L->c, L->b, L->bb, st);
    return arith(L, BOP_ADD, TY_I64, j, usize_const(L, 1), at);
}

/* Evaluates an index into a usize temporary, and checks it. */
static KirPlace index_place(Lower *L, KirPlace base, NodeId idx, NodeId at, bool mut)
{
    Compiler *c = L->c;
    base = seq_place(L, base, mut, at);
    uint32_t known = 0;
    LocalId il;
    if (L->reloc_mode == 2 && u32map_get(&L->reloc, idx, &known)) {
        il = known;         /* located again with the index fixed at the call (7.3) */
    } else {
        KirOperand i = value(L, idx);
        il = temp(L, TY_I64, idx);
        assign(L, kir_place_local(L->b, il), rv_use(L, i), span(L, idx));
        if (L->reloc_mode == 1)
            u32map_put(&L->c->arena, &L->reloc, idx, il);
    }
    KirOperand ops[2] = { kir_copy(kir_place_local(L->b, il)), len_of(L, base, at) };
    KirStmt st = { .kind = KS_CHECK_BOUNDS, .span = span(L, at) };
    st.first_op = kir_operands(c, L->b, ops, 2);
    st.nops = 2;
    kir_push(c, L->b, L->bb, st);
    TypeId bt = type_underlying(c, base.type);
    TypeId et = type_elem(c, bt);
    if (type_kind(c, bt) == TY_MATRIX)      /* a column */
        et = type_vector(c, et, (uint32_t)(type_get(c, bt)->n & 0xFF));
    return kir_place_project(c, L->b, base, (KirProj){ .kind = KP_INDEX, .a = il }, et);
}

/* Lane (or complex part) i of place p, of scalar type t. */
static KirPlace lane_place(Lower *L, KirPlace p, uint32_t i, TypeId t)
{
    return kir_place_project(L->c, L->b, p, (KirProj){ .kind = KP_LANE, .a = i }, t);
}

/* ---- N-dimensional views (3.6, 5.7) --------------------------------------------- */


static KirOperand view_op(Lower *L, KirViewOp op, TypeId t, const KirOperand *ops, uint32_t n, uint32_t aux,
                          NodeId at)
{
    KirRvalue rv = rv_ops(L, KR_VIEW, t, ops, n);
    rv.op = (uint16_t)op;
    rv.aux = aux;
    return to_temp(L, rv, at);
}

/* Marks the statement just pushed as one of the two disjoint parts of a
 * split (KRF_PART). */
void mark_part(Lower *L)
{
    KirBlock *blk = &L->b->blocks.items[L->bb];
    blk->stmts.items[blk->stmts.len - 1].rv.flags |= KRF_PART;
}

/* The receiver of a view method: its place when it has one, so that the
 * view borrows that place (the borrow checker), else its value. */
static KirOperand view_recv(Lower *L, NodeId recv)
{
    KirPlace p;
    if (lower_place(L, recv, &p))
        return kir_copy(p);
    return stable(L, value(L, recv), recv);
}

/* `v[i, j]` (e) of a view: its element, through the view's own place. */
static bool view_elem_place(Lower *L, NodeId e, KirPlace *out)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    uint32_t na = ast_list_len(L->ast, n->b);
    const NodeId *args = ast_list(L->ast, n->b);
    for (uint32_t i = 0; i < na; i++)
        if (node(L, args[i])->kind == N_RANGE)
            return false;
    KirPlace base = place_of(L, n->a);
    KirOperand *ops = arena_alloc(&c->arena, ((size_t)na + 1) * sizeof *ops);
    ops[0] = kir_copy(base);
    for (uint32_t i = 0; i < na; i++)
        ops[1 + i] = stable(L, value(L, args[i]), args[i]);
    LocalId off = temp(L, TY_I64, e);
    KirRvalue rv = rv_ops(L, KR_VIEW, TY_I64, ops, na + 1);
    rv.op = KV_OFFSET;
    assign(L, kir_place_local(L->b, off), rv, span(L, e));
    TypeId et = type_elem(c, type_underlying(c, base.type));
    *out = kir_place_project(c, L->b, base, (KirProj){ .kind = KP_INDEX, .a = off }, et);
    return true;
}

/* `v[r0, r1]` (a block, a view) or `v[i, ..]` (a line, a slice). */
static KirOperand view_ranges(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    uint32_t na = ast_list_len(L->ast, n->b);
    const NodeId *args = ast_list(L->ast, n->b);
    KirOperand *ops = arena_alloc(&c->arena, ((size_t)3 * na + 2) * sizeof *ops);
    ops[0] = stable(L, value(L, n->a), n->a);
    TypeId t = ntype(L, e);
    bool block = type_kind(c, type_underlying(c, t)) == TY_VIEW;
    uint32_t nops = 1, aux = 0;
    KirOperand line_hi = usize_const(L, 0), line_omitted = usize_const(L, 0);
    for (uint32_t i = 0; i < na; i++) {
        const Node *an = node(L, args[i]);
        if (an->kind != N_RANGE) {
            ops[nops++] = stable(L, value(L, args[i]), args[i]);
            continue;
        }
        ops[nops++] = an->a ? stable(L, value(L, an->a), an->a) : usize_const(L, 0);
        KirOperand hi = usize_const(L, 0);
        bool omitted = !an->b;
        if (an->b) {
            hi = stable(L, value(L, an->b), an->b);
            if (an->flags & NF_INCLUSIVE)
                hi = stable(L, inclusive_end(L, hi, e), e);
        }
        if (block) {
            ops[nops++] = hi;
            ops[nops++] = usize_const(L, omitted);
        } else {
            line_hi = hi;
            aux = i;
            line_omitted = usize_const(L, omitted);
        }
    }
    if (!block) {
        ops[nops++] = line_hi;
        ops[nops++] = line_omitted;
    }
    return view_op(L, block ? KV_BLOCK : KV_LINE, t, ops, nops, aux, e);
}

/* The elements of tuple operand o. */
static void tuple_parts(Lower *L, KirOperand o, KirOperand *out, uint32_t n, NodeId at)
{
    KirPlace p = stable(L, o, at).place;
    for (uint32_t i = 0; i < n; i++)
        out[i] = kir_copy(kir_place_project(L->c, L->b, p, (KirProj){ .kind = KP_TUPLE, .a = i }, TY_I64));
}

/* A view's built-in method (3.6): r.id is the BuiltinMethod. */
KirOperand view_method(Lower *L, NodeId e, Res r)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    uint32_t na = ast_list_len(L->ast, n->b);
    const NodeId *args = ast_list(L->ast, n->b);
    NodeId recv = node(L, n->a)->a;
    TypeId rt = ntype(L, e);
    if (r.id == BM_RESHAPE || r.id == BM_RESHAPE_COL || r.id == BM_STRIDED) {
        TypeId st = type_slice(c, type_elem(c, type_underlying(c, rt)), type_grants_mut(c, rt));
        TypeId bt = type_underlying(c, ntype(L, recv));
        KirOperand src;
        if (type_kind(c, bt) == TY_SLICE)
            src = view_recv(L, recv);
        else
            src = whole_slice(L, place_of(L, recv), st, recv);
        uint32_t rank = (uint32_t)type_get(c, type_underlying(c, rt))->n;
        KirOperand *ops = arena_alloc(&c->arena, ((size_t)2 * rank + 1) * sizeof *ops);
        ops[0] = src;
        if (r.id == BM_STRIDED) {
            tuple_parts(L, value(L, args[0]), ops + 1, rank, args[0]);
            tuple_parts(L, value(L, args[1]), ops + 1 + rank, rank, args[1]);
            return view_op(L, KV_STRIDED, rt, ops, 1 + 2 * rank, 0, e);
        }
        for (uint32_t i = 0; i < na; i++)
            ops[1 + i] = stable(L, value(L, args[i]), args[i]);
        return view_op(L, r.id == BM_RESHAPE ? KV_RESHAPE : KV_RESHAPE_COL, rt, ops, 1 + rank, 0, e);
    }
    KirOperand v = view_recv(L, recv);
    switch (r.id) {
    case BM_EXTENT: case BM_STRIDE: {
        KirOperand ops[2] = { v, stable(L, value(L, args[0]), args[0]) };
        return view_op(L, r.id == BM_EXTENT ? KV_EXTENT : KV_STRIDE, TY_I64, ops, 2, 0, e);
    }
    case BM_ROWS: case BM_COLS: {
        KirOperand ops[2] = { v, usize_const(L, r.id == BM_COLS) };
        return view_op(L, KV_EXTENT, TY_I64, ops, 2, 0, e);
    }
    case BM_IS_CONTIGUOUS:
        return view_op(L, KV_IS_CONTIGUOUS, TY_BOOL, &v, 1, 0, e);
    case BM_TRANSPOSE:
        return view_op(L, KV_TRANSPOSE, rt, &v, 1, 0, e);
    default: {
        /* split_rows(i): rows 0..i and i..; split_cols(j) likewise. */
        TypeId vt = type_list(c, rt)[0];
        KirOperand i = stable(L, value(L, args[0]), args[0]);
        KirOperand z = usize_const(L, 0);
        bool rows = r.id == BM_SPLIT_ROWS;
        KirOperand one = usize_const(L, 1);
        KirOperand a[7] = { v, z, rows ? i : z, rows ? z : one,
                              z, rows ? z : i, rows ? one : z };
        KirOperand b[7] = { v, rows ? i : z, z, one, rows ? z : i, z, one };
        KirOperand parts[2];
        parts[0] = view_op(L, KV_BLOCK, vt, a, 7, 0, e);
        mark_part(L);
        parts[1] = view_op(L, KV_BLOCK, vt, b, 7, 0, e);
        mark_part(L);
        return to_temp(L, rv_ops(L, KR_AGGREGATE, rt, parts, 2), e);
    }
    }
}

/* Whether a dereference that reached a value of type `reached` goes on
 * through it to convert to `to`: a `&shared T` to a T, or a `&shared fn`
 * to a `fn` (check_value_call), and not to the handle itself, as a
 * `&shared T` to a `shared T` or a `?shared T`. A distinct type over a
 * `shared` is not read through, as the checker does not (auto_deref): a `&Handle` gives the
 * `Handle`. */
static bool deref_again(Compiler *c, TypeId reached, TypeId to)
{
    if (type_kind(c, reached) != TY_SHARED)
        return false;
    for (int i = 0; i < 4 && (type_kind(c, to) == TY_OPTIONAL || type_kind(c, to) == TY_ERRUNION); i++)
        to = type_elem(c, to);
    return type_kind(c, to) != TY_SHARED;
}

/* Whether e, a `&T`, `&mut T` or `shared T`, is used through the reference:
 * the checker decides it and records NODE_DEREF (auto_deref and coerce_to
 * in check_expr.c). */
bool lower_auto_deref(Lower *L, NodeId e)
{
    return L->cb->node_coerce[e] && (L->cb->node_flags[e] & NODE_DEREF);
}

/* The place of the target of the reference at place rp (`&T` or
 * `shared T`): a dereference; for a `shared dyn I` or `shared fn`, whose
 * target is held
 * inline, a temporary holding it retyped (KM_RETYPE). */
KirPlace deref_place(Lower *L, KirPlace rp, NodeId at)
{
    Compiler *c = L->c;
    TypeId rt = type_underlying(c, rp.type);
    TypeId target = type_elem(c, rt);
    if (type_kind(c, rt) == TY_ONCE_FN || type_shared_indirect(c, rt)) {
        KirOperand o = kir_copy(rp);
        KirRvalue rv = rv_ops(L, KR_MANAGED, target, &o, 1);
        rv.op = KM_RETYPE;
        LocalId t = temp(L, target, at);
        assign(L, kir_place_local(L->b, t), rv, span(L, at));
        return kir_place_local(L->b, t);
    }
    return kir_place_project(c, L->b, rp, (KirProj){ .kind = KP_DEREF }, target);
}

/* `*b` of a `Box[dyn I]` at place bp, which is a `shared dyn I` of one
 * handle (box_dyn_repr): the `dyn I` (`dyn mut I` when mut) held inline,
 * a temporary holding it retyped (KM_RETYPE), as deref_place makes. */
KirPlace box_dyn_place(Lower *L, KirPlace bp, bool mut, NodeId at)
{
    Compiler *c = L->c;
    TypeId target = type_dyn(c, type_elem(c, box_target(c, bp.type)), mut);
    KirOperand o = kir_copy(bp);
    KirRvalue rv = rv_ops(L, KR_MANAGED, target, &o, 1);
    rv.op = KM_RETYPE;
    LocalId t = temp(L, target, at);
    assign(L, kir_place_local(L->b, t), rv, span(L, at));
    return kir_place_local(L->b, t);
}

static bool lower_place_raw(Lower *L, NodeId e, KirPlace *out);
static KirPlace unwrap_place(Lower *L, NodeId e);
static KirPlace user_index_place(Lower *L, NodeId e, const SeqCaps *sc);

/* The place e denotes, if it is one; through a reference the checker
 * dereferences, the reference's target. */
/* A read of module-level d: a `once let` is computed first, if it has
 * not been (4.6). */
static void once_read(Lower *L, DeclId d, NodeId at)
{
    if (decl_get(L->c, d)->kind == DK_ONCE_LET)
        kir_push(L->c, L->b, L->bb, (KirStmt){ .kind = KS_ONCE, .aux = d, .span = span(L, at) });
}


/* The kind of the type e's value has where it is used: through a
 * reference the checker dereferences, its target's (`c[i, j]` of a
 * `&[,]T`). */
static TypeKind used_kind(Lower *L, NodeId e)
{
    TypeId t = lower_auto_deref(L, e) ? L->cb->node_coerce[e] : ntype(L, e);
    return type_kind(L->c, type_underlying(L->c, t));
}

bool lower_place(Lower *L, NodeId e, KirPlace *out)
{
    return lower_place_auto(L, e, out);
}

bool lower_place_auto(Lower *L, NodeId e, KirPlace *out)
{
    if (!L->snapping && (memcheck_flags(L->c, L->cb, e) & MC_SNAP)) {
        *out = snapshot(L, e);
        return true;
    }
    if (!lower_auto_deref(L, e))
        return lower_place_raw(L, e, out);
    /* The reference itself is only read, also when its target is
     * written or lent mutably (7.3). */
    KirPlace rp;
    bool was = L->reading;
    L->reading = true;
    bool raw = lower_place_raw(L, e, &rp);
    L->reading = was;
    if (!raw)
        rp = place_of_operand(L, lower_expr(L, e), e);
    *out = deref_place(L, rp, e);
    if (deref_again(L->c, out->type, L->cb->node_coerce[e]))
        *out = deref_place(L, *out, e);
    return true;
}


static bool lower_place_raw(Lower *L, NodeId e, KirPlace *out)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    /* A module array constant has static backing. Reading it as a value still
     * copies, while place_of can borrow it directly for a read-only slice. */
    Res cr = L->cb->node_res[e];
    if ((n->kind == N_NAME || n->kind == N_MEMBER) && cr.kind == RES_DECL) {
        Decl *d = decl_get(c, cr.id);
        if (d->kind == DK_CONST && type_kind(c, d->type) == TY_ARRAY) {
            *out = (KirPlace){ KB_GLOBAL, cr.id, 0, 0, d->type };
            return true;
        }
    }
    if (L->cb->node_const[e].kind != CV_NONE)
        return false;
    if ((L->cb->node_flags[e] & NODE_UNWRAP) && L->raw_unwrap != e)
        return false;           /* an unwrap of `try` is a value (9.3) */
    switch (n->kind) {
    case N_PAREN:
        return lower_place(L, n->a, out);
    case N_UNWRAP:
        *out = unwrap_place(L, e);
        return true;
    case N_NAME: case N_SELF_VALUE: {
        Res r = L->cb->node_res[e];
        if (r.kind == RES_LOCAL) {
            const LocalInfo *li = &L->cb->locals.items[r.id];
            if ((li->kind == LK_PAYLOAD || L->payload[r.id].type) && !(L->captured && L->captured[r.id])) {
                *out = L->payload[r.id];
                return true;
            }
            *out = local_place(L, r.id);
            return true;
        }
        if (r.kind == RES_DECL) {
            Decl *d = decl_get(c, r.id);
            if (d->kind == DK_LET || d->kind == DK_VAR || d->kind == DK_ONCE_LET || d->kind == DK_TASK_LOCAL) {
                once_read(L, r.id, e);
                *out = (KirPlace){ KB_GLOBAL, r.id, 0, 0, d->type };
                return true;
            }
        }
        return false;
    }
    case N_MEMBER: {
        Res r = L->cb->node_res[e];
        if (r.kind == RES_DECL) {
            Decl *d = decl_get(c, r.id);
            if (d->kind == DK_LET || d->kind == DK_VAR || d->kind == DK_ONCE_LET || d->kind == DK_TASK_LOCAL) {
                once_read(L, r.id, e);
                *out = (KirPlace){ KB_GLOBAL, r.id, 0, 0, d->type };
                return true;
            }
            return false;
        }
        if (r.kind == RES_SWIZZLE && r.id == 1) {
            KirPlace base = place_of(L, n->a);
            *out = lane_place(L, base, r.aux & 3, ntype(L, e));
            return true;
        }
        if (r.kind != RES_FIELD)
            return false;
        KirPlace base = place_of(L, n->a);
        *out = kir_place_project(c, L->b, base, (KirProj){ .kind = KP_FIELD, .a = r.id }, ntype(L, e));
        return true;
    }
    case N_TUPLE_INDEX: {
        KirPlace base = place_of(L, n->a);
        *out = kir_place_project(c, L->b, base, (KirProj){ .kind = KP_TUPLE, .a = L->cb->node_res[e].id },
                                 ntype(L, e));
        return true;
    }
    case N_INDEX: {
        NodeId arg = ast_list(L->ast, n->b)[0];
        if (used_kind(L, n->a) == TY_VIEW)
            return view_elem_place(L, e, out);
        if (node(L, arg)->kind == N_RANGE)
            return false;
        /* As the checker indexed it (seq_caps): through `at` and
         * `at_mut`, a type parameter's constraints, or the compiler. */
        SeqCaps sc;
        seq_caps(c, FILE_ANY, lower_auto_deref(L, n->a) ? L->cb->node_coerce[n->a] : ntype(L, n->a), &sc);
        if (sc.index == SQ_STR) {
            KirPlace text = hold_string(L, place_of(L, n->a), n->a);
            KirOperand ops[] = { kir_copy(text), value(L, arg) };
            KirRvalue rv = rv_ops(L, KR_BUF, TY_CHAR, ops, 2);
            rv.op = KB_SCALAR_AT;
            *out = to_temp(L, rv, e).place;
            return true;
        }
        if (sc.index == SQ_AT) {
            *out = user_index_place(L, e, &sc);
            return true;
        }
        if (sc.index == SQ_PARAM) {
            /* Only in the trial lowering of a generic body: through a
             * constraint's `at` or `at_mut`, as each instance indexes. */
            *out = param_index_place(L, e);
            return true;
        }
        /* An element that is only read is read through a read-only slice
         * of a List, which the borrow checker sees as a shared borrow. */
        bool mut = !L->reading && !L->sharing;
        KirPlace base = place_of(L, n->a);
        *out = index_place(L, base, arg, e, mut);
        return true;
    }
    case N_UNARY: {
        /* `*p` (13.1): the target of a raw pointer. */
        if (n->op != UOP_DEREF)
            return false;
        if (box_dyn_repr(c, ntype(L, n->a))) {
            /* `*b` of a `Box[dyn I]` (3.4): the `dyn I` it holds. */
            bool mut = !L->reading && !L->sharing && (type_get(c, ntype(L, e))->flags & TYF_MUT);
            bool was = L->reading;
            L->reading = true;
            KirPlace bp = place_of(L, n->a);
            L->reading = was;
            *out = box_dyn_place(L, bp, mut, e);
            return true;
        }
        if (box_target(c, ntype(L, n->a))) {
            /* `*b` (3.4): the one element of the box's list. */
            bool mut = !L->reading && !L->sharing;
            KirPlace bp = place_of(L, n->a);
            DeclId bd = type_decl(c, bp.type);
            KirPlace items = kir_place_project(c, L->b, bp, (KirProj){ .kind = KP_FIELD, .a = 0 },
                                               decl_field(c, bd, 0)->type);
            KirPlace sp = seq_place(L, items, mut, e);
            LocalId il = temp(L, TY_I64, e);
            assign(L, kir_place_local(L->b, il), rv_use(L, usize_const(L, 0)), span(L, e));
            *out = kir_place_project(c, L->b, sp, (KirProj){ .kind = KP_INDEX, .a = il }, ntype(L, e));
            return true;
        }
        bool was = L->reading;
        L->reading = true;
        KirPlace pp = place_of(L, n->a);
        L->reading = was;
        *out = kir_place_project(c, L->b, pp, (KirProj){ .kind = KP_DEREF }, ntype(L, e));
        return true;
    }
    default:
        return false;
    }
}

/* ---- Places inside @packed structs ------------------------------------------------- */

/* A field of a `@packed` struct may lie at any address, so C code must not
 * take its address as an ordinary pointer (DESIGN.md 6): dereferencing a
 * misaligned `T *` is undefined behaviour. No reference to such a place is
 * ever made (4.7, MV24): every form of borrow that would make one is
 * `packed-field-reference` (packed_ref), and code that only reads the
 * place, such as a comparison, works on an aligned copy (aligned_copy). */

static uint64_t type_align(Lower *L, TypeId t)
{
    uint64_t size, align;
    return type_layout(L->c, t, &size, &align) ? align : 1;
}

static uint64_t place_align(Lower *L, KirPlace p)
{
    return kir_place_align(L->c, L->b, p);
}

/* Whether a pointer to place p, whose pointee (or element) type is need,
 * could be misaligned: p lies inside a `@packed` struct below need's
 * alignment. */
static bool misaligned(Lower *L, KirPlace p, TypeId need)
{
    uint64_t a = type_align(L, need);
    return a > 1 && place_align(L, p) < a;
}

/* A borrow of place p (pointee or element type need) at node at: a
 * reference to a misaligned place is `packed-field-reference` (4.7),
 * reported once per node. */
void packed_ref(Lower *L, KirPlace p, TypeId need, NodeId at)
{
    if (!misaligned(L, p, need))
        return;
    if (!u32map_put(&L->c->arena, &L->packed_seen, at, 1))
        return;
    diag_at(L->c, L->ast, at, "packed-field-reference",
            "this borrows a place inside a @packed struct, which may not be aligned for its type; read or "
            "assign it by value, or copy it into a local first (4.7)");
}

/* Place p, or an aligned temporary copy of it when a pointer to p (whose
 * pointee or element type is `need`) could be misaligned: for code that
 * only reads p through the pointer, as a comparison does. */
static KirPlace aligned_copy(Lower *L, KirPlace p, TypeId need, NodeId at)
{
    if (!misaligned(L, p, need))
        return p;
    LocalId t = temp(L, p.type, at);
    KirPlace tp = kir_place_local(L->b, t);
    assign(L, tp, rv_use(L, kir_copy(p)), span(L, at));
    return tp;
}

/* ---- Coercions ------------------------------------------------------------------- */

/* A slice of type st covering all of place p (an array or a slice). */
KirOperand whole_slice(Lower *L, KirPlace p, TypeId st, NodeId at)
{
    Compiler *c = L->c;
    if (std_seq_elem(c, type_underlying(c, p.type), NULL))
        return kir_copy(seq_place_how(L, p, type_grants_mut(c, type_underlying(c, st)), true, at));
    if (type_kind(c, type_underlying(c, p.type)) == TY_ARRAY)
        packed_ref(L, p, type_elem(c, type_underlying(c, st)), at);
    KirOperand ops[2] = { usize_const(L, 0), len_of(L, p, at) };
    KirRvalue rv = rv_ops(L, KR_SLICE, st, ops, 2);
    rv.place = p;
    return to_temp(L, rv, at);
}

static uint32_t upcast_path(Lower *L, TypeId from, TypeId to, NodeId at);

/* The place operand o reads, or a temporary holding it. */
KirPlace place_of_operand(Lower *L, KirOperand o, NodeId at)
{
    if (o.kind == KO_COPY || o.kind == KO_MOVE)
        return o.place;
    LocalId t = temp(L, o.type, at);
    assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, at));
    return kir_place_local(L->b, t);
}

/* o converted to `to` by the conversions of 3.10 composed as the checker
 * found them (coerce_to): one of rules 2 to 5, then wrapped in an optional,
 * then in an error union. A dereference the checker decided (NODE_DEREF)
 * is made before, by coerce. */
static bool is_opt_ptr(Compiler *c, TypeId t)
{
    return type_kind(c, t) == TY_OPTIONAL && type_kind(c, type_elem(c, t)) == TY_PTR;
}

static KirOperand coerce_into(Lower *L, NodeId e, KirOperand o, TypeId to)
{
    Compiler *c = L->c;
    if (!to || to == o.type)
        return o;
    TypeId tk = type_kind(c, type_underlying(c, to));
    if (box_dyn_repr(c, to) && box_target(c, o.type)) {
        /* `Box[T]` to `Box[dyn I]` (3.10 rule 4): the value moves out of
         * the box into a counted object of one handle, the `shared dyn I`
         * a `Box[dyn I]` is (box_dyn_repr); `Box[dyn J]` to `Box[dyn I]`
         * is the same object, with I's table inside J's (8.6). */
        o = own(L, e, o);
        TypeId from = box_target(c, o.type), target = box_target(c, to);
        if (type_kind(c, from) == TY_DYN) {
            KirRvalue rv = rv_ops(L, KR_DYN_UPCAST, to, &o, 1);
            rv.aux = upcast_path(L, type_elem(c, from), type_elem(c, target), e);
            return to_temp(L, rv, e);
        }
        DeclId md = lookup_method(c, c->prog->box_decl, intern(&c->names, "into_inner", 10));
        if (!md) {
            not_implemented(c, L->ast, e, "a `Box` without `into_inner`");
            return o;
        }
        TypeId sig = type_subst(c, decl_get(c, md)->type, md, &from, 1);
        KirOperand ops[2] = { { .kind = KO_FN, .type = sig, .inst = kir_instance(c, L->kp, md, &from, 1), .decl = md },
                              o };
        LocalId v = result_temp(L, from, e);
        assign(L, kir_place_local(L->b, v), rv_ops(L, KR_CALL, from, ops, 2), span(L, e));
        KirOperand vo = tracked(L, from) ? kir_move(kir_place_local(L->b, v)) : kir_copy(kir_place_local(L->b, v));
        KirRvalue nr = rv_ops(L, KR_MANAGED, type_shared(c, from), &vo, 1);
        nr.op = KM_NEW;
        nr.aux = drop_glue(L, from, 0);
        KirOperand h = own(L, e, to_temp(L, nr, e));
        KirRvalue rv = rv_ops(L, KR_MANAGED, to, &h, 1);
        rv.op = KM_REF_DYN;
        rv.aux = vtable(L, from, type_elem(c, target), e);
        return to_temp(L, rv, e);
    }
    if (type_kind(c, o.type) == TY_SHARED && type_kind(c, to) == TY_SHARED) {
        /* `shared T` (or `shared dyn J`) to `shared dyn I`, sharing the
         * object (3.10 rule 4); a named function to `shared fn` has the
         * same representation (3.7). */
        o = own(L, e, o);
        TypeId from = type_elem(c, o.type), target = type_elem(c, to);
        if (type_kind(c, from) == TY_DYN || type_kind(c, target) != TY_DYN) {
            if (type_kind(c, from) == TY_DYN && from != target) {
                /* `shared dyn J` to `shared dyn I` for an I that J includes:
                 * the same object, with I's table inside J's (8.6). */
                KirRvalue rv = rv_ops(L, KR_DYN_UPCAST, to, &o, 1);
                rv.aux = upcast_path(L, type_elem(c, from), type_elem(c, target), e);
                return to_temp(L, rv, e);
            }
            KirRvalue rv = rv_use(L, o);
            rv.type = to;
            return to_temp(L, rv, e);
        }
        KirRvalue rv = rv_ops(L, KR_MANAGED, to, &o, 1);
        rv.op = KM_REF_DYN;
        rv.aux = vtable(L, from, type_elem(c, target), e);
        return to_temp(L, rv, e);
    }
    if ((type_kind(c, o.type) == TY_PTR || is_opt_ptr(c, o.type)) && (tk == TY_PTR || is_opt_ptr(c, to))) {
        /* `*T` to `*const T` or `*c_void`, also under `?` (3.10 rule 8):
         * the same address. */
        return to_temp(L, rv_ops(L, KR_CAST, to, &o, 1), e);
    }
    if (type_kind(c, o.type) == TY_FN && tk == TY_EXTFN && L->cb->node_res[e].kind == RES_DECL) {
        /* An `@export` function as a C function pointer: its entry point
         * (13.5). */
        DeclId d = L->cb->node_res[e].id;
        KirOperand f = { .kind = KO_FN, .type = o.type, .inst = kir_instance(c, L->kp, d, NULL, 0), .decl = d };
        return to_temp(L, rv_ops(L, KR_FN_VALUE, to, &f, 1), e);
    }
    if (type_kind(c, o.type) == TY_FN && type_kind(c, to) == TY_SHARED) {
        /* A named function to `shared fn`: no environment (3.7). */
        KirRvalue rv = rv_use(L, o);
        rv.type = to;
        return to_temp(L, rv, e);
    }
    if (tk == TY_SLICE) {
        KirPlace p;
        if (o.kind == KO_COPY || o.kind == KO_MOVE) {
            p = o.place;
        } else {
            LocalId t = temp(L, o.type, e);
            assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, e));
            p = kir_place_local(L->b, t);
        }
        return whole_slice(L, p, to, e);
    }
    if (tk == TY_DYN)
        return to_dyn(L, e, o, to);
    if (tk == TY_ENUM && type_kind(c, o.type) == TY_PAYLOAD) {
        /* A payload to its enum (3.10 rule 9): the variant holding its
         * fields, moved out of an owned payload, copied from a plain one. */
        const Type *pt = type_get(c, o.type);
        uint32_t vi = (uint32_t)pt->n;
        Variant *v = decl_variant(c, (DeclId)pt->a, vi);
        KirPlace src;
        if (tracked(L, o.type)) {
            o = own(L, e, o);
            LocalId p = owning_temp(L, o.type, e);
            assign(L, kir_place_local(L->b, p), rv_use(L, o), span(L, e));
            src = kir_place_local(L->b, p);
        } else {
            src = place_of_operand(L, o, e);
        }
        KirOperand *ops = arena_alloc(KIR_AR(c), (v->field_count + 1) * sizeof *ops);
        for (uint32_t i = 0; i < v->field_count; i++) {
            TypeId ft = c->prog->fields.items[v->first_field + i].type;
            KirPlace fp = kir_place_project(c, L->b, src, (KirProj){ .kind = KP_FIELD, .a = i }, ft);
            ops[i] = tracked(L, ft) ? own(L, e, kir_copy(fp)) : kir_copy(fp);
        }
        KirRvalue rv = rv_ops(L, KR_AGGREGATE, to, ops, v->field_count);
        rv.op = (uint16_t)vi;
        return to_temp(L, rv, e);
    }
    if (tk == TY_VIEW) {
        /* A nested array (3.10), or a mutable view as a read-only one. */
        if (type_kind(c, type_underlying(c, o.type)) == TY_VIEW)
            return view_op(L, KV_RECAST, to, &o, 1, 0, e);
        KirRvalue rv = rv_ops(L, KR_VIEW, to, NULL, 0);
        rv.op = KV_OF_ARRAY;
        rv.place = place_of_operand(L, o, e);
        return to_temp(L, rv, e);
    }
    if (tk != TY_OPTIONAL && tk != TY_ERRUNION) {
        if (type_kind(c, to) == TY_SLICE && type_kind(c, o.type) == TY_SLICE) {
            o.type = to;
            return o;
        }
        if (type_underlying(c, o.type) == type_underlying(c, to) && o.type != to)
            return to_temp(L, rv_ops(L, KR_CAST, to, &o, 1), e);
        return o;
    }
    /* To the payload first, then wrapped: wrapping a value moves it into
     * the new one. */
    TypeId vt = type_elem(c, to);
    if (tk == TY_ERRUNION && (vt == TY_VOID || vt == TY_NEVER))
        return to_temp(L, rv_ops(L, KR_ERR_OK, to, NULL, 0), e);
    o = own(L, e, coerce_into(L, e, o, vt));
    return to_temp(L, rv_ops(L, tk == TY_OPTIONAL ? KR_OPT_SOME : KR_ERR_OK, to, &o, 1), e);
}

KirOperand coerce(Lower *L, NodeId e, KirOperand o)
{
    Compiler *c = L->c;
    TypeId to = L->cb->node_coerce[e];
    if (lower_auto_deref(L, e) && (type_kind(c, o.type) == TY_BORROW || type_kind(c, o.type) == TY_SHARED)) {
        /* Through the reference to its target, which converts on (7.3). */
        o = kir_copy(deref_place(L, place_of_operand(L, o, e), e));
        if (deref_again(c, o.type, to))
            o = kir_copy(deref_place(L, place_of_operand(L, o, e), e));
    }
    return coerce_into(L, e, o, to);
}

/* An operand that later evaluation cannot change: places are copied. A
 * moved value moves into a temporary that owns it until the operand is
 * used, which moves it on. */
/* The argument a for a borrowed parameter of type pt passed by reference
 * (lower_param_by_ref, lower_fn_type_by_ref): its place, lent. `mut v`
 * for a borrowed mutable-view parameter (4.2) is the marker only. */
KirOperand lend_by_ref(Lower *L, NodeId a, TypeId pt)
{
    Compiler *c = L->c;
    NodeId ai = node(L, a)->kind == N_MUT_ARG ? node(L, a)->a : a;
    KirOperand av = ai == a ? lent_value(L, ai) : value(L, ai);
    KirPlace ap = place_of_operand(L, av, ai);
    if (av.kind == KO_CONST && ap.base_kind == KB_LOCAL)
        L->b->locals.items[ap.base].const_copy = true;
    packed_ref(L, ap, pt, ai);
    KirRvalue rv = { .kind = KR_REF, .flags = KRF_LEND, .type = type_borrow(c, pt, false), .place = ap };
    return to_temp(L, rv, a);
}

/* The callee o of a call through a function value, read from expression
 * e: a `shared fn` read from a place other than a whole local
 * or parameter (a field, an element, a payload) is retained into a
 * temporary that owns it until the statement ends, so that the closure
 * and its captures stay alive while it runs, though it replaces the
 * place it was read from, or the optional on its path (7.6). */
KirOperand held_callee(Lower *L, NodeId e, KirOperand o)
{
    Compiler *c = L->c;
    if (type_kind(c, o.type) == TY_ONCE_FN) {
        LocalId t = owning_temp(L, o.type, e);
        assign(L, kir_place_local(L->b, t), rv_use(L, own_implicit(L, e, o)), span(L, e));
        return kir_copy(deref_place(L, kir_place_local(L->b, t), e));
    }
    if (o.kind != KO_COPY || !o.place.nproj)
        return o;
    TypeId u = type_underlying(c, o.type);
    if (type_kind(c, u) != TY_SHARED || type_kind(c, type_elem(c, u)) != TY_FN || !managed(L, o.type))
        return o;
    LocalId t = owning_temp(L, o.type, e);
    KirRvalue rv = rv_use(L, o);
    rv.flags |= KRF_RETAIN;
    assign(L, kir_place_local(L->b, t), rv, span(L, e));
    /* The place is only read, an optional that `!` or a chain link
     * unwraps on its path included: the call goes through the
     * temporary. */
    return kir_copy(kir_place_local(L->b, t));
}

KirOperand stable(Lower *L, KirOperand o, NodeId at)
{
    if (o.kind == KO_MOVE) {
        LocalId t = owning_temp(L, o.type, at);
        assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, at));
        return kir_move(kir_place_local(L->b, t));
    }
    if (o.kind != KO_COPY)
        return o;
    return to_temp(L, rv_use(L, o), at);
}


/* An argument for a borrowed parameter, made stable: a moved value is
 * held in a caller-owned temporary until the statement ends. An owned
 * value passed from its place is a shallow copy that borrows that place
 * (KRF_BORROW, for the borrow checker), and a plain one a copy that
 * holds what its place borrows until the call returns (KRF_ARG). */
KirOperand borrow_arg_(Lower *L, KirOperand o, NodeId at, bool recv)
{
    if (o.kind == KO_MOVE) {
        o = stable(L, o, at);
        /* The call borrows the stabilized owner; moving it into the
         * call would cancel its cleanup without transferring ownership. */
        o = kir_copy(o.place);
    }
    bool plain = o.kind == KO_COPY && type_class(L->c, o.type) == TC_PLAIN;
    if (!plain && (o.kind != KO_COPY || (type_class(L->c, o.type) != TC_OWNED && !managed(L, o.type))))
        return stable(L, o, at);
    KirRvalue rv = rv_use(L, o);
    /* A plain copy is held until the call returns (KRF_ARG, 7.6). */
    rv.flags |= plain ? KRF_ARG | (recv ? KRF_RECV : 0) : KRF_BORROW;
    /* A copy that 7.3 asks for is a copy; any other may be passed as the
     * place itself (cgen plan_forwards). */
    if (at && !L->c->generic_trial && (memcheck_flags(L->c, L->cb, at) & (MC_COPY | MC_GLOBAL | MC_KEEP)))
        rv.flags |= KRF_FIXED;
    LocalId t = temp(L, o.type, at);
    assign(L, kir_place_local(L->b, t), rv, span(L, at));
    return kir_copy(kir_place_local(L->b, t));
}

KirOperand borrow_arg(Lower *L, KirOperand o, NodeId at) { return borrow_arg_(L, o, at, false); }

/* A receiver for a `self` parameter: a plain one borrows the whole object
 * it is read from, if any (KRF_RECV, 7.6). */
KirOperand borrow_recv(Lower *L, KirOperand o, NodeId at) { return borrow_arg_(L, o, at, true); }

/* e's value converted as the checker decided. */
KirOperand value(Lower *L, NodeId e)
{
    TypeId to = L->cb->node_coerce[e];
    NodeId source = e;
    while (node(L, source)->kind == N_PAREN) source = node(L, source)->a;
    Res r = L->cb->node_res[source];
    /* Inspect before lowering: probing arbitrary places here could evaluate
     * an index or dereference twice when the normal conversion is needed. */
    if (type_kind(L->c, to) == TY_SLICE && !type_grants_mut(L->c, to)
        && (node(L, source)->kind == N_NAME || node(L, source)->kind == N_MEMBER)
        && r.kind == RES_DECL && decl_get(L->c, r.id)->kind == DK_CONST
        && type_kind(L->c, decl_get(L->c, r.id)->type) == TY_ARRAY) {
        KirPlace p = { KB_GLOBAL, r.id, 0, 0, decl_get(L->c, r.id)->type };
        return whole_slice(L, p, to, e);
    }
    return coerce(L, e, lower_expr(L, e));
}


/* ---- Operators --------------------------------------------------------------------- */


/* The operator that decides a lexicographic comparison op at the first pair
 * of elements that are not equal by `==` (5.4): there `<=` is `<` and `>=`
 * is `>`, since an ordered pair that differs is one or the other, and an
 * unordered pair (a NaN, or a hand-written `cmp` that calls the pair
 * Equal) makes all four false. */
static BinaryOp strict_op(BinaryOp op)
{
    return op == BOP_LE ? BOP_LT : op == BOP_GE ? BOP_GT : op;
}

/* Lexicographic comparison of composite values, element by element. */
static KirOperand compare_composite(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b,
                                    NodeId at, int depth)
{
    Compiler *c = L->c;
    TypeId u = type_underlying(c, t);
    bool tuple = type_kind(c, u) == TY_TUPLE;
    uint32_t n = tuple ? type_list_len(c, u) : (uint32_t)type_get(c, u)->n;
    KirPlace pa = a.kind == KO_CONST ? kir_place_local(L->b, 0) : a.place;
    KirPlace pb = b.kind == KO_CONST ? kir_place_local(L->b, 0) : b.place;
    if (a.kind == KO_CONST) {
        LocalId t1 = temp(L, t, at);
        assign(L, kir_place_local(L->b, t1), rv_use(L, a), span(L, at));
        pa = kir_place_local(L->b, t1);
    }
    if (b.kind == KO_CONST) {
        LocalId t2 = temp(L, t, at);
        assign(L, kir_place_local(L->b, t2), rv_use(L, b), span(L, at));
        pb = kir_place_local(L->b, t2);
    }
    LocalId res = temp(L, TY_BOOL, at);
    KirPlace rp = kir_place_local(L->b, res);
    BlockId done = lower_new_block(L);
    Span s = span(L, at);
    bool eq = op == BOP_EQ || op == BOP_NE;
    for (uint32_t i = 0; i < n; i++) {
        TypeId et = tuple ? type_list(c, u)[i] : type_elem(c, u);
        KirPlace ea, eb;
        if (tuple) {
            ea = kir_place_project(c, L->b, pa, (KirProj){ .kind = KP_TUPLE, .a = i }, et);
            eb = kir_place_project(c, L->b, pb, (KirProj){ .kind = KP_TUPLE, .a = i }, et);
        } else {
            LocalId il = temp(L, TY_I64, at);
            assign(L, kir_place_local(L->b, il), rv_use(L, usize_const(L, i)), s);
            ea = kir_place_project(c, L->b, pa, (KirProj){ .kind = KP_INDEX, .a = il }, et);
            eb = kir_place_project(c, L->b, pb, (KirProj){ .kind = KP_INDEX, .a = il }, et);
        }
        KirOperand x = kir_copy(ea), y = kir_copy(eb);
        KirOperand ne = compare(L, BOP_NE, et, x, y, at, depth + 1);
        BlockId differ = lower_new_block(L), next = lower_new_block(L);
        branch(L, ne, differ, next, s);
        L->bb = differ;
        KirOperand r = eq ? bool_const(L, op == BOP_NE) : compare(L, strict_op(op), et, x, y, at, depth + 1);
        assign(L, rp, rv_use(L, r), s);
        go(L, done, s);
        L->bb = next;
    }
    bool all_equal = op == BOP_EQ || op == BOP_LE || op == BOP_GE;
    assign(L, rp, rv_use(L, bool_const(L, all_equal)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

/* A place holding operand o: its own, or a temporary. */
KirPlace operand_place(Lower *L, KirOperand o, NodeId at)
{
    if (o.kind == KO_COPY || o.kind == KO_MOVE)
        return o.place;
    LocalId t = temp(L, o.type, at);
    assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, at));
    return kir_place_local(L->b, t);
}

/* `==` and `!=` of two optionals (5.4): both null, or both present with
 * equal values. */
static KirOperand compare_optional(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at,
                                   int depth)
{
    Compiler *c = L->c;
    Span s = span(L, at);
    if (a.kind == KO_CONST || b.kind == KO_CONST) {
        /* Against `null`, the only optional constant: whether the other
         * holds no value. Its value's type need not support `==`. */
        KirOperand h = a.kind == KO_CONST ? b : a;
        if (h.kind == KO_CONST)
            return bool_const(L, op == BOP_EQ);
        KirOperand has = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &h, 1), at);
        if (op == BOP_NE)
            return has;
        KirRvalue nr = rv_ops(L, KR_UNARY, TY_BOOL, &has, 1);
        nr.op = UOP_NOT;
        return to_temp(L, nr, at);
    }
    KirPlace pa = operand_place(L, a, at), pb = operand_place(L, b, at);
    KirOperand ha = kir_copy(pa), hb = kir_copy(pb);
    KirOperand has_a = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &ha, 1), at);
    KirOperand has_b = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &hb, 1), at);
    LocalId res = temp(L, TY_BOOL, at);
    KirPlace rp = kir_place_local(L->b, res);
    KirOperand ops[2] = { has_a, has_b };
    KirRvalue same = rv_ops(L, KR_BINARY, TY_BOOL, ops, 2);
    same.op = BOP_EQ;
    assign(L, rp, same, s);
    BlockId both = lower_new_block(L), values = lower_new_block(L), done = lower_new_block(L);
    branch(L, kir_copy(rp), both, done, s);
    L->bb = both;
    branch(L, has_a, values, done, s);
    L->bb = values;
    TypeId et = type_elem(c, t);
    KirOperand va = kir_copy(kir_place_project(c, L->b, pa, (KirProj){ .kind = KP_OPT_VALUE }, et));
    KirOperand vb = kir_copy(kir_place_project(c, L->b, pb, (KirProj){ .kind = KP_OPT_VALUE }, et));
    assign(L, rp, rv_use(L, compare(L, BOP_EQ, et, va, vb, at, depth + 1)), s);
    go(L, done, s);
    L->bb = done;
    if (op == BOP_EQ)
        return kir_copy(rp);
    KirOperand r = kir_copy(rp);
    KirRvalue nr = rv_ops(L, KR_UNARY, TY_BOOL, &r, 1);
    nr.op = UOP_NOT;
    return to_temp(L, nr, at);
}

static KirOperand method_compare(Lower *L, BinaryOp op, Res res, KirOperand a, KirOperand b, NodeId at);

/* `==` or `!=` (op) of two vectors, matrices or complex numbers part by
 * part, each part by compare (lanes, columns, re and im). */
static KirOperand compare_simd_parts(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at,
                                     int depth)
{
    Compiler *c = L->c;
    Span s = span(L, at);
    TypeId u = type_underlying(c, t);
    TypeKind k = type_kind(c, u);
    TypeId et = type_elem(c, u);
    uint32_t n = k == TY_COMPLEX ? 2 : k == TY_MATRIX ? (uint32_t)(type_get(c, u)->n >> 8)
                                                        : (uint32_t)type_get(c, u)->n;
    TypeId pt = k == TY_MATRIX ? type_vector(c, et, (uint32_t)(type_get(c, u)->n & 0xFF)) : et;
    KirPlace pa = operand_place(L, a, at), pb = operand_place(L, b, at);
    LocalId res = temp(L, TY_BOOL, at);
    KirPlace rp = kir_place_local(L->b, res);
    BlockId done = lower_new_block(L);
    for (uint32_t i = 0; i < n; i++) {
        KirPlace xa, xb;
        if (k == TY_MATRIX) {
            LocalId il = temp(L, TY_I64, at);
            assign(L, kir_place_local(L->b, il), rv_use(L, usize_const(L, i)), s);
            xa = kir_place_project(c, L->b, pa, (KirProj){ .kind = KP_INDEX, .a = il }, pt);
            xb = kir_place_project(c, L->b, pb, (KirProj){ .kind = KP_INDEX, .a = il }, pt);
        } else {
            xa = lane_place(L, pa, i, pt);
            xb = lane_place(L, pb, i, pt);
        }
        KirOperand eq = compare(L, BOP_EQ, pt, kir_copy(xa), kir_copy(xb), at, depth + 1);
        BlockId next = lower_new_block(L), differ = lower_new_block(L);
        branch(L, eq, next, differ, s);
        L->bb = differ;
        assign(L, rp, rv_use(L, bool_const(L, op == BOP_NE)), s);
        go(L, done, s);
        L->bb = next;
    }
    assign(L, rp, rv_use(L, bool_const(L, op == BOP_EQ)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

static void check_sizes(Compiler *c, const KirBody *b);

/* The elements of arrays a and b (places of array type t) compared
 * lexicographically by op, in a loop. */
static KirOperand compare_array_loop(Lower *L, BinaryOp op, TypeId t, KirPlace pa, KirPlace pb, NodeId at)
{
    Compiler *c = L->c;
    TypeId u = type_underlying(c, t), et = type_elem(c, u);
    Span s = span(L, at);
    bool eq = op == BOP_EQ || op == BOP_NE;
    LocalId il = temp(L, TY_I64, at);
    KirPlace ip = kir_place_local(L->b, il);
    assign(L, ip, rv_use(L, usize_const(L, 0)), s);
    LocalId res = temp(L, TY_BOOL, at);
    KirPlace rp = kir_place_local(L->b, res);
    BlockId head = lower_new_block(L), body = lower_new_block(L), end = lower_new_block(L), done = lower_new_block(L);
    go(L, head, s);
    L->bb = head;
    KirOperand lops[2] = { kir_copy(ip), usize_const(L, type_get(c, u)->n) };
    KirRvalue lt = rv_ops(L, KR_BINARY, TY_BOOL, lops, 2);
    lt.op = BOP_LT;
    branch(L, to_temp(L, lt, at), body, end, s);
    L->bb = body;
    KirPlace ea = kir_place_project(c, L->b, pa, (KirProj){ .kind = KP_INDEX, .a = il }, et);
    KirPlace eb = kir_place_project(c, L->b, pb, (KirProj){ .kind = KP_INDEX, .a = il }, et);
    KirOperand x = kir_copy(ea), y = kir_copy(eb);
    KirOperand ne = compare(L, BOP_NE, et, x, y, at, 1);
    BlockId differ = lower_new_block(L), next = lower_new_block(L);
    branch(L, ne, differ, next, s);
    L->bb = differ;
    KirOperand r = eq ? bool_const(L, op == BOP_NE) : compare(L, strict_op(op), et, x, y, at, 1);
    assign(L, rp, rv_use(L, r), s);
    go(L, done, s);
    L->bb = next;
    KirOperand iops[2] = { kir_copy(ip), usize_const(L, 1) };
    KirRvalue inc = rv_ops(L, KR_BINARY, TY_I64, iops, 2);
    inc.op = BOP_ADD;               /* below the length: never overflows */
    assign(L, ip, inc, s);
    go(L, head, s);
    L->bb = end;
    bool all_equal = op == BOP_EQ || op == BOP_LE || op == BOP_GE;
    assign(L, rp, rv_use(L, bool_const(L, all_equal)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

/* Whether comparing values of type t with `==` (ord false) or `<` (ord
 * true) by their operators can differ from comparing them with the `eq`
 * or `cmp` that derive.c generates, which order floats totally (8.5):
 * whether t reaches a float through the parts that a generated method
 * compares. Conservatively true where unsure, since the structural
 * comparison is always the meaning of the operators (5.4). */
static bool ieee_nominal(Lower *L, TypeId t, bool ord, int depth);

static bool ieee_reaches(Lower *L, TypeId t, bool ord, int depth)
{
    Compiler *c = L->c;
    if (depth > 64)
        return true;
    TypeId u = type_underlying(c, t);
    if (type_is_float(u))
        return true;
    switch (type_kind(c, u)) {
    case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX:
        return type_is_float(type_underlying(c, type_elem(c, u)));
    case TY_ARRAY: case TY_OPTIONAL: case TY_SHARED:
        return ieee_reaches(L, type_elem(c, u), ord, depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, u); i++)
            if (ieee_reaches(L, type_list(c, u)[i], ord, depth + 1))
                return true;
        return false;
    case TY_STRUCT: case TY_ENUM:
        /* An ordering compares the fields by `==` first (5.4), so a field
         * whose `==` is structural decides too. */
        return ieee_nominal(L, u, ord, depth + 1) || (ord && ieee_nominal(L, u, false, depth + 1));
    default:
        return false;
    }
}

/* Whether `==` (ord false) or `<` (ord true) of struct or enum t compares
 * field by field with each field's own operator (5.4: a compare glue)
 * rather than by calling t's method: the method is generated and some
 * field reaches a float. Memoized per type; a type met again while its
 * own answer is pending (a cycle through a `shared`) answers true. */
static bool ieee_nominal(Lower *L, TypeId t, bool ord, int depth)
{
    Compiler *c = L->c;
    TypeKind k = type_kind(c, t);
    if (k != TY_STRUCT && k != TY_ENUM)
        return false;
    U32Map *memo = ord ? &L->kp->ieee_ord : &L->kp->ieee_eq;
    uint32_t v;
    if (u32map_get(memo, t, &v))
        return v != 1;              /* 0 pending, 1 false, 2 true */
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    DeclId md = lookup_method(c, dp->generic ? dp->generic : d,
                              intern(&c->names, ord ? "cmp" : "eq", ord ? 3 : 2));
    if (!md || !c->files.items[decl_get(c, md)->file]->generated || (k == TY_ENUM && dp->base)) {
        u32map_put(&c->arena, memo, t, 1);
        return false;
    }
    if (depth > 64)
        return true;
    u32map_put(&c->arena, memo, t, 0);
    bool r = false;
    if (k == TY_STRUCT) {
        for (uint32_t i = 0; !r && i < dp->count; i++)
            r = ieee_reaches(L, decl_field(c, d, i)->type, ord, depth + 1);
    } else {
        for (uint32_t i = 0; !r && i < dp->count; i++) {
            const Variant *var = decl_variant(c, d, i);
            for (uint32_t f = 0; !r && f < var->field_count; f++)
                r = ieee_reaches(L, c->prog->fields.items[var->first_field + f].type, ord, depth + 1);
        }
    }
    u32map_put(&c->arena, memo, t, r ? 2 : 1);
    return r;
}

/* Whether `a op b` of type t is the structural comparison of a struct or
 * enum with generated methods (ieee_nominal), here: not under the total
 * order of `.eq` and `.cmp`, and not inside generated methods. */
static bool structural_compare(Lower *L, BinaryOp op, TypeId t)
{
    Compiler *c = L->c;
    TypeKind k = type_kind(c, t);
    if ((k != TY_STRUCT && k != TY_ENUM) || L->total || c->files.items[L->ast->file]->generated)
        return false;
    return ieee_nominal(L, t, op != BOP_EQ && op != BOP_NE, 0);
}

/* One step of a lexicographic comparison (op) into the bool rp: when
 * elements ea and eb (of type et) are not equal, rp gets the result and
 * control goes to done; else it goes on in a new block. */
static void compare_step(Lower *L, BinaryOp op, TypeId et, KirPlace ea, KirPlace eb, KirPlace rp,
                         BlockId done, NodeId at, int depth)
{
    Span s = span(L, at);
    bool eq = op == BOP_EQ || op == BOP_NE;
    KirOperand x = kir_copy(ea), y = kir_copy(eb);
    KirOperand ne = compare(L, BOP_NE, et, x, y, at, depth + 1);
    BlockId differ = lower_new_block(L), next = lower_new_block(L);
    branch(L, ne, differ, next, s);
    L->bb = differ;
    KirOperand r = eq ? bool_const(L, op == BOP_NE) : compare(L, strict_op(op), et, x, y, at, depth + 1);
    assign(L, rp, rv_use(L, r), s);
    go(L, done, s);
    L->bb = next;
}

/* `a op b` of a struct or enum t field by field, each field with its own
 * operator (5.4): an enum compares its variants first, then the fields of
 * the variant both hold. pa and pb are places of type t. */
static KirOperand compare_nominal(Lower *L, BinaryOp op, TypeId t, KirPlace pa, KirPlace pb, NodeId at)
{
    Compiler *c = L->c;
    Span s = span(L, at);
    bool eq = op == BOP_EQ || op == BOP_NE;
    bool all_equal = op == BOP_EQ || op == BOP_LE || op == BOP_GE;
    LocalId res = temp(L, TY_BOOL, at);
    KirPlace rp = kir_place_local(L->b, res);
    BlockId done = lower_new_block(L);
    DeclId d = type_decl(c, t);
    uint32_t count = decl_get(c, d)->count;
    if (type_kind(c, t) == TY_STRUCT) {
        for (uint32_t i = 0; i < count; i++) {
            TypeId et = decl_field(c, d, i)->type;
            KirPlace ea = kir_place_project(c, L->b, pa, (KirProj){ .kind = KP_FIELD, .a = i }, et);
            KirPlace eb = kir_place_project(c, L->b, pb, (KirProj){ .kind = KP_FIELD, .a = i }, et);
            compare_step(L, op, et, ea, eb, rp, done, at, 1);
        }
    } else {
        KirRvalue d1 = { .kind = KR_DISCRIMINANT, .type = TY_U32, .place = pa };
        KirRvalue d2 = { .kind = KR_DISCRIMINANT, .type = TY_U32, .place = pb };
        KirOperand ta = to_temp(L, d1, at), tb = to_temp(L, d2, at);
        KirOperand ops[2] = { ta, tb };
        KirRvalue dne = rv_ops(L, KR_BINARY, TY_BOOL, ops, 2);
        dne.op = BOP_NE;
        BlockId differ = lower_new_block(L), same = lower_new_block(L);
        branch(L, to_temp(L, dne, at), differ, same, s);
        L->bb = differ;
        KirOperand r = eq ? bool_const(L, op == BOP_NE) : compare(L, op, TY_U32, ta, tb, at, 1);
        assign(L, rp, rv_use(L, r), s);
        go(L, done, s);
        L->bb = same;
        for (uint32_t v = 0; v < count; v++) {
            Variant var = *decl_variant(c, d, v);
            if (!var.field_count)
                continue;
            KirOperand vops[2] = { ta, kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = v }) };
            KirRvalue is = rv_ops(L, KR_BINARY, TY_BOOL, vops, 2);
            is.op = BOP_EQ;
            BlockId here = lower_new_block(L), other = lower_new_block(L);
            branch(L, to_temp(L, is, at), here, other, s);
            L->bb = here;
            for (uint32_t f = 0; f < var.field_count; f++) {
                TypeId et = c->prog->fields.items[var.first_field + f].type;
                KirProj pj = { .kind = KP_VARIANT_FIELD, .a = v, .b = f };
                compare_step(L, op, et, kir_place_project(c, L->b, pa, pj, et),
                             kir_place_project(c, L->b, pb, pj, et), rp, done, at, 1);
            }
            assign(L, rp, rv_use(L, bool_const(L, all_equal)), s);
            go(L, done, s);
            L->bb = other;
        }
    }
    assign(L, rp, rv_use(L, bool_const(L, all_equal)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

/* `a op b` of tuples or arrays of type t: a call of the type's compare
 * glue (KirCompareGlue), made on first use, so that the code is one
 * function per type and operator however deep the types nest (5.4). */
static KirOperand compare_glue(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at)
{
    Compiler *c = L->c;
    KirProgram *kp = L->kp;
    uint8_t flags = (uint8_t)((L->total ? 1 : 0) | (c->files.items[L->ast->file]->generated ? 2 : 0));
    uint32_t key[3] = { t, (uint32_t)op, flags };
    uint32_t h = hash_bytes(key, sizeof key), head = 0;
    h = h ? h : 1;
    u32map_get(&kp->compare_by_hash, h, &head);
    InstId inst = 0;
    for (uint32_t i = head; i; i = kp->compares.items[i].next) {
        const KirCompareGlue *gl = &kp->compares.items[i];
        if (gl->type == t && gl->op == op && gl->flags == flags) {
            inst = gl->inst;
            break;
        }
    }
    TypeId rt = type_borrow(c, t, false);
    if (!inst) {
        inst = kir_closure_instance(c, kp, KI_COMPARE, 0, 0, kp->compares.len ? kp->compares.len : 1);
        if (!kp->compares.len)
            vec_push(&c->arena, &kp->compares, ((KirCompareGlue){ 0 }));
        vec_push(&c->arena, &kp->compares, ((KirCompareGlue){ t, (uint8_t)op, flags, inst, head }));
        u32map_put(&c->arena, &kp->compare_by_hash, h, kp->compares.len - 1);
        Lower L2 = { 0 };
        L2.c = c;
        L2.kp = kp;
        L2.cb = L->cb;
        L2.field_default = L->field_default;
        L2.r = L->r;
        L2.ast = L->ast;
        L2.ret = TY_BOOL;
        L2.total = L->total;
        L2.b = kir_body_new(c, inst, 0, TY_BOOL);
        L2.b->closing_brace = span(L, at);
        L2.bb = kir_block(c, L2.b);
        KirPlace pp[2];
        for (int i = 0; i < 2; i++) {
            LocalId pl = kir_local(c, L2.b, rt, 0, span(L, at), false);
            L2.b->locals.items[pl].is_param = true;
            L2.b->locals.items[pl].by_pointer = true;
            L2.b->locals.items[pl].by_ref = true;
            L2.b->nparams++;
            pp[i] = kir_place_project(c, L2.b, kir_place_local(L2.b, pl), (KirProj){ .kind = KP_DEREF }, t);
        }
        TypeKind gk = type_kind(c, type_underlying(c, t));
        KirOperand r = gk == TY_ARRAY ? compare_array_loop(&L2, op, t, pp[0], pp[1], at)
                     : gk == TY_STRUCT || gk == TY_ENUM ? compare_nominal(&L2, op, t, pp[0], pp[1], at)
                     : compare_composite(&L2, op, t, kir_copy(pp[0]), kir_copy(pp[1]), at, 0);
        assign(&L2, kir_place_local(L2.b, 0), rv_use(&L2, r), span(L, at));
        kir_terminate(L2.b, L2.bb, (KirTerm){ .kind = KT_RETURN, .span = span(L, at) });
        kir_check_body(c, L2.b);
        check_sizes(c, L2.b);
        vec_push(&c->arena, &kp->bodies, L2.b);
    }
    KirOperand ops[3] = { { .kind = KO_FN, .inst = inst } };
    KirOperand in[2] = { a, b };
    for (int i = 0; i < 2; i++) {
        KirPlace p = aligned_copy(L, operand_place(L, in[i], at), t, at);
        KirRvalue ref = { .kind = KR_REF, .type = rt, .place = p };
        ops[i + 1] = to_temp(L, ref, at);
    }
    TypeId params[2] = { rt, rt };
    uint8_t modes[2] = { 0, 0 };
    ops[0].type = type_fn(c, TY_BOOL, params, modes, 2);
    return to_temp(L, rv_ops(L, KR_CALL, TY_BOOL, ops, 3), at);
}

KirOperand compare(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at,
                          int depth)
{
    Compiler *c = L->c;
    TypeKind k = type_kind(c, type_underlying(c, t));
    if (type_kind(c, t) == TY_DISTINCT) {
        /* A distinct type's own `eq` or `cmp` is what its operators call,
         * whatever its underlying type has (8.3); without one, over a
         * struct, union or enum, that type's (3.3). */
        bool eq = op == BOP_EQ || op == BOP_NE;
        const Decl *dp = decl_get(c, type_decl(c, t));
        DeclId md = lookup_method(c, dp->generic ? dp->generic : type_decl(c, t),
                                  intern(&c->names, eq ? "eq" : "cmp", eq ? 2 : 3));
        /* The method by which t conforms, as the checker's
         * own_comparison finds it. */
        if (md && satisfies(c, decl_get(c, md)->file, t, type_iface(c, 0, eq ? PI_EQ : PI_ORD, NULL, 0))) {
            Res r = { RES_METHOD, md, 0 };
            if (dp->generic)
                r.aux = type_targs(c, dp->targs, decl_get(c, md)->nprefix);
            return method_compare(L, op, r, a, b, at);
        }
        if (k == TY_STRUCT || k == TY_UNION || k == TY_ENUM)
            return compare(L, op, type_underlying(c, t), a, b, at, depth);
    }
    if (k == TY_TUPLE || k == TY_ARRAY)
        return compare_glue(L, op, t, a, b, at);
    if (k == TY_OPTIONAL && depth < 100)
        return compare_optional(L, op, t, a, b, at, depth);
    if (k == TY_SHARED && depth < 100) {
        /* By contents, through the references (5.4). */
        TypeId u = type_underlying(c, t);
        if (type_shared_indirect(c, u)) {
            not_implemented(c, L->ast, at, "comparing `shared dyn` or `shared fn` values");
            return bool_const(L, false);
        }
        KirPlace pa = deref_place(L, operand_place(L, a, at), at);
        KirPlace pb = deref_place(L, operand_place(L, b, at), at);
        return compare(L, op, type_elem(c, u), kir_copy(pa), kir_copy(pb), at, depth + 1);
    }
    if (depth < 100 && structural_compare(L, op, t))
        return compare_glue(L, op, t, a, b, at);
    if (k == TY_STRUCT || k == TY_UNION || k == TY_ENUM) {
        /* An element of an array, tuple or optional that compares through
         * its `eq` or `cmp` (the checker's supports and need_compare): a
         * struct or union, an enum with payloads, or an ordering of an
         * enum. */
        bool eq = op == BOP_EQ || op == BOP_NE, unit = true;
        DeclId d = type_decl(c, t);
        for (uint32_t i = 0; k == TY_ENUM && i < decl_get(c, d)->count; i++)
            if (decl_variant(c, d, i)->payload)
                unit = false;
        if (k != TY_ENUM || !unit || !eq) {
            const Decl *dp = decl_get(c, d);
            DeclId md = lookup_method(c, dp->generic ? dp->generic : d, intern(&c->names, eq ? "eq" : "cmp",
                                                                                eq ? 2 : 3));
            if (md) {
                Res r = { RES_METHOD, md, 0 };
                if (dp->generic)
                    r.aux = type_targs(c, dp->targs, decl_get(c, md)->nprefix);
                return method_compare(L, op, r, a, b, at);
            }
        }
    }
    if (is_simd(L, t) && type_is_float(type_underlying(c, type_elem(c, type_underlying(c, t))))
        && (L->total || c->files.items[L->ast->file]->generated)) {
        /* The `eq` of a vector, matrix or complex value of floats, also
         * through `.eq` on an array or tuple holding one or a derived `eq`
         * (8.3) comparing a field: part by part with the float's `eq`, the
         * total order (8.5). */
        bool saved = L->total;
        L->total = true;
        KirOperand r = compare_simd_parts(L, op, t, a, b, at, depth);
        L->total = saved;
        return r;
    }
    KirOperand ops[2] = { a, b };
    KirRvalue rv = rv_ops(L, KR_BINARY, TY_BOOL, ops, 2);
    rv.op = op;
    if (L->total && type_is_float(type_underlying(c, t)))
        rv.flags = KRF_TOTAL;
    return to_temp(L, rv, at);
}

/* `a op b` of floats by the total order of `cmp` and `eq` (8.5), also
 * as elements of arrays and tuples; of other types, by the operator. */
KirOperand total_compare(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at)
{
    bool saved = L->total;
    L->total = true;
    KirOperand r = compare(L, op, t, a, b, at, 0);
    L->total = saved;
    return r;
}

static bool decl_is_kernel_poly(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    if (!dp || dp->kind != DK_FN) return false;
    const Ast *ast = file_ast(c, dp->file);
    return ast && (ast_node(ast, dp->node)->flags & NF_KERNEL_POLY) != 0;
}

InstId lower_fn_inst(Lower *L, DeclId d, const TypeId *targs, uint32_t ntargs)
{
    if (L->in_kernel && decl_is_kernel_poly(L->c, d))
        return kir_kernel_wrap_instance(L->c, L->kp, d, targs, ntargs);
    return kir_instance(L->c, L->kp, d, targs, ntargs);
}

static BinaryOp kernel_wrap_op(Lower *L, BinaryOp op, TypeId t)
{
    if (!L->in_kernel) return op;
    TypeId u = type_underlying(L->c, t);
    if (is_simd(L, u))
        u = type_underlying(L->c, type_elem(L->c, u));
    if (!type_is_integer(u)) return op;
    if (op == BOP_ADD) return BOP_ADD_WRAP;
    if (op == BOP_SUB) return BOP_SUB_WRAP;
    if (op == BOP_MUL) return BOP_MUL_WRAP;
    return op;
}

KirOperand arith(Lower *L, BinaryOp op, TypeId t, KirOperand a, KirOperand b, NodeId at)
{
    KirOperand ops[2] = { a, b };
    KirRvalue rv = rv_ops(L, KR_BINARY, t, ops, 2);
    rv.op = op;
    rv.flags = (op == BOP_ADD_WRAP || op == BOP_SUB_WRAP || op == BOP_MUL_WRAP) ? 0 : KRF_CHECKED;
    return to_temp(L, rv, at);
}

static bool is_cmp(BinaryOp op)
{
    return op >= BOP_EQ && op <= BOP_GE;
}

/* A value of the predeclared enum `Ordering` (8.5): variant v. */
static KirOperand ordering_const(Lower *L, uint32_t v)
{
    Compiler *c = L->c;
    ConstValue cv = { 0 };
    cv.kind = CV_AGGREGATE;
    cv.mag = v;
    return kir_const(c, L->b, decl_get(c, c->prog->ordering)->type, cv);
}

/* `a.cmp(b)` of integers, floats, `char`s or `bool`s (8.5): Less, Equal or
 * Greater (the variants 0, 1 and 2 of Ordering); floats by the total order. */
KirOperand builtin_cmp(Lower *L, TypeId t, KirOperand a, KirOperand b, NodeId at)
{
    Compiler *c = L->c;
    Span s = span(L, at);
    LocalId r = temp(L, decl_get(c, c->prog->ordering)->type, at);
    KirPlace rp = kir_place_local(L->b, r);
    BlockId less = lower_new_block(L), not_less = lower_new_block(L), greater = lower_new_block(L), equal = lower_new_block(L),
            done = lower_new_block(L);
    branch(L, total_compare(L, BOP_LT, t, a, b, at), less, not_less, s);
    L->bb = less;
    assign(L, rp, rv_use(L, ordering_const(L, 0)), s);
    go(L, done, s);
    L->bb = not_less;
    branch(L, total_compare(L, BOP_GT, t, a, b, at), greater, equal, s);
    L->bb = greater;
    assign(L, rp, rv_use(L, ordering_const(L, 2)), s);
    go(L, done, s);
    L->bb = equal;
    assign(L, rp, rv_use(L, ordering_const(L, 1)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

/* `a op b` through method md of their type t: `eq` for `==` and `!=`,
 * `cmp` for the orderings (8.5). */
static KirOperand method_compare(Lower *L, BinaryOp op, Res res, KirOperand a, KirOperand b, NodeId at)
{
    Compiler *c = L->c;
    DeclId md = res.id;
    TypeId sig = decl_get(c, md)->type;
    const TypeId *targs = NULL;
    uint32_t nt = 0;
    if (res.aux) {
        /* A method of a generic type: the instantiation of 8.2. */
        targs = type_list(c, res.aux);
        nt = type_list_len(c, res.aux);
        sig = type_subst(c, sig, md, targs, nt);
    }
    TypeId rt = type_fn_ret(c, sig);
    KirOperand ops[3] = { { .kind = KO_FN, .type = sig, .inst = kir_instance(c, L->kp, md, targs, nt), .decl = md },
                          a, b };
    KirOperand r = to_temp(L, rv_ops(L, KR_CALL, rt, ops, 3), at);
    if (op == BOP_EQ)
        return r;
    if (op == BOP_NE) {
        KirRvalue nr = rv_ops(L, KR_UNARY, TY_BOOL, &r, 1);
        nr.op = UOP_NOT;
        return to_temp(L, nr, at);
    }
    /* < is Less, <= not Greater, > Greater, >= not Less. */
    uint32_t v = op == BOP_LT || op == BOP_GE ? 0 : 2;
    return compare(L, op == BOP_LT || op == BOP_GT ? BOP_EQ : BOP_NE, rt, r, ordering_const(L, v), at, 0);
}

/* The `clone` method of struct, enum, union or distinct type t, declared
 * or derived, or 0. */
DeclId clone_method(Compiler *c, TypeId t)
{
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM && tk != TY_UNION && tk != TY_DISTINCT)
        return 0;
    DeclId d = type_decl(c, t);
    const Decl *dp = decl_get(c, d);
    Sym clone = intern(&c->names, "clone", 5);
    DeclId md = lookup_method(c, dp->generic ? dp->generic : d, clone);
    /* A `clone` under constraints that this instance's arguments do not
     * satisfy is not this type's: a plain one is copied (8.5). */
    TypeId sig;
    if (md && decl_get(c, md)->nprefix && !type_is_open(c, t) && !find_method(c, FILE_ANY, t, clone, &sig))
        return 0;
    return md;
}

/* The call of t's `clone` method md on the value at place p. */
static KirOperand clone_call(Lower *L, TypeId t, DeclId md, KirPlace p, NodeId at)
{
    Compiler *c = L->c;
    const Decl *dp = decl_get(c, type_decl(c, t));
    TypeId sig = decl_get(c, md)->type;
    const TypeId *targs = NULL;
    uint32_t nt = 0;
    if (dp->generic) {
        TypeId ta = type_targs(c, dp->targs, decl_get(c, md)->nprefix);
        targs = type_list(c, ta);
        nt = type_list_len(c, ta);
        sig = type_subst(c, sig, md, targs, nt);
    }
    KirOperand ops[2] = { { .kind = KO_FN, .type = sig, .inst = kir_instance(c, L->kp, md, targs, nt), .decl = md },
                          kir_copy(p) };
    LocalId r = result_temp(L, t, at);
    assign(L, kir_place_local(L->b, r), rv_ops(L, KR_CALL, type_fn_ret(c, sig), ops, 2), span(L, at));
    return kir_move(kir_place_local(L->b, r));
}

/* `v.clone()` of the value at place p of type t (8.5): a copy of a plain
 * or managed value (retaining), the members of a tuple and the value of an
 * optional cloned one by one, and a struct or enum through its `clone`. */
KirOperand clone_value(Lower *L, TypeId t, KirPlace p, NodeId at, int depth)
{
    Compiler *c = L->c;
    /* (A plain or counted value is copied, unless a part of it declares
     * `clone`, which replaces the copy everywhere, 8.5.) */
    if (!type_clone_declared(c, t) && (!tracked(L, t) || managed(L, t)))
        return own(L, at, kir_copy(p));
    TypeId u = type_underlying(c, t);
    TypeKind k = type_kind(c, u);
    Span s = span(L, at);
    if (depth > 100) {
        not_implemented(c, L->ast, at, "cloning a value nested this deeply");
        return own(L, at, kir_copy(p));
    }
    if (k == TY_TUPLE && u == t) {
        uint32_t n = type_list_len(c, t);
        KirOperand *ops = arena_alloc(KIR_AR(c), (n ? n : 1) * sizeof *ops);
        for (uint32_t i = 0; i < n; i++) {
            TypeId et = type_list(c, t)[i];
            KirPlace ep = kir_place_project(c, L->b, p, (KirProj){ .kind = KP_TUPLE, .a = i }, et);
            ops[i] = clone_value(L, et, ep, at, depth + 1);
        }
        LocalId r = result_temp(L, t, at);
        assign(L, kir_place_local(L->b, r), rv_ops(L, KR_AGGREGATE, t, ops, n), s);
        return kir_move(kir_place_local(L->b, r));
    }
    if (k == TY_ARRAY && u == t) {
        /* Element by element in a loop, so that the code does not grow
         * with the length: into a temporary that owns nothing until the
         * loop is done, then moved into the result as a whole. */
        TypeId et = type_elem(c, t);
        LocalId acc = temp(L, t, at);
        LocalId il = temp(L, TY_I64, at);
        KirPlace ip = kir_place_local(L->b, il);
        assign(L, ip, rv_use(L, usize_const(L, 0)), s);
        BlockId head = lower_new_block(L), body = lower_new_block(L), done = lower_new_block(L);
        go(L, head, s);
        L->bb = head;
        KirOperand lops[2] = { kir_copy(ip), usize_const(L, type_get(c, t)->n) };
        KirRvalue lt = rv_ops(L, KR_BINARY, TY_BOOL, lops, 2);
        lt.op = BOP_LT;
        branch(L, to_temp(L, lt, at), body, done, s);
        L->bb = body;
        KirPlace ep = kir_place_project(c, L->b, p, (KirProj){ .kind = KP_INDEX, .a = il }, et);
        KirOperand v = clone_value(L, et, ep, at, depth + 1);
        assign(L, kir_place_project(c, L->b, kir_place_local(L->b, acc), (KirProj){ .kind = KP_INDEX, .a = il }, et),
               rv_use(L, v), s);
        KirOperand iops[2] = { kir_copy(ip), usize_const(L, 1) };
        KirRvalue inc = rv_ops(L, KR_BINARY, TY_I64, iops, 2);
        inc.op = BOP_ADD;               /* below the length: never overflows */
        assign(L, ip, inc, s);
        go(L, head, s);
        L->bb = done;
        LocalId r = result_temp(L, t, at);
        assign(L, kir_place_local(L->b, r), rv_use(L, kir_move(kir_place_local(L->b, acc))), s);
        return kir_move(kir_place_local(L->b, r));
    }
    if (k == TY_OPTIONAL && u == t) {
        TypeId et = type_elem(c, t);
        KirOperand h = kir_copy(p);
        KirOperand has = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &h, 1), at);
        LocalId r = result_temp(L, t, at);
        KirPlace rp = kir_place_local(L->b, r);
        BlockId some = lower_new_block(L), none = lower_new_block(L), done = lower_new_block(L);
        branch(L, has, some, none, s);
        L->bb = some;
        KirOperand v = clone_value(L, et, kir_place_project(c, L->b, p, (KirProj){ .kind = KP_OPT_VALUE }, et), at,
                                   depth + 1);
        assign(L, rp, rv_ops(L, KR_OPT_SOME, t, &v, 1), s);
        go(L, done, s);
        L->bb = none;
        assign(L, rp, rv_ops(L, KR_OPT_NULL, t, NULL, 0), s);
        go(L, done, s);
        L->bb = done;
        return kir_move(rp);
    }
    DeclId md = clone_method(c, t);
    if (md)
        return clone_call(L, t, md, p, at);
    if (!tracked(L, t))
        return own(L, at, kir_copy(p));
    not_implemented(c, L->ast, at, "cloning this type of value");
    return own(L, at, kir_copy(p));
}

/* The value at place p of type t as `x.clone()` gives it in an instance
 * (8.5): through the type's own `clone`, also a plain type's, or else as
 * clone_value clones it. */
KirOperand clone_elem(Lower *L, TypeId t, KirPlace p, NodeId at)
{
    DeclId md = clone_method(L->c, t);
    return md ? clone_call(L, t, md, p, at) : clone_value(L, t, p, at, 0);
}

/* `v.hash(mut h)` of the value at place p of type t, an array or tuple
 * (8.5): each element's hash in order, an array's in a loop; h is the
 * `&mut Hasher` operand. An element's own `hash` is called: a
 * primitive's from std/hash, a struct's or enum's derived or written
 * one, a reference's target's. */
void hash_value(Lower *L, TypeId t, KirPlace p, KirOperand h, NodeId at, int depth)
{
    Compiler *c = L->c;
    TypeId u = type_underlying(c, t);
    TypeKind k = type_kind(c, u);
    Span s = span(L, at);
    if (depth > 100) {
        not_implemented(c, L->ast, at, "hashing a value nested this deeply");
        return;
    }
    if (k == TY_TUPLE && u == t) {
        for (uint32_t i = 0; i < type_list_len(c, t); i++) {
            TypeId et = type_list(c, t)[i];
            hash_value(L, et, kir_place_project(c, L->b, p, (KirProj){ .kind = KP_TUPLE, .a = i }, et), h, at,
                       depth + 1);
        }
        return;
    }
    if (k == TY_ARRAY && u == t) {
        TypeId et = type_elem(c, t);
        LocalId il = temp(L, TY_I64, at);
        KirPlace ip = kir_place_local(L->b, il);
        assign(L, ip, rv_use(L, usize_const(L, 0)), s);
        BlockId head = lower_new_block(L), body = lower_new_block(L), done = lower_new_block(L);
        go(L, head, s);
        L->bb = head;
        KirOperand lops[2] = { kir_copy(ip), usize_const(L, type_get(c, t)->n) };
        KirRvalue lt = rv_ops(L, KR_BINARY, TY_BOOL, lops, 2);
        lt.op = BOP_LT;
        branch(L, to_temp(L, lt, at), body, done, s);
        L->bb = body;
        hash_value(L, et, kir_place_project(c, L->b, p, (KirProj){ .kind = KP_INDEX, .a = il }, et), h, at,
                   depth + 1);
        KirOperand iops[2] = { kir_copy(ip), usize_const(L, 1) };
        KirRvalue inc = rv_ops(L, KR_BINARY, TY_I64, iops, 2);
        inc.op = BOP_ADD;               /* below the length: never overflows */
        assign(L, ip, inc, s);
        go(L, head, s);
        L->bb = done;
        return;
    }
    if (type_kind(c, t) == TY_SHARED && !type_shared_indirect(c, t)) {
        TypeId et = type_elem(c, t);
        hash_value(L, et, deref_place(L, p, at), h, at, depth + 1);
        return;
    }
    Sym name = intern(&c->names, "hash", 4);
    TypeKind tk = type_kind(c, t);
    DeclId md = 0;
    const TypeId *targs = NULL;
    uint32_t nt = 0;
    TypeId sig = 0;
    if (tk == TY_STRUCT || tk == TY_ENUM || tk == TY_UNION || tk == TY_DISTINCT) {
        DeclId d = type_decl(c, t);
        const Decl *dp = decl_get(c, d);
        md = lookup_method(c, dp->generic ? dp->generic : d, name);
        if (md) {
            sig = decl_get(c, md)->type;
            if (dp->generic) {
                TypeId ta = type_targs(c, dp->targs, decl_get(c, md)->nprefix);
                targs = type_list(c, ta);
                nt = type_list_len(c, ta);
                sig = type_subst(c, sig, md, targs, nt);
            }
        }
    }
    if (!md) {
        DeclId owner = builtin_method_owner(c, t, name);
        md = owner ? lookup_method(c, owner, name) : 0;
        if (md)
            sig = decl_get(c, md)->type;
    }
    if (!md) {
        not_implemented(c, L->ast, at, "hashing this type of value");
        return;
    }
    KirOperand recv;
    if (!tracked(L, t)) {
        /* A plain element is read into a temporary: an element of a
         * packed array has no address of its own. */
        LocalId tl = temp(L, t, at);
        assign(L, kir_place_local(L->b, tl), rv_use(L, kir_copy(p)), s);
        p = kir_place_local(L->b, tl);
    }
    if (lower_param_by_ref(c, md, 0)) {
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_LEND, .type = type_borrow(c, t, false), .place = p };
        recv = to_temp(L, rv, at);
    } else {
        recv = kir_copy(p);
    }
    KirOperand ops[3] = { { .kind = KO_FN, .type = sig, .inst = kir_instance(c, L->kp, md, targs, nt), .decl = md },
                          borrow_recv(L, recv, at), h };
    to_temp(L, rv_ops(L, KR_CALL, TY_VOID, ops, 3), at);
}

/* Binary chains: the left spine is lowered iteratively. */
typedef Vec(NodeId) NodeIdVec;

static void collect_str_concat_parts(Lower *L, NodeId e, NodeIdVec *out)
{
    const Node *n = node(L, e);
    if (n->kind == N_PAREN) {
        collect_str_concat_parts(L, n->a, out);
        return;
    }
    if (n->kind == N_BINARY && (BinaryOp)n->op == BOP_ADD && ntype(L, e) == TY_STR
        && !folded(L, e) && !instance_value(L, e)) {
        collect_str_concat_parts(L, n->a, out);
        collect_str_concat_parts(L, n->b, out);
        return;
    }
    vec_push(&L->c->arena, out, e);
}

static KirOperand lower_binary(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    if (node(L, e)->kind == N_BINARY && (BinaryOp)node(L, e)->op == BOP_ADD
        && ntype(L, e) == TY_STR && !folded(L, e) && !instance_value(L, e)) {
        NodeIdVec parts = { 0 };
        collect_str_concat_parts(L, e, &parts);
        KirOperand *ops = arena_alloc(&c->arena, parts.len * sizeof *ops);
        for (uint32_t i = 0; i < parts.len; i++)
            ops[i] = stable(L, value(L, parts.items[i]), parts.items[i]);
        KirRvalue rv = rv_ops(L, KR_BUF, TY_STR, ops, parts.len);
        rv.op = KB_STR_CONCAT;
        return to_temp(L, rv, e);
    }
    Vec(NodeId) spine = { 0 };
    NodeId x = e;
    while (node(L, x)->kind == N_BINARY && !folded(L, x) && !instance_value(L, x)) {
        vec_push(&c->arena, &spine, x);
        x = node(L, x)->a;
    }
    KirOperand left = value(L, x);
    while (spine.len) {
        NodeId bn = spine.items[--spine.len];
        const Node *n = node(L, bn);
        /* `.<` is `<` with a mask result (3.3). */
        BinaryOp op = bop_base((BinaryOp)n->op);
        Span s = span(L, bn);
        if ((op == BOP_AND || op == BOP_OR || is_cmp(op)) && is_simd(L, ntype(L, bn))) {
            /* Masks combine lane by lane, both sides evaluated; vector
             * comparisons give masks (3.3). */
            left = stable(L, left, bn);
            KirOperand right = value(L, n->b);
            KirOperand ops[2] = { left, right };
            KirRvalue rv = rv_ops(L, KR_BINARY, ntype(L, bn), ops, 2);
            rv.op = op;
            left = to_temp(L, rv, bn);
        } else if (op == BOP_AND || op == BOP_OR) {
            LocalId r = temp(L, TY_BOOL, bn);
            KirPlace rp = kir_place_local(L->b, r);
            assign(L, rp, rv_use(L, left), s);
            BlockId rhs = lower_new_block(L), done = lower_new_block(L);
            if (op == BOP_AND)
                branch(L, kir_copy(rp), rhs, done, s);
            else
                branch(L, kir_copy(rp), done, rhs, s);
            L->bb = rhs;
            KirOperand right = value(L, n->b);
            assign(L, rp, rv_use(L, right), s);
            go(L, done, s);
            L->bb = done;
            left = kir_copy(rp);
        } else {
            left = stable(L, left, bn);
            KirOperand right = value(L, n->b);
            if (L->cb->node_res[bn].kind == RES_METHOD
                && !structural_compare(L, op, L->cb->node_coerce[n->a] ? L->cb->node_coerce[n->a]
                                                                       : ntype(L, n->a))) {
                left = method_compare(L, op, L->cb->node_res[bn], left, stable(L, right, n->b), bn);
            } else if (is_cmp(op)) {
                /* The operands' type after any conversion to an optional
                 * (5.4). */
                TypeId ct = L->cb->node_coerce[n->a] ? L->cb->node_coerce[n->a] : ntype(L, n->a);
                left = compare(L, op, ct, left, right, bn, 0);
            }
            else
                left = arith(L, kernel_wrap_op(L, op, ntype(L, bn)), ntype(L, bn), left, right, bn);
        }
        if (L->cb->node_coerce[bn])
            left = coerce(L, bn, left);
    }
    return left;
}

/* ---- Dynamic dispatch and formatters (DESIGN.md 5.5) ----------------------------------- */

/* Appends n values to KirProgram.paths; returns the first's index. */
static uint32_t add_path(Lower *L, const uint32_t *v, uint32_t n)
{
    KirProgram *kp = L->kp;
    if (!kp->paths.len)
        vec_push(&L->c->arena, &kp->paths, 0);
    uint32_t first = kp->paths.len;
    for (uint32_t i = 0; i < n; i++)
        vec_push(&L->c->arena, &kp->paths, v[i]);
    return first;
}

/* The instance of type t's declared method `name` (of a nominal type, or
 * one std/prelude or std/hash declares for a built-in type), or 0: the checker
 * decided where it is visible, so any constrained method of an element
 * type that conforms only in its own module is found (8.3). */
static InstId method_inst(Lower *L, TypeId t, Sym name)
{
    Compiler *c = L->c;
    TypeId sig;
    DeclId md = find_method(c, FILE_ANY, t, name, &sig);
    if (!md)
        return 0;
    uint32_t np = decl_get(c, md)->nprefix;
    return kir_instance(c, L->kp, md, np ? decl_get(c, type_decl(c, t))->targs : NULL, np);
}

/* The formatter of type t (KirFormatter), made on first use. */
uint32_t formatter(Lower *L, TypeId t, NodeId at, int depth)
{
    Compiler *c = L->c;
    KirProgram *kp = L->kp;
    uint32_t id;
    if (!t) {
        not_implemented(c, L->ast, at, "formatting a value of no type (bhopc bug)");
        return 0;
    }
    if (u32map_get(&kp->formatter_by_type, t, &id))
        return id;
    if (depth > 64) {
        not_implemented(c, L->ast, at, "formatting a type nested this deeply");
        return 0;
    }
    TypeKind tk = type_kind(c, t);
    InstId inst = method_inst(L, t, intern(&c->names, "format", 6));
    if (!inst && tk == TY_DISTINCT) {
        id = formatter(L, type_underlying(c, t), at, depth + 1);
        u32map_put(&c->arena, &kp->formatter_by_type, t, id);
        return id;
    }
    uint32_t n = 0, *elems = NULL;
    if (!inst) {
        switch (tk) {
        case TY_ARRAY: case TY_VECTOR: case TY_MATRIX: case TY_OPTIONAL: {
            TypeId et = type_elem(c, t);
            if (tk == TY_MATRIX)
                et = type_vector(c, et, (uint32_t)(type_get(c, t)->n & 0xFF));
            elems = arena_alloc(&c->arena, sizeof *elems);
            elems[n++] = formatter(L, et, at, depth + 1);
            break;
        }
        case TY_BORROW:
            /* The target (7.3). */
            elems = arena_alloc(&c->arena, sizeof *elems);
            elems[n++] = formatter(L, type_elem(c, t), at, depth + 1);
            break;
        case TY_SHARED:
            /* The object, through the reference (8.3). */
            if (type_shared_indirect(c, t)) {
                not_implemented(c, L->ast, at, "formatting a `shared dyn` value");
                return 0;
            }
            elems = arena_alloc(&c->arena, sizeof *elems);
            elems[n++] = formatter(L, type_elem(c, t), at, depth + 1);
            break;
        case TY_TUPLE: {
            uint32_t len = type_list_len(c, t);
            elems = arena_alloc(&c->arena, (len + 1) * sizeof *elems);
            for (uint32_t i = 0; i < len; i++)
                elems[n++] = formatter(L, type_list(c, t)[i], at, depth + 1);
            break;
        }
        case TY_STRUCT: case TY_UNION: case TY_ENUM:
            /* `Ordering` conforms without a method: it prints the name of
             * its variant. */
            if (tk == TY_ENUM && c->prog->ordering && t == decl_get(c, c->prog->ordering)->type)
                break;
            not_implemented(c, L->ast, at, "formatting this type");
            return 0;
        default:
            break;
        }
    }
    if (!kp->formatters.len)
        vec_push(&c->arena, &kp->formatters, ((KirFormatter){ 0 }));
    KirFormatter f = { t, inst, n ? add_path(L, elems, n) : 0, n };
    vec_push(&c->arena, &kp->formatters, f);
    id = kp->formatters.len - 1;
    u32map_put(&c->arena, &kp->formatter_by_type, t, id);
    return id;
}

static uint32_t vtable_key(Compiler *c, TypeId t, TypeId iface)
{
    TypeId pair[2] = { t, iface };
    return type_targs(c, pair, 2);
}

/* The table of type t for interface iface alone, once the tables of its
 * direct includes are made. */
static uint32_t vtable_one(Lower *L, TypeId t, TypeId iface, NodeId at)
{
    Compiler *c = L->c;
    KirProgram *kp = L->kp;
    TypeId key = vtable_key(c, t, iface);
    uint32_t id;
    if (u32map_get(&kp->vtable_by_key, key, &id))
        return id;
    const TypeId *inc;
    uint32_t ni = iface_direct_includes(c, iface, &inc);
    const Sym *names;
    uint32_t nm = iface_own_methods(c, iface, &names);
    KirSlot *sl = arena_alloc(&c->arena, (ni + nm + 1) * sizeof *sl);
    for (uint32_t i = 0; i < ni; i++) {
        uint32_t sub = 0;
        if (!u32map_get(&kp->vtable_by_key, vtable_key(c, t, inc[i]), &sub)) {
            not_implemented(c, L->ast, at, "this interface in a `dyn` table");
            return 0;
        }
        sl[i] = (KirSlot){ KSL_TABLE, sub };
    }
    const Type *it = type_get(c, iface);
    bool format = (it->flags & TYF_PRED) && it->n == PI_FORMAT;
    for (uint32_t i = 0; i < nm; i++) {
        if (format) {
            sl[ni + i] = (KirSlot){ KSL_FORMAT, formatter(L, t, at, 0) };
            continue;
        }
        TypeId mt = t;
        InstId inst = method_inst(L, mt, names[i]);
        IfaceMethod bm;
        if (!inst && builtin_method_sig(c, FILE_ANY, mt, names[i], &bm)) {
            /* A method the type has built in (8.3), of the predeclared
             * interface or of one the type conforms to through it. */
            const char *nm = sym_text(&c->names, names[i]);
            if (!strcmp(nm, "next")) {
                /* A range is an `Iterator[T]` (5.13). */
                sl[ni + i] = (KirSlot){ KSL_RANGE_NEXT, mt };
                continue;
            }
            if (!strcmp(nm, "format")) {
                sl[ni + i] = (KirSlot){ KSL_FORMAT, formatter(L, t, at, 0) };
                continue;
            }
            const TypeId *targs;
            uint32_t nt;
            DeclId f = builtin_method_fn(c, mt, names[i], bm.type, &targs, &nt);
            if (f)
                inst = kir_instance(c, L->kp, f, targs, nt);
        }
        if (!inst) {
            not_implemented(c, L->ast, at, "this method in a `dyn` table");
            return 0;
        }
        sl[ni + i] = (KirSlot){ KSL_METHOD, inst };
    }
    if (!kp->vtables.len)
        vec_push(&c->arena, &kp->vtables, ((KirVtable){ 0 }));
    KirVtable v = { t, iface, kp->slots.len, ni + nm };
    for (uint32_t i = 0; i < ni + nm; i++)
        vec_push(&c->arena, &kp->slots, sl[i]);
    vec_push(&c->arena, &kp->vtables, v);
    id = kp->vtables.len - 1;
    u32map_put(&c->arena, &kp->vtable_by_key, key, id);
    return id;
}

/* The table of type t for interface iface (KirVtable), made on first use,
 * with the tables of every interface iface includes: those of its include
 * set in postorder, so that each one's includes are made before it, with
 * no recursion however deep the includes go. */
uint32_t vtable(Lower *L, TypeId t, TypeId iface, NodeId at)
{
    Compiler *c = L->c;
    uint32_t id;
    /* In the trial lowering of a generic body, the table of a type that
     * mentions a type parameter is each instantiation's: never emitted,
     * and nothing the KIR checks read. The `dyn` itself, and what it
     * borrows, are lowered as in any body (8.6). */
    if (c->generic_trial && type_is_open(c, t))
        return 1;
    if (u32map_get(&L->kp->vtable_by_key, vtable_key(c, t, iface), &id))
        return id;
    const TypeId *mem;
    const uint32_t *post;
    uint32_t n = iface_members_post(c, iface, &mem, &post);
    for (uint32_t i = 0; i < n; i++)
        if (!vtable_one(L, t, mem[post[i]], at))
            return 0;
    return u32map_get(&L->kp->vtable_by_key, vtable_key(c, t, iface), &id) ? id : 0;
}

uint32_t lower_vtnode(Compiler *c, KirProgram *kp, uint32_t first, uint32_t idx, uint32_t rest)
{
    if (!kp->vtnodes.len)
        vec_push(&c->arena, &kp->vtnodes, ((KirVtNode){ 0, 0, 0 }));
    vec_push(&c->arena, &kp->vtnodes, ((KirVtNode){ first, idx, rest }));
    return kp->vtnodes.len - 1;
}

/* The KirVtNode from interface `from`'s table to `to`'s, made once per
 * pair: the node to the interface that includes `to` on from's include
 * tree, then one step. */
static bool upcast_node(Lower *L, TypeId from, TypeId to, uint32_t *out)
{
    Compiler *c = L->c;
    KirProgram *kp = L->kp;
    struct Step { TypeId to; uint32_t idx; };
    Vec(struct Step) chain = { 0 };
    uint32_t base = 0;
    TypeId m = to;
    while (m != from) {
        TypeId pair[2] = { from, m };
        if (u32map_get(&kp->vtnode_up, type_targs(c, pair, 2), &base))
            break;
        TypeId via;
        uint32_t idx;
        if (!dyn_upcast_step(c, from, m, &via, &idx))
            return false;
        vec_push(&c->arena, &chain, ((struct Step){ m, idx }));
        m = via;
    }
    while (chain.len) {
        struct Step st = chain.items[--chain.len];
        base = lower_vtnode(c, kp, base, st.idx, 0);
        TypeId pair[2] = { from, st.to };
        u32map_put(&c->arena, &kp->vtnode_up, type_targs(c, pair, 2), base);
    }
    *out = base;
    return true;
}

static uint32_t upcast_path(Lower *L, TypeId from, TypeId to, NodeId at)
{
    uint32_t node = 0;
    if (!upcast_node(L, from, to, &node)) {
        not_implemented(L->c, L->ast, at, "this conversion between `dyn` types");
        return 0;
    }
    return node;
}

/* The pair [node, slot] in KirProgram.paths for a dispatch of method
 * name from iface's table: the KirVtNode that reaches the table holding
 * it, and its slot there. Made once per interface and name, each sharing
 * the pair of the include it goes through; 0 if no table holds it. */
static uint32_t call_path(Lower *L, TypeId iface, Sym name)
{
    Compiler *c = L->c;
    KirProgram *kp = L->kp;
    struct Step { TypeId at; uint32_t idx; };
    Vec(struct Step) chain = { 0 };
    uint32_t base = 0, slot = 0, memo;
    TypeId t = iface;
    for (;;) {
        TypeId key2[2] = { t, type_constarg(c, TY_U32, name) };
        TypeId key = type_targs(c, key2, 2);
        if (u32map_get(&kp->vtnode_call, key, &memo)) {
            base = kp->paths.items[memo];
            slot = kp->paths.items[memo + 1];
            if (!chain.len)
                return memo;
            break;
        }
        TypeId next;
        uint32_t idx;
        int r = dyn_call_step(c, t, name, &next, &idx, &slot);
        if (r < 0)
            return 0;
        if (r > 0) {
            uint32_t pr[2] = { 0, slot };
            uint32_t at = add_path(L, pr, 2);
            u32map_put(&c->arena, &kp->vtnode_call, key, at);
            if (!chain.len)
                return at;
            break;
        }
        vec_push(&c->arena, &chain, ((struct Step){ t, idx }));
        t = next;
    }
    uint32_t at = 0;
    while (chain.len) {
        struct Step st = chain.items[--chain.len];
        base = lower_vtnode(c, kp, 0, st.idx, base);
        uint32_t pr[2] = { base, slot };
        at = add_path(L, pr, 2);
        TypeId key2[2] = { st.at, type_constarg(c, TY_U32, name) };
        u32map_put(&c->arena, &kp->vtnode_call, type_targs(c, key2, 2), at);
    }
    return at;
}



/* o converted to the `dyn I` type `to` (8.6): a `dyn J` upcast, or a
 * pointer to a copy of the value, which the conversion freezes (5.1),
 * with its type's table. */
KirOperand to_dyn(Lower *L, NodeId at, KirOperand o, TypeId to)
{
    Compiler *c = L->c;
    if (o.type == TY_NEVER)
        return o;
    TypeId iface = type_elem(c, to);
    if (type_kind(c, o.type) == TY_DYN) {
        if (type_elem(c, o.type) == iface) {
            o.type = to;
            return o;
        }
        KirRvalue rv = rv_ops(L, KR_DYN_UPCAST, to, &o, 1);
        rv.aux = upcast_path(L, type_elem(c, o.type), iface, at);
        return to_temp(L, rv, at);
    }
    /* A part of a parameter passed by reference is pointed to where it
     * is, in the caller: the `dyn I` may be returned (7.5). */
    if (o.kind == KO_COPY && o.place.base_kind == KB_LOCAL && o.place.nproj
        && L->b->locals.items[o.place.base].is_param && L->b->locals.items[o.place.base].by_ref
        && L->b->projs.items[o.place.first_proj].kind == KP_DEREF) {
        bool direct = true;
        for (uint32_t i = 1; i < o.place.nproj && direct; i++) {
            uint8_t pk = L->b->projs.items[o.place.first_proj + i].kind;
            direct = pk == KP_FIELD || pk == KP_TUPLE;
        }
        if (direct) {
            KirRvalue rv = { .kind = KR_DYN, .type = to, .place = o.place };
            rv.aux = vtable(L, o.type, iface, at);
            return to_temp(L, rv, at);
        }
    }
    /* A `dyn mut I` points at the place itself, so calls of `mut self`
     * methods through it change the value, not a copy (8.6). */
    if (o.kind == KO_COPY && type_grants_mut(c, to)) {
        packed_ref(L, o.place, o.type, at);
        KirRvalue rv = { .kind = KR_DYN, .type = to, .place = o.place };
        rv.aux = vtable(L, o.type, iface, at);
        return to_temp(L, rv, at);
    }
    /* The `dyn I` points to a copy of the value, which borrows the
     * value's place (KRF_BORROW): a `dyn I` is a borrow (8.6). */
    LocalId t = temp(L, o.type, at);
    KirRvalue cv = rv_use(L, o);
    if (o.kind == KO_COPY)
        cv.flags |= KRF_BORROW;
    assign(L, kir_place_local(L->b, t), cv, span(L, at));
    KirRvalue rv = { .kind = KR_DYN, .type = to, .place = kir_place_local(L->b, t) };
    rv.aux = vtable(L, o.type, iface, at);
    return to_temp(L, rv, at);
}

/* Whether the runtime prints a value of type t in an `Error` without a
 * formatter (bhop_karg): a primitive scalar or a string. */
static bool runtime_prints(TypeId t)
{
    return type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR || t == TY_ANYERROR;
}

/* An argument `..e` (rule 13 of A.8). */
static bool is_spread(Lower *L, NodeId a)
{
    const Node *n = node(L, a);
    return n->kind == N_RANGE && !n->a && n->b && !(n->flags & NF_INCLUSIVE);
}

/* The `[]dyn I` (type st) that a pack parameter receives (4.2): the
 * arguments `args`, each converted to `dyn I`, in an array of the
 * caller's; or the slice that a spread passes on. */
KirOperand lower_pack(Lower *L, const uint32_t *args, uint32_t n, TypeId st, NodeId at)
{
    Compiler *c = L->c;
    TypeId elem = type_elem(c, st);
    if (n == 1 && is_spread(L, args[0])) {
        NodeId e = node(L, args[0])->b;
        KirOperand o = stable(L, value(L, e), e);
        TypeId from = type_elem(c, type_elem(c, o.type));
        if (from == type_elem(c, elem)) {
            o.type = st;
            return o;
        }
        KirRvalue rv = rv_ops(L, KR_DYN_SLICE, st, &o, 1);
        rv.aux = upcast_path(L, from, type_elem(c, elem), at);
        return to_temp(L, rv, at);
    }
    KirOperand *ops = arena_alloc(KIR_AR(c), (n + 1) * sizeof *ops);
    for (uint32_t i = 0; i < n; i++)
        ops[i] = stable(L, value(L, args[i]), args[i]);
    TypeId at_type = type_array(c, elem, n ? n : 1);
    LocalId arr = temp(L, at_type, at);
    if (n)
        assign(L, kir_place_local(L->b, arr), rv_ops(L, KR_AGGREGATE, at_type, ops, n), span(L, at));
    KirOperand bounds[2] = { usize_const(L, 0), usize_const(L, n) };
    KirRvalue rv = rv_ops(L, KR_SLICE, st, bounds, 2);
    rv.place = kir_place_local(L->b, arr);
    return to_temp(L, rv, at);
}

/* The method `name` of the `dyn I` value recv, called with the operands
 * args (in the modes of the interface's method), returning rt. */
KirOperand dyn_call(Lower *L, KirOperand recv, Sym name, const KirOperand *args, uint32_t na, TypeId rt,
                           bool mut_self, NodeId at)
{
    Compiler *c = L->c;
    uint32_t path = call_path(L, type_elem(c, recv.type), name);
    if (!path) {
        not_implemented(c, L->ast, at, "this method of a `dyn` value");
        return kir_const(c, L->b, rt, (ConstValue){ 0 });
    }
    KirOperand *ops = arena_alloc(KIR_AR(c), (na + 2) * sizeof *ops);
    ops[0] = recv;
    for (uint32_t i = 0; i < na; i++)
        ops[i + 1] = args[i];
    KirRvalue rv = rv_ops(L, KR_DYN_CALL, rt, ops, na + 1);
    rv.aux = path;
    /* A `mut self` method stores into what the receiver refers to (7.5). */
    if (mut_self)
        rv.flags |= KRF_MUT;
    LocalId t = result_temp(L, rt, at);
    assign(L, kir_place_local(L->b, t), rv, span(L, at));
    if (rt == TY_NEVER) {
        terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = span(L, at) });
        dead_block(L);
    }
    return kir_copy(kir_place_local(L->b, t));
}

/* A call of the runtime function `fn` (KS_RUNTIME); aux is the drop glue
 * or (bhop_error_is) the formatter the call needs (DESIGN.md 7.2). */
void runtime_call_aux(Lower *L, const char *fn, const KirOperand *ops, uint32_t n, NodeId at,
                             uint32_t aux)
{
    Compiler *c = L->c;
    KirStmt st = { .kind = KS_RUNTIME, .format = intern(&c->names, fn, strlen(fn)), .span = span(L, at) };
    st.first_op = kir_operands(c, L->b, ops, n);
    st.nops = n;
    st.aux = aux;
    kir_push(c, L->b, L->bb, st);
}

void runtime_call(Lower *L, const char *fn, const KirOperand *ops, uint32_t n, NodeId at)
{
    runtime_call_aux(L, fn, ops, n, at, 0);
}

/* Whether kprint prints a value of type t itself (cgen's emit_kprint):
 * scalars, and arrays, vectors, matrices and complex numbers of them. */
bool kprint_direct(Compiler *c, TypeId t, int depth)
{
    if (depth > 6)
        return false;
    if (type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR || t == TY_ANYERROR)
        return true;
    switch (type_kind(c, t)) {
    case TY_VECTOR: case TY_MATRIX: case TY_COMPLEX:
        return true;
    case TY_ARRAY:
        return kprint_direct(c, type_elem(c, t), depth + 1);
    default:
        return false;
    }
}

/* Whether format string f has a placeholder with a specification. */
bool has_spec(Compiler *c, Sym f)
{
    const char *s = sym_text(&c->names, f);
    uint32_t n = sym_len(&c->names, f);
    for (uint32_t i = 0; i + 1 < n; i++) {
        if (s[i] == '{' && s[i + 1] == '{') {
            i++;
            continue;
        }
        if (s[i] == '{' && s[i + 1] == ':')
            return true;
    }
    return false;
}

/* ---- Calls ------------------------------------------------------------------------- */


/* The index of `d[i]` of a `Deque`, checked against its length at the
 * indexing expression (std.md 3), so that the panic names the caller's
 * line, as list_index_check does for a `List`: the length is the sizes of
 * its two lists, `front` and `back` (std/prelude's deque.bhop). */
static void deque_index_check(Lower *L, KirPlace dp, KirOperand i, NodeId at)
{
    Compiler *c = L->c;
    if (type_underlying(c, i.type) != TY_I64)
        return;
    KirOperand part[2];
    for (uint32_t f = 0; f < 2; f++) {
        TypeId lt = decl_field(c, type_decl(c, dp.type), f)->type;
        KirPlace lp = kir_place_project(c, L->b, dp, (KirProj){ .kind = KP_FIELD, .a = f }, lt);
        part[f] = kir_copy(kir_place_project(c, L->b, lp, (KirProj){ .kind = KP_FIELD, .a = 1 }, TY_I64));
    }
    KirOperand ops[2] = { i, arith(L, BOP_ADD, TY_I64, part[0], part[1], at) };
    KirStmt st = { .kind = KS_CHECK_BOUNDS, .span = span(L, at) };
    st.first_op = kir_operands(c, L->b, ops, 2);
    st.nops = 2;
    kir_push(c, L->b, L->bb, st);
}

/* `a[i]` of a type that conforms to `Index[T]` (5.7): the target of the
 * reference `a.at(i)` returns, or `a.at_mut(i)` for a place that is not
 * only read, as a List element is reached through a mutable slice
 * (index_place). The receiver is passed as a method call passes it, and
 * marked as one is (7.6). */
static KirPlace user_index_place(Lower *L, NodeId e, const SeqCaps *sc)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    NodeId recv = n->a, arg = ast_list(L->ast, n->b)[0];
    bool want_mut = !L->reading && !L->sharing;
    KirPlace bp = place_of(L, recv);
    /* A distinct type's `at` and `at_mut` are those of the type it is
     * over, on the same value (3.3, seq_caps); IndexMut[T] includes
     * Index[T]. */
    TypeId bt = sc->as;
    const Decl *tp = decl_get(c, type_decl(c, bt));
    bool by_mut = want_mut && sc->at_mut;
    DeclId md = by_mut ? sc->at_mut : sc->at;
    TypeId sig = by_mut ? sc->at_mut_sig : sc->at_sig;
    TypeId et = ntype(L, e);
    if (!md || type_kind(c, sig) != TY_FN) {
        not_implemented(c, L->ast, e, "this indexing");
        return kir_place_local(L->b, temp(L, et, e));
    }
    uint32_t np = decl_get(c, md)->nprefix;
    KirOperand ops[3];
    ops[0] = (KirOperand){ .kind = KO_FN, .type = sig, .inst = kir_instance(c, L->kp, md, np ? tp->targs : NULL, np),
                           .decl = md };
    Param self = { .type = type_fn_param(c, sig, 0), .mode = type_fn_param_mode(c, sig, 0) };
    KirOperand ro;
    if (self.mode == PM_MUT) {
        packed_ref(L, bp, self.type, recv);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, self.type, true), .place = bp };
        ro = to_temp(L, rv, recv);
    } else if (lower_param_by_ref(c, md, 0)) {
        packed_ref(L, bp, self.type, recv);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_LEND, .type = type_borrow(c, self.type, false), .place = bp };
        ro = to_temp(L, rv, recv);
    } else {
        ro = kir_copy(bp);
    }
    ops[1] = self.mode == PM_BORROW ? borrow_recv(L, ro, recv) : stable(L, ro, recv);
    ops[2] = stable(L, value(L, arg), arg);
    if (c->prog->deque_decl && std_container(c, bt) == c->prog->deque_decl)
        deque_index_check(L, bp, ops[2], e);
    TypeId rt = type_fn_ret(c, sig);
    LocalId t = result_temp(L, rt, e);
    /* The place stays reserved until it is first used, as a List's
     * element reached through its mutable slice is (5.1, 7.3). */
    KirRvalue call = rv_ops(L, KR_CALL, rt, ops, 3);
    if (by_mut)
        call.flags |= KRF_RESERVE;
    assign(L, kir_place_local(L->b, t), call, span(L, e));
    return kir_place_project(c, L->b, kir_place_local(L->b, t), (KirProj){ .kind = KP_DEREF },
                             type_elem(c, rt));
}

/* An argument for parameter p. */
static KirPlace lent_place(Lower *L, NodeId e);

KirOperand lent_value(Lower *L, NodeId e) { return value(L, e); }

static KirPlace lent_place(Lower *L, NodeId e) { return place_of(L, e); }

/* Lowers e into result place rp (unless it never completes) and jumps to
 * done. */
static void lower_into(Lower *L, NodeId e, KirPlace rp, bool has_result, BlockId done)
{
    KirOperand o;
    if (node(L, e)->kind == N_BLOCK) {
        const Node *n = node(L, e);
        uint32_t mark = L->defers.len;
        for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++)
            lower_stmt(L, ast_list(L->ast, n->a)[i]);
        if (!n->b) {
            run_defers(L, mark, DM_NORMAL, e);
            L->defers.len = mark;
            go(L, done, span(L, e));
            return;
        }
        o = value(L, n->b);
        if (L->cb->node_coerce[e])
            o = coerce(L, e, o);
        /* The value moves out before the block's locals and temporaries
         * are destroyed. */
        if (has_result && o.type != TY_NEVER && ntype(L, e) != TY_NEVER)
            assign(L, rp, rv_use(L, own(L, n->b, o)), span(L, e));
        else if (L->defers.len > mark)
            o = stable(L, o, e);
        run_defers(L, mark, DM_NORMAL, e);
        L->defers.len = mark;
        go(L, done, span(L, e));
        return;
    } else {
        o = value(L, e);
    }
    if (has_result && o.type != TY_NEVER && ntype(L, e) != TY_NEVER)
        assign(L, rp, rv_use(L, own(L, e, o)), span(L, e));
    go(L, done, span(L, e));
}

static KirOperand lower_if_expr(Lower *L, NodeId e)
{
    const Node *n = node(L, e);
    TypeId t = ntype(L, e);
    bool has = t != TY_NEVER && t != TY_VOID;
    LocalId r = has ? result_temp(L, t, e) : temp(L, TY_VOID, e);
    KirPlace rp = kir_place_local(L->b, r);
    BlockId done = lower_new_block(L);
    Span s = span(L, e);
    for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
        const Node *arm = node(L, ast_list(L->ast, n->a)[i]);
        uint32_t mark = L->defers.len;
        KirOperand cond = value(L, arm->a);
        flush_temps(L, mark, arm->a);
        BlockId yes = lower_new_block(L), no = lower_new_block(L);
        branch(L, cond, yes, no, s);
        L->bb = yes;
        lower_into(L, arm->b, rp, has, done);
        L->bb = no;
    }
    lower_into(L, n->b, rp, has, done);
    L->bb = done;
    if (!has) {
        if (t == TY_NEVER) {
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
            dead_block(L);
        }
        return kir_const(L->c, L->b, t, (ConstValue){ 0 });
    }
    return kir_copy(rp);
}

/* Emits the test of pattern p against place v: continues in a new current
 * block when it matches, and jumps to `fail` otherwise. */
/* The place of the present value inside optional place v. */
static KirPlace opt_value(Lower *L, KirPlace v)
{
    return kir_place_project(L->c, L->b, v, (KirProj){ .kind = KP_OPT_VALUE }, type_elem(L->c, v.type));
}

/* Tests that optional place v holds a value: continues in a new current
 * block when it does, and jumps to `fail` otherwise. */
static void test_some(Lower *L, KirPlace v, BlockId fail, Span s, NodeId at)
{
    KirOperand o = kir_copy(v);
    KirOperand some = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &o, 1), at);
    BlockId yes = lower_new_block(L);
    branch(L, some, yes, fail, s);
    L->bb = yes;
}

/* Place v of pattern p after the lifting through optionals that the
 * checker recorded (check_match.c, check_pattern): the levels it looks
 * through are tested present when `fail` is given. */
static KirPlace lift_pattern(Lower *L, NodeId p, KirPlace v, BlockId fail)
{
    TypeId target = L->cb->node_coerce[p];
    if (!target)
        return v;
    for (int i = 0; i < 100 && v.type != target && type_kind(L->c, v.type) == TY_OPTIONAL; i++) {
        if (fail)
            test_some(L, v, fail, span(L, p), p);
        v = opt_value(L, v);
    }
    return v;
}

/* The value (ok) or error place of error union place v. */
static KirPlace err_part(Lower *L, KirPlace v, bool ok)
{
    Compiler *c = L->c;
    return kir_place_project(c, L->b, v, (KirProj){ .kind = ok ? KP_ERR_VALUE : KP_ERR_ERROR },
                             ok ? type_elem(c, v.type) : type_err(c, v.type));
}

/* The error at place ep of a union that is left behind: moved out, so
 * that an error held out of line leaves its block (DESIGN.md 5.6). */
static KirOperand take_error(Lower *L, KirPlace ep)
{
    return tracked(L, ep.type) ? kir_move(ep) : kir_copy(ep);
}

/* The value of value variant `variant` of enum place v (3.3): the one
 * field of its payload; v itself for any other variant, whose pattern
 * binds the whole payload. */
static KirPlace value_of_variant(Lower *L, KirPlace v, uint32_t variant)
{
    Compiler *c = L->c;
    TypeId et = type_underlying(c, v.type);
    Variant *var = decl_variant(c, type_decl(c, et), variant);
    if (!var->valued)
        return v;
    KirPlace pl = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_PAYLOAD, .a = variant },
                                    type_payload(c, type_decl(c, et), variant));
    return kir_place_project(c, L->b, pl, (KirProj){ .kind = KP_FIELD, .a = 0 },
                             c->prog->fields.items[var->first_field].type);
}

static void test_pattern(Lower *L, NodeId p, KirPlace v, BlockId fail, int depth)
{
    Compiler *c = L->c;
    const Node *n = node(L, p);
    Span s = span(L, p);
    if (depth > 200)
        return;
    v = lift_pattern(L, p, v, fail);
    switch (n->kind) {
    case N_PAT_NULL: {
        KirOperand o = kir_copy(v);
        KirOperand some = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &o, 1), p);
        BlockId yes = lower_new_block(L);
        branch(L, some, fail, yes, s);
        L->bb = yes;
        return;
    }
    case N_PAT_PATH: case N_PAT_DOT: {
        Res r = L->cb->node_res[p];
        if (r.kind != RES_VARIANT)
            return;
        if (type_kind(c, v.type) == TY_ERRUNION) {
            /* `ok(p)` (0), `err(p)` (1) */
            KirOperand o = kir_copy(v);
            KirOperand is_err = to_temp(L, rv_ops(L, KR_ERR_IS_ERR, TY_BOOL, &o, 1), p);
            BlockId yes = lower_new_block(L);
            if (r.id == 0)
                branch(L, is_err, fail, yes, s);
            else
                branch(L, is_err, yes, fail, s);
            L->bb = yes;
            if (n->b)
                test_pattern(L, n->b, err_part(L, v, r.id == 0), fail, depth + 1);
            return;
        }
        TypeId et = type_underlying(c, v.type);
        KirOperand ok;
        if (type_c_enum_int(c, et)) {
            Decl *d = decl_get(c, type_decl(c, et));
            (void)d;
            __int128 val = decl_variant(c, type_decl(c, et), r.id)->value;
            ConstValue cv = { .kind = CV_INT, .neg = val < 0 };
            cv.mag = val < 0 ? (unsigned __int128)(-(val + 1)) + 1 : (unsigned __int128)val;
            KirOperand ops[2] = { kir_copy(v), kir_const(c, L->b, v.type, cv) };
            KirRvalue rv = rv_ops(L, KR_BINARY, TY_BOOL, ops, 2);
            rv.op = BOP_EQ;
            ok = to_temp(L, rv, p);
        } else {
            KirOperand tag;
            if (depth == 0 && L->has_match_tag) {
                tag = L->match_tag;
            } else {
                KirRvalue drv = { .kind = KR_DISCRIMINANT, .type = TY_U32, .place = v };
                tag = to_temp(L, drv, p);
            }
            KirOperand ops[2] = { tag, kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = r.id }) };
            KirRvalue rv = rv_ops(L, KR_BINARY, TY_BOOL, ops, 2);
            rv.op = BOP_EQ;
            ok = to_temp(L, rv, p);
        }
        BlockId yes = lower_new_block(L);
        branch(L, ok, yes, fail, s);
        L->bb = yes;
        if (n->b && type_kind(c, et) == TY_ENUM)
            test_pattern(L, n->b, value_of_variant(L, v, r.id), fail, depth + 1);
        return;
    }
    case N_PAT_LIT: {
        KirOperand k = const_operand(L, v.type, L->cb->node_const[n->a], p, 0);
        KirOperand ok = compare(L, BOP_EQ, v.type, kir_copy(v), k, p, 0);
        BlockId yes = lower_new_block(L);
        branch(L, ok, yes, fail, s);
        L->bb = yes;
        return;
    }
    case N_PAT_RANGE: {
        KirOperand lo = kir_const(c, L->b, v.type, L->cb->node_const[n->a]);
        KirOperand hi = kir_const(c, L->b, v.type, L->cb->node_const[n->b]);
        KirOperand ok1 = compare(L, BOP_GE, v.type, kir_copy(v), lo, p, 0);
        BlockId mid = lower_new_block(L);
        branch(L, ok1, mid, fail, s);
        L->bb = mid;
        KirOperand ok2 = compare(L, BOP_LE, v.type, kir_copy(v), hi, p, 0);
        BlockId yes = lower_new_block(L);
        branch(L, ok2, yes, fail, s);
        L->bb = yes;
        return;
    }
    case N_PAT_TUPLE: {
        TypeId t = type_underlying(c, v.type);
        for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
            KirPlace ev = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_TUPLE, .a = i },
                                            type_list(c, t)[i]);
            test_pattern(L, ast_list(L->ast, n->a)[i], ev, fail, depth + 1);
        }
        return;
    }
    default:
        return;
    }
}

/* ---- Moving matches (6.6) ---- */

/* The type of the part of a value of type t that projection pj reaches. */
static TypeId proj_type(Lower *L, TypeId t, const KirProj *pj)
{
    Compiler *c = L->c;
    TypeId u = type_underlying(c, t);
    switch (pj->kind) {
    case KP_TUPLE:
        return pj->a < type_list_len(c, u) ? type_list(c, u)[pj->a] : 0;
    case KP_FIELD:
        if (type_kind(c, u) == TY_STRUCT)
            return decl_field(c, type_decl(c, u), pj->a)->type;
        if (type_kind(c, u) == TY_PAYLOAD) {
            Variant *var = decl_variant(c, (DeclId)type_get(c, u)->a, (uint32_t)type_get(c, u)->n);
            return c->prog->fields.items[var->first_field + pj->a].type;
        }
        return 0;
    case KP_PAYLOAD:
        return type_payload(c, type_decl(c, u), pj->a);
    case KP_OPT_VALUE: case KP_ERR_VALUE: case KP_DEREF:
        return type_elem(c, u);
    case KP_ERR_ERROR:
        return type_err(c, u);
    default:
        return 0;
    }
}

static bool same_path(const KirBody *b, KirPlace x, KirPlace y)
{
    if (x.base_kind != y.base_kind || x.base != y.base || x.nproj != y.nproj)
        return false;
    for (uint32_t i = 0; i < x.nproj; i++) {
        const KirProj *p = &b->projs.items[x.first_proj + i], *q = &b->projs.items[y.first_proj + i];
        if (p->kind != q->kind || p->a != q->a || p->b != q->b)
            return false;
    }
    return true;
}

/* Place q of the value a moving match owns, as a place of an owner from
 * which q can be moved out on its own: q itself, unless its path goes
 * into the payload of an enum, optional or error union. That value holds
 * nothing but the payload, so it is moved out of its owner as a whole,
 * and the payload out of it into a temporary that owns it, once per arm
 * (take_keys). */
static KirPlace taken(Lower *L, KirPlace q, NodeId at)
{
    Compiler *c = L->c;
    uint32_t w = q.nproj;
    for (uint32_t i = q.nproj; i-- > 0;) {
        uint8_t k = L->b->projs.items[q.first_proj + i].kind;
        if (k != KP_FIELD && k != KP_TUPLE) {
            w = i;
            break;
        }
    }
    if (w == q.nproj || q.base_kind != KB_LOCAL)
        return q;
    KirPlace cont = kir_place_local(L->b, q.base);
    for (uint32_t i = 0; i < w; i++) {
        KirProj pj = L->b->projs.items[q.first_proj + i];
        cont = kir_place_project(c, L->b, cont, pj, proj_type(L, cont.type, &pj));
    }
    KirProj wp = L->b->projs.items[q.first_proj + w];
    TypeId inner_t = proj_type(L, cont.type, &wp);
    KirPlace key = kir_place_project(c, L->b, cont, wp, inner_t);
    LocalId t2 = 0;
    for (uint32_t i = 0; i < L->take_keys.len && !t2; i++)
        if (same_path(L->b, L->take_keys.items[i], key))
            t2 = L->take_owners.items[i];
    if (!t2) {
        Span s = span(L, at);
        KirPlace from = taken(L, cont, at);
        KirOperand mv = from.nproj ? own_implicit(L, at, kir_copy(from)) : kir_move(from);
        LocalId t = owning_temp(L, cont.type, at);
        assign(L, kir_place_local(L->b, t), rv_use(L, mv), s);
        t2 = owning_temp(L, inner_t, at);
        KirPlace in = kir_place_project(c, L->b, kir_place_local(L->b, t), wp, inner_t);
        assign(L, kir_place_local(L->b, t2), rv_use(L, wp.kind == KP_ERR_ERROR ? take_error(L, in) : kir_copy(in)), s);
        if (L->b->locals.items[t].flag)
            assign(L, kir_place_local(L->b, L->b->locals.items[t].flag), rv_use(L, bool_const(L, false)), s);
        vec_push(&c->arena, &L->take_keys, key);
        vec_push(&c->arena, &L->take_owners, t2);
    }
    KirPlace r = kir_place_local(L->b, t2);
    for (uint32_t i = w + 1; i < q.nproj; i++) {
        KirProj pj = L->b->projs.items[q.first_proj + i];
        r = kir_place_project(c, L->b, r, pj, proj_type(L, r.type, &pj));
    }
    return r;
}

/* A binding of a moving match (6.6): a local that owns its part of the
 * value the match owns, at place v of it, moved out. */
static LocalId owned_binding(Lower *L, NodeId p, const LocalInfo *li, KirPlace v)
{
    KirPlace src = taken(L, v, p);
    KirOperand mv = src.nproj ? own_implicit(L, p, kir_copy(src)) : kir_move(src);
    LocalId b = kir_local(L->c, L->b, li->type, li->name, span(L, p), true);
    make_owner(L, b, true);
    assign(L, kir_place_local(L->b, b), rv_use(L, mv), span(L, p));
    return b;
}

/* Binds the names of pattern p, which matched place v. */
static void bind_pattern(Lower *L, NodeId p, KirPlace v, int depth)
{
    Compiler *c = L->c;
    const Node *n = node(L, p);
    if (depth > 200)
        return;
    v = lift_pattern(L, p, v, 0);
    if ((n->kind == N_PAT_PATH || n->kind == N_PAT_DOT) && L->cb->node_res[p].kind == RES_VARIANT
        && type_kind(c, v.type) == TY_ERRUNION) {
        if (n->b)
            bind_pattern(L, n->b, err_part(L, v, L->cb->node_res[p].id == 0), depth + 1);
        return;
    }
    if (n->kind == N_PAT_TUPLE) {
        TypeId t = type_underlying(c, v.type);
        for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
            KirPlace ev = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_TUPLE, .a = i },
                                            type_list(c, t)[i]);
            bind_pattern(L, ast_list(L->ast, n->a)[i], ev, depth + 1);
        }
        return;
    }
    if (n->kind != N_PAT_PATH && n->kind != N_PAT_DOT)
        return;
    if (L->cb->node_res[p].kind == RES_VARIANT && n->b && type_kind(c, type_underlying(c, v.type)) == TY_ENUM
        && decl_variant(c, type_decl(c, type_underlying(c, v.type)), L->cb->node_res[p].id)->valued) {
        /* `V(p)` of a value variant: p binds in its value (6.6). */
        bind_pattern(L, n->b, value_of_variant(L, v, L->cb->node_res[p].id), depth + 1);
        return;
    }
    uint32_t aux = L->cb->node_res[p].aux;
    if (!aux)
        return;
    uint32_t l = aux - 1;
    const LocalInfo *li = &L->cb->locals.items[l];
    if (li->kind == LK_PAYLOAD) {
        if (!L->move_bind) {
            /* The binding refers to the payload through a reference to
             * the matched place, which it borrows while it is live (7.3). */
            TypeId rt = type_borrow(c, v.type, L->mut_bind);
            KirRvalue rv = { .kind = KR_REF, .flags = L->mut_bind ? KRF_MUT : 0, .type = rt, .place = v };
            /* A mutable one named, so that its loan is active from here
             * (not two-phase), as below. */
            LocalId h = L->mut_bind ? kir_local(c, L->b, rt, li->name, span(L, p), false) : temp(L, rt, p);
            assign(L, kir_place_local(L->b, h), rv, span(L, p));
            v = kir_place_project(c, L->b, kir_place_local(L->b, h), (KirProj){ .kind = KP_DEREF }, v.type);
        }
        L->payload[l] = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_PAYLOAD,
                                          .a = L->cb->node_res[p].id }, li->type);
        if (L->move_bind && tracked(L, li->type))
            L->payload[l] = kir_place_local(L->b, owned_binding(L, p, li, L->payload[l]));
        return;
    }
    /* A binding borrows from the matched place (6.6). The place does not
     * change while the binding is live (7.3), so the binding is a copy
     * marked KRF_BORROW, which the borrow checker treats as a borrow of
     * the place; in `match (move s)`, a move. A payload binding (above)
     * refers to the place. */
    if (L->mut_bind && !L->move_bind) {
        /* `match (mut e)`: the binding is its part of the matched place,
         * through a mutable reference to it. */
        TypeId rt = type_borrow(c, v.type, true);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = rt, .place = v };
        /* Named, so that its loan is active from here (not two-phase):
         * a call such as `xs.push(xs.len())` reborrows through it. */
        LocalId h = kir_local(c, L->b, rt, li->name, span(L, p), false);
        assign(L, kir_place_local(L->b, h), rv, span(L, p));
        L->payload[l] = kir_place_project(c, L->b, kir_place_local(L->b, h), (KirProj){ .kind = KP_DEREF }, v.type);
        return;
    }
    if (L->move_bind && tracked(L, li->type)) {
        L->lmap[l] = owned_binding(L, p, li, v);
        return;
    }
    LocalId kl = kir_local(c, L->b, li->type, li->name, span(L, p), false);
    L->lmap[l] = kl;
    KirRvalue rv = rv_use(L, kir_copy(v));
    rv.flags |= KRF_BORROW;     /* borrows the matched place (7.3) */
    assign(L, kir_place_local(L->b, kl), rv, span(L, p));
}

static KirPlace scrutinee_place(Lower *L, NodeId e, NodeId at);

/* The operand of a moving match or `if let` (6.6): moved into a
 * temporary that the match owns until the end of its statement, which
 * destroys what the chosen arm does not take. */
static KirPlace moving_operand(Lower *L, NodeId e)
{
    TypeId t = ntype(L, e);
    if (!tracked(L, t))
        return scrutinee_place(L, e, e);
    KirOperand o = own_implicit(L, e, value(L, e));
    LocalId m = owning_temp(L, t, e);
    assign(L, kir_place_local(L->b, m), rv_use(L, o), span(L, e));
    return kir_place_local(L->b, m);
}

/* Binds pattern p of an arm of a moving match against v, the value the
 * match owns: each binding of an owned part owns it. */
static void move_bindings(Lower *L, NodeId p, KirPlace v)
{
    L->move_bind = true;
    L->take_keys.len = L->take_owners.len = 0;
    bind_pattern(L, p, v, 0);
    L->move_bind = false;
}

/* ---- Errors and deferred statements ------------------------------------------------- */

/* The KIR local of checker local l, created on first use: a `catch` or
 * `errdefer` binding. */
static LocalId bind_local(Lower *L, uint32_t l, NodeId at)
{
    const LocalInfo *li = &L->cb->locals.items[l];
    LocalId kl = kir_local(L->c, L->b, li->type, li->name, span(L, at), false);
    L->lmap[l] = kl;
    return kl;
}

/* Whether error *ev is its type's cancellation error, `E.cancelled()`
 * (8.5, 11.3), into *flag: always for a struct without fields, by the
 * variant for an enum; returns 0 (no flag) for other types. */
static uint32_t cancel_flag(Lower *L, KirOperand *ev, NodeId at, KirOperand *flag)
{
    Compiler *c = L->c;
    TypeId t = ev->type;
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM)
        return 0;
    const Decl *d = decl_get(c, type_decl(c, t));
    if (tk == TY_ENUM && d->base)
        return 0;
    InstId mi = method_inst(L, t, intern(&c->names, "cancelled", 9));
    if (!mi)
        return 0;
    if (tk == TY_STRUCT) {
        if (d->count)
            return 0;
        *flag = kir_const(c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = 1 });
        return 1;
    }
    DeclId md = L->kp->instances.items[mi].fn;
    KirOperand f = { .kind = KO_FN, .type = decl_get(c, md)->type, .inst = mi, .decl = md };
    LocalId cv = temp(L, t, at);
    assign(L, kir_place_local(L->b, cv), rv_ops(L, KR_CALL, t, &f, 1), span(L, at));
    /* A moved error is read where it is, so that an error held out of
     * line passes on its block (5.6). */
    if (ev->kind != KO_MOVE)
        *ev = stable(L, *ev, at);
    KirPlace ep = place_of_operand(L, *ev, at);
    KirRvalue d1 = { .kind = KR_DISCRIMINANT, .type = TY_U32, .place = ep };
    KirRvalue d2 = { .kind = KR_DISCRIMINANT, .type = TY_U32, .place = kir_place_local(L->b, cv) };
    KirOperand ops[2] = { to_temp(L, d1, at), to_temp(L, d2, at) };
    KirRvalue eq = rv_ops(L, KR_BINARY, TY_BOOL, ops, 2);
    eq.op = BOP_EQ;
    *flag = to_temp(L, eq, at);
    return 1;
}

/* Error ev at node `at`: propagation preserves its type; explicit
 * conversion to Error uses RES_TYPE (9.5). */

static KirOperand convert_error(Lower *L, NodeId at, KirOperand ev, TypeId to)
{
    return convert_error_res(L, at, L->cb->node_res[at], ev, to);
}

/* The conversion r the checker recorded (error_conv_into) of error ev
 * into type to, at node at. */
KirOperand convert_error_res(Lower *L, NodeId at, Res r, KirOperand ev, TypeId to)
{
    Compiler *c = L->c;
    if (r.kind == RES_TYPE && ev.type != to) {
        /* The error moves into the Error's heap copy, with its
         * formatter, its destruction and its type's identity (9.5). A
         * second operand says whether it is its type's cancellation error
         * (11.3), which a `fail_fast` scope replaces (bhop_karg.cancel). */
        KirOperand eops[2];
        uint32_t ne = 1;
        if (!c->generic_trial && to == TY_ANYERROR)
            ne += cancel_flag(L, &ev, at, &eops[1]);
        ev = own(L, at, ev);
        eops[0] = ev;
        KirRvalue rv = rv_ops(L, KR_TO_ERROR, to, eops, ne);
        if (to == TY_ANYERROR || !runtime_prints(ev.type)) {
            rv.aux = formatter(L, ev.type, at, 0);
            uint32_t glue = drop_glue(L, ev.type, 0);
            if (glue > UINT16_MAX)
                not_implemented(c, L->ast, at, "this many types with destruction");
            rv.op = (uint16_t)glue;
        }
        return own(L, at, to_temp(L, rv, at));
    }
    return ev;
}

/* Records `at` in the trace of the error in _0 (9.8): a new trace, or
 * (from != NULL) the continuation of from's, the T ! E that an unwrap of `try` passes on. */
static void trace_at(Lower *L, Span s, const KirOperand *from)
{
    KirStmt st = { .kind = KS_TRACE, .place = ret_place(L), .span = s };
    if (from) {
        st.first_op = kir_operands(L->c, L->b, from, 1);
        st.nops = 1;
    }
    kir_push(L->c, L->b, L->bb, st);
}

/* The function computing the default of field fi, a call (4.4), made on
 * first use: a body of its own, in the file of the field's declaration,
 * called by each literal that leaves the field out. */
static InstId default_instance(Lower *L, uint32_t fi)
{
    Compiler *c = L->c;
    uint32_t found;
    if (u32map_get(&L->kp->default_by_field, fi + 1, &found))
        return found;
    const CheckedBody *pb = L->r->field_call[fi];
    const Field *f = &c->prog->fields.items[fi];
    InstId inst = kir_closure_instance(c, L->kp, KI_DEFAULT, pb->fn, 0, fi);
    u32map_put(&c->arena, &L->kp->default_by_field, fi + 1, inst);
    Lower L2 = { 0 };
    L2.c = c;
    L2.kp = L->kp;
    L2.cb = pb;
    L2.field_default = L->field_default;
    L2.r = L->r;
    L2.ast = file_ast(c, pb->file);
    L2.ret = f->type;
    L2.b = kir_body_new(c, inst, pb->fn, f->type);
    uint32_t nl = pb->locals.len + 1;
    L2.lmap = arena_alloc(&c->arena, nl * sizeof *L2.lmap);
    L2.caught = arena_alloc(&c->arena, nl * sizeof *L2.caught);
    L2.payload = arena_alloc(&c->arena, nl * sizeof *L2.payload);
    Span sp = ast_span(L2.ast, f->default_value);
    L2.b->closing_brace = sp;
    L2.bb = kir_block(c, L2.b);
    KirOperand v = own(&L2, f->default_value, value(&L2, f->default_value));
    assign(&L2, kir_place_local(L2.b, 0), rv_use(&L2, v), sp);
    kir_terminate(L2.b, L2.bb, (KirTerm){ .kind = KT_RETURN, .span = sp });
    kir_check_body(c, L2.b);
    check_sizes(c, L2.b);
    vec_push(&c->arena, &L->kp->bodies, L2.b);
    return inst;
}

/* `math.try_as[T](x)` (std.md 13.3), written in place: the conversion of
 * `as` with null where a check would trap. */
KirOperand lower_try_as(Lower *L, NodeId e, NodeId arg)
{
    Span s = span(L, e);
    TypeId rt = ntype(L, e);
    KirOperand x = stable(L, value(L, arg), arg);
    LocalId res = temp(L, rt, e);
    KirRvalue cv = rv_ops(L, KR_CAST, rt, &x, 1);
    cv.op = KC_TRY;
    assign(L, kir_place_local(L->b, res), cv, s);
    return kir_copy(kir_place_local(L->b, res));
}

/* Whether entry d does anything at an exit in `mode`: an `errdefer`
 * runs only at exits that may return an error. */
static bool cleanup_runs(const DeferEntry *d, DeferMode mode)
{
    if (d->out_param_drop)
        return mode != DM_NORMAL;
    return d->drop || d->dead || d->back || !d->err || mode != DM_NORMAL;
}

/* Lowers the cleanup of entry d at an exit in `mode` into the current
 * block, with L->defers holding the entries below d (defers inside the
 * deferred statement nest below it). */
static void run_one(Lower *L, const DeferEntry *d, DeferMode mode, NodeId at)
{
    Compiler *c = L->c;
    if (d->out_param_drop) {
        if (mode == DM_NORMAL)
            return;
        BlockId after = 0;
        if (mode == DM_DYNAMIC) {
            KirOperand r0 = kir_copy(ret_place(L));
            KirOperand is_err = to_temp(L, rv_ops(L, KR_ERR_IS_ERR, TY_BOOL, &r0, 1), at);
            BlockId run = lower_new_block(L);
            after = lower_new_block(L);
            branch(L, is_err, run, after, span(L, at));
            L->bb = run;
        }
        LocalId fl = L->b->locals.items[d->drop].flag;
        if (fl) {
            BlockId do_drop = lower_new_block(L);
            BlockId done = lower_new_block(L);
            branch(L, kir_copy(kir_place_local(L->b, fl)), do_drop, done, span(L, at));
            L->bb = do_drop;
            TypeId et = type_elem(c, L->b->locals.items[d->drop].type);
            KirPlace dp = kir_place_project(c, L->b, kir_place_local(L->b, d->drop),
                                            (KirProj){ .kind = KP_DEREF }, et);
            drop_place(L, dp, 0, span(L, at));
            assign(L, kir_place_local(L->b, fl), rv_use(L, bool_const(L, false)), span(L, at));
            go(L, done, span(L, at));
            L->bb = done;
        }
        if (after) {
            go(L, after, span(L, at));
            L->bb = after;
        }
        return;
    }
    if (d->drop) {
        /* Destruction runs at every exit (7.4), by the drop flag. */
        drop_local(L, d->drop, span(L, at));
        return;
    }
    if (d->dead) {
        /* The end of a local's scope, for the borrow checker. */
        KirStmt st = { .kind = KS_STORAGE_DEAD, .local = d->dead, .span = span(L, at) };
        kir_push(c, L->b, L->bb, st);
        return;
    }
    if (d->back) {
        /* A copied `mut` operand of a `match`, an `if let` or a `for`
         * goes back to its place when the statement ends (7.4). */
        Span s = span(L, at);
        KirPlace p = d->back_place;
        bool owned = needs_drop(L, p.type);
        if (owned)
            drop_place(L, p, 0, s);
        assign(L, p, rv_use(L, owned ? kir_move(kir_place_local(L->b, d->back))
                                     : kir_copy(kir_place_local(L->b, d->back))), s);
        return;
    }
    if (!cleanup_runs(d, mode))
        return;
    BlockId after = 0;
    if (d->err && mode == DM_DYNAMIC) {
        KirOperand r0 = kir_copy(ret_place(L));
        KirOperand is_err = to_temp(L, rv_ops(L, KR_ERR_IS_ERR, TY_BOOL, &r0, 1), at);
        BlockId run = lower_new_block(L);
        after = lower_new_block(L);
        branch(L, is_err, run, after, span(L, d->node));
        L->bb = run;
    }
    if (d->err) {
        Res r = L->cb->node_res[d->node];
        if (r.kind == RES_LOCAL) {
            LocalId kl = bind_local(L, r.id, d->node);
            KirPlace ep = kir_place_project(c, L->b, ret_place(L),
                                            (KirProj){ .kind = KP_ERR_ERROR }, type_err(c, L->ret));
            assign(L, kir_place_local(L->b, kl), rv_use(L, kir_copy(ep)), span(L, d->node));
        }
    }
    /* Cleanup code is never cancelled (11.3). */
    runtime_call(L, "bhop_cleanup_enter", NULL, 0, d->node);
    lower_block(L, d->stmt);
    runtime_call(L, "bhop_cleanup_leave", NULL, 0, d->node);
    if (after) {
        go(L, after, span(L, d->node));
        L->bb = after;
    }
}

/* Runs the deferred statements of L->defers from index `from` up, the
 * last first (6.8), inline: the normal end of a block or a statement,
 * which only its own code reaches. Exits that jump out of scopes go
 * through the shared ladders instead (ladder). */
static void run_defers(Lower *L, uint32_t from, DeferMode mode, NodeId at)
{
    Compiler *c = L->c;
    uint32_t len = L->defers.len;
    if (from >= len)
        return;
    uint32_t n = len - from;
    DeferEntry *saved = arena_alloc(KIR_AR(c), n * sizeof *saved);
    memcpy(saved, &L->defers.items[from], n * sizeof *saved);
    for (uint32_t j = n; j-- > 0;) {
        L->defers.len = from + j;
        run_one(L, &saved[j], mode, at);
    }
    memcpy(&L->defers.items[from], saved, n * sizeof *saved);
    L->defers.len = len;
}

/* The rung of entry d towards `target` in `mode`, or 0. An entry has a
 * rung per target its exits reach: the function's returns and the loops
 * that `break` or `continue` leave it. */
static BlockId rung_find(Lower *L, const DeferEntry *d, DeferMode mode, BlockId target)
{
    for (uint32_t r = d->rungs; r; r = L->rungs.items[r].next)
        if (L->rungs.items[r].target == target && L->rungs.items[r].mode == mode)
            return L->rungs.items[r].block;
    return 0;
}

/* The cleanup ladder of an exit (6.8, 7.4; DESIGN.md 5.2): the block that
 * runs the entries of L->defers from `bottom` up, the last first, as an
 * exit in `mode`, and then goes to `target`. Each entry's cleanup is
 * lowered once per (target, mode) into a rung that goes on to the rung
 * of the entry below it; every exit leaving the entry towards that target
 * jumps to the same rung. An exit walks down only to the first entry that
 * already has its rung, so the work over a body is the number of rungs,
 * not exits times entries. Owners are destroyed through their drop flags,
 * so one rung serves exits where the owner holds a value and exits where
 * it was moved out. */
static BlockId ladder(Lower *L, uint32_t bottom, DeferMode mode, BlockId target, NodeId at)
{
    Compiler *c = L->c;
    uint32_t top = L->defers.len, i = top;
    BlockId below = target;
    while (i > bottom) {
        BlockId b = rung_find(L, &L->defers.items[i - 1], mode, target);
        if (b) {
            below = b;
            break;
        }
        i--;
    }
    if (i == top)
        return below;
    uint32_t n = top - i;
    DeferEntry *saved = arena_alloc(KIR_AR(c), n * sizeof *saved);
    memcpy(saved, &L->defers.items[i], n * sizeof *saved);
    BlockId bb = L->bb;
    if (!L->rungs.len)
        vec_push(&c->arena, &L->rungs, ((Rung){ 0 }));
    for (uint32_t j = 0; j < n; j++) {
        DeferEntry *d = &saved[j];
        if (cleanup_runs(d, mode)) {
            BlockId rb = lower_new_block(L);
            L->bb = rb;
            L->defers.len = i + j;
            run_one(L, d, mode, at);
            go(L, below, span(L, at));
            below = rb;
        }
        vec_push(&c->arena, &L->rungs, ((Rung){ target, (uint8_t)mode, below, d->rungs }));
        d->rungs = L->rungs.len - 1;
    }
    memcpy(&L->defers.items[i], saved, n * sizeof *saved);
    L->defers.len = top;
    L->bb = bb;
    return below;
}

/* Destroys the temporaries scheduled since `mark` (5.1): at the end of a
 * statement, or once a condition is evaluated. */
static void flush_temps(Lower *L, uint32_t mark, NodeId at)
{
    run_defers(L, mark, DM_NORMAL, at);
    L->defers.len = mark;
}

/* The function's return block for a success or for an error, made on
 * first use: every return jumps to it after its cleanup. */
static BlockId return_block(Lower *L, bool error, NodeId at)
{
    if (L->ret_block[error])
        return L->ret_block[error];
    BlockId b = lower_new_block(L), bb = L->bb;
    uint32_t mark = L->defers.len;
    L->bb = b;
    if (L->blk) {
        /* A block leaves the enclosing function: its call stops (5.15). */
        assign(L, L->blk_code, rv_use(L, kir_const(L->c, L->b, TY_U32, (ConstValue){ .kind = CV_INT,
                                                                                .mag = BLK_RETURN })), span(L, at));
        assign(L, kir_place_local(L->b, 0), rv_use(L, bool_const(L, false)), span(L, at));
    }
    terminate(L, (KirTerm){ .kind = KT_RETURN, .is_err_ret = error, .span = span(L, at) });
    /* Temporaries of the clauses are never destroyed: the function has
     * returned. */
    L->defers.len = mark;
    L->bb = bb;
    L->ret_block[error] = b;
    return b;
}

/* Returns from the function with _0 already set. The current block is
 * then terminated: callers continue in a new one. */
/* An exit that leaves the entries of L->defers from `bottom` up first
 * waits for the tasks of the `scope` blocks it leaves, innermost first,
 * before their cleanup runs (11.2). */
/* An exit other than the block's end (`early`) cancels the scope first
 * (11.3). An error exit of a `fail_fast` scope in a function whose error
 * type is `Error` passes _0, whose cancellation error the scope replaces
 * with the error it recorded. */
static void leave_task_scopes(Lower *L, uint32_t bottom, NodeId at, bool early, DeferMode mode)
{
    Compiler *c = L->c;
    for (uint32_t i = L->task_scopes.len; i-- > 0;) {
        const TaskScope *ts = &L->task_scopes.items[i];
        if (ts->defers <= bottom)
            break;
        KirOperand ops[3] = { kir_copy(kir_place_local(L->b, ts->handle)),
                              kir_const(c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = early }) };
        uint32_t n = 2;
        if (ts->fail_fast && mode != DM_NORMAL && type_kind(c, L->ret) == TY_ERRUNION
            && type_err(c, L->ret) == TY_ANYERROR) {
            KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, L->ret, true),
                              .place = ret_place(L) };
            ops[n++] = to_temp(L, ref, at);
        }
        /* Located at the `scope` statement, where a replaced error's
         * trace continues (11.3). */
        runtime_call(L, "bhop_task_scope_end", ops, n, ts->node);
    }
}

void do_return(Lower *L, DeferMode mode, NodeId at)
{
    leave_task_scopes(L, 0, at, true, mode);
    BlockId target = return_block(L, mode == DM_ERROR, at);
    go(L, ladder(L, 0, mode, target, at), span(L, at));
}

/* Returns error ev (already of the function's error type) from the
 * function: `fail` (from NULL) or `try` passing on the error union from. */
static void return_error_at(Lower *L, KirOperand ev, NodeId at, Span s, const KirOperand *from)
{
    /* An error moved out of a union passes on directly: an error held out
     * of line with its block (DESIGN.md 5.6). */
    bool part = ev.kind == KO_MOVE && ev.place.nproj
                && L->b->projs.items[ev.place.first_proj + ev.place.nproj - 1].kind == KP_ERR_ERROR;
    KirOperand e1 = part ? ev : stable(L, ev, at);
    KirRvalue rv = rv_ops(L, KR_ERR_FAIL, L->ret, &e1, 1);
    /* The glue a new block holds (cgen, emit_errbox_new). */
    if (type_error_boxed(L->c, type_err(L->c, L->ret))) {
        uint32_t glue = drop_glue(L, type_err(L->c, L->ret), 0);
        if (glue > UINT16_MAX)
            not_implemented(L->c, L->ast, at, "this many types with destruction");
        rv.op = (uint16_t)glue;
    }
    assign(L, ret_place(L), rv, s);
    trace_at(L, s, from);
    do_return(L, DM_ERROR, at);
}

static void return_error(Lower *L, KirOperand ev, NodeId at, const KirOperand *from)
{
    return_error_at(L, ev, at, span(L, at), from);
}

/* `return e;` (or `return;` when e is 0) at statement or node at; also
 * the body `=> e` of a function literal, which is lowered exactly as
 * `return e;` (5.11): the value is consumed by own(), so a move out of a
 * capture or a borrowed parameter is `move-out-of-place`, and the
 * `move` parameters are destroyed on the way out. */
static void lower_return(Lower *L, NodeId e, NodeId at)
{
    Compiler *c = L->c;
    Span sp = span(L, at);
    DeferMode mode = DM_NORMAL;
    bool eu = type_kind(c, L->ret) == TY_ERRUNION;
    if (e) {
        KirOperand v = value(L, e);
        if (ntype(L, e) == TY_NEVER)
            return;
        if (L->ret != TY_VOID && L->ret != TY_NEVER)
            assign(L, ret_place(L), rv_use(L, own(L, e, v)), sp);
        /* `return u` of an error union may return an error. */
        if (eu && !L->cb->node_coerce[e])
            mode = DM_DYNAMIC;
    } else if (eu) {
        assign(L, ret_place(L), rv_ops(L, KR_ERR_OK, L->ret, NULL, 0), sp);
    }
    do_return(L, mode, at);
    dead_block(L);
}

/* Whether function d is the member `name` of `Error` that std/prelude
 * declares (error.bhop). */
bool error_member(Lower *L, DeclId d, const char *name)
{
    const Decl *dp = decl_get(L->c, d);
    if (dp->generic)
        dp = decl_get(L->c, dp->generic);
    return dp->owner && dp->owner == L->c->prog->error_owner && !strcmp(sym_text(&L->c->names, dp->name), name);
}

static void lower_fail(Lower *L, NodeId s)
{
    KirOperand ev = value(L, node(L, s)->a);
    if (ntype(L, node(L, s)->a) == TY_NEVER)
        return;
    /* `catch (e) fail e` passes the caught error on, unchanged, and
     * continues its trace (9.8); any other `fail` starts a new one. A
     * explicit conversion to `Error` at the `fail` still
     * passes on the same error, as `try` does. */
    NodeId x = node(L, s)->a;
    while (node(L, x)->kind == N_PAREN)
        x = node(L, x)->a;
    /* So does one that wraps it by `Error.from` and `context` (9.8). */
    NodeId y = x;
    for (;;) {
        const Node *yn = node(L, y);
        if (yn->kind == N_PAREN) {
            y = yn->a;
            continue;
        }
        if (yn->kind != N_CALL)
            break;
        Res cr = L->cb->node_res[yn->a];
        if (cr.kind == RES_METHOD && error_member(L, cr.id, "context")) {
            NodeId callee = yn->a;
            if (node(L, callee)->kind == N_INDEX)
                callee = node(L, callee)->a;
            y = node(L, callee)->a;
            continue;
        }
        if (cr.kind == RES_DECL && error_member(L, cr.id, "from") && ast_list_len(L->ast, yn->b) == 1) {
            y = ast_list(L->ast, yn->b)[0];
            continue;
        }
        break;
    }
    KirOperand from;
    bool cont = false;
    /* A capture of a `catch (e)` binding by a function literal is not the
     * caught union of the literal's body: caught[] holds the enclosing
     * body's local, so the guard is the same as payload[]'s. */
    if (node(L, y)->kind == N_NAME && L->cb->node_res[y].kind == RES_LOCAL
        && L->caught[L->cb->node_res[y].id]
        && !(L->captured && L->captured[L->cb->node_res[y].id])) {
        from = kir_copy(kir_place_local(L->b, L->caught[L->cb->node_res[y].id]));
        cont = true;
    }
    /* The error moves into the result (9.3). */
    ev = own(L, x, ev);
    return_error(L, convert_error(L, s, ev, type_err(L->c, L->ret)), s, cont ? &from : NULL);
    dead_block(L);
}

/* The place of the operand o (of expression e) of an unwrap, `??` or `catch`,
 * which uses it by value (7.2): a value that is moved moves into a
 * temporary that owns nothing, and each way the operator goes moves its
 * parts on or destroys them. */
static KirPlace consumed_place_impl(Lower *L, NodeId e, KirOperand o, NodeId at, bool require_marker)
{
    if (!tracked(L, o.type))
        return operand_place(L, o, at);
    o = own_impl(L, e, o, require_marker);
    LocalId t = temp(L, o.type, at);
    assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, at));
    return kir_place_local(L->b, t);
}

static KirPlace consumed_place(Lower *L, NodeId e, KirOperand o, NodeId at)
{
    return consumed_place_impl(L, e, o, at, true);
}

/* A copy of the part `part` of a consumed operand, moved into a result
 * temporary that owns it when it is moved. */
static KirOperand take_part(Lower *L, KirPlace part, NodeId at)
{
    if (!tracked(L, part.type))
        return kir_copy(part);
    LocalId r = owning_temp(L, part.type, at);
    assign(L, kir_place_local(L->b, r), rv_use(L, kir_copy(part)), span(L, at));
    return kir_copy(kir_place_local(L->b, r));
}

/* The span of the last token of e: the location of an unwrap of `try`
 * (9.3) and of `a!` (5.5). */
static Span end_span(Lower *L, NodeId e)
{
    Span s = span(L, e);
    if (s.end > s.start + 1) {
        s.start = s.end - 1;
        source_line_col(L->c, s.file, s.start, &s.line, &s.col);
    }
    return s;
}

static KirOperand lower_expr_raw(Lower *L, NodeId e);

static KirOperand unwrap_result(Lower *L, NodeId e, KirOperand o, Span s, Res cr)
{
    Compiler *c = L->c;
    KirPlace v = consumed_place(L, e, o, e);
    KirOperand ov = kir_copy(v);
    KirOperand is_err = to_temp(L, rv_ops(L, KR_ERR_IS_ERR, TY_BOOL, &ov, 1), e);
    BlockId bad = lower_new_block(L), good = lower_new_block(L);
    branch(L, is_err, bad, good, s);
    L->bb = bad;
    /* The error moves out of v: on as it is,
     * or into an `Error` (convert_error), which takes over the block
     * of an error held out of line (DESIGN.md 5.6). */
    KirPlace ep = err_part(L, v, false);
    KirOperand ev = take_error(L, ep);
    KirOperand from = kir_copy(v);
    return_error_at(L, convert_error_res(L, e, cr, ev, type_err(c, L->ret)), e, s, &from);
    L->bb = good;
    TypeId t = type_elem(c, v.type);
    if (t == TY_VOID || t == TY_NEVER)
        return kir_const(c, L->b, t, (ConstValue){ 0 });
    return take_part(L, err_part(L, v, true), e);
}

/* An unwrap of `try` (9.3): e, which the checker typed as its success
 * value, is lowered as the error union it is; each layer that holds an
 * error returns it, converted, with a trace entry at e's last token. */
static KirOperand lower_unwrap(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Unwrap *u = body_unwrap(L->cb, e);
    if (!u) {
        not_implemented(c, L->ast, e, "this unwrap of `try`");
        return kir_const(c, L->b, ntype(L, e), (ConstValue){ 0 });
    }
    TypeId st = L->cb->node_type[e], sc = L->cb->node_coerce[e];
    NodeId was = L->raw_unwrap;
    L->cb->node_type[e] = u->raw;
    L->cb->node_coerce[e] = 0;
    L->raw_unwrap = e;
    KirOperand o = lower_expr_raw(L, e);
    L->cb->node_type[e] = st;
    L->cb->node_coerce[e] = sc;
    L->raw_unwrap = was;
    Span s = end_span(L, e);
    for (uint32_t i = 0; i < u->layers && type_kind(c, o.type) == TY_ERRUNION; i++) {
        o = unwrap_result(L, e, o, s, u->conv[i]);
    }
    return o;
}

/* The value inside the optional place of a, for `a!` or a chain link
 * `a?` (5.5) e, once a is tested non-null. A null link goes to the
 * chain's exit; a null `a!` panics `unwrap-null` at its `!` in place, as
 * an index out of bounds does (KS_CHECK_SOME), so no edge leaves the
 * expression for it and what is live there ends only once (OC12). */
static KirPlace tested_payload(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    KirPlace base = place_of(L, n->a);
    if ((n->flags & NF_CHAIN) && L->chain_exit) {
        test_some(L, base, L->chain_exit, span(L, e), e);
        return opt_value(L, base);
    }
    KirOperand o = kir_copy(base);
    KirOperand some = to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &o, 1), e);
    KirStmt st = { .kind = KS_CHECK_SOME, .span = end_span(L, e) };
    st.first_op = kir_operands(c, L->b, &some, 1);
    st.nops = 1;
    kir_push(c, L->b, L->bb, st);
    return opt_value(L, base);
}

/* The place of `a!`, or of a chain link `a?` (5.5): the payload, reached
 * through a reference made once, as an `if let` payload binding is
 * (bind_pattern). What follows continues from the reference, so a chain
 * or a run of `!` costs one test and one reference per link, never the
 * path from its root again (OC12). The reference is a name of the
 * payload (KRF_NAME): what is reached through it is the payload's own
 * place, whose fields are separate places (7.3), and the name keeps the
 * payload in place while it lives (7.3, 7.6). A name is no borrow (the
 * borrow checker gives it no mutability), so it is typed `&T` also when
 * the payload is written through it. A payload that a pointer could not reach aligned,
 * inside a `@packed` struct (4.7), is the place itself: a packed struct
 * holds only plain values, so no long path goes through one. */
static KirPlace named_payload(Lower *L, NodeId e, KirPlace v)
{
    Compiler *c = L->c;
    if (misaligned(L, v, v.type))
        return v;
    TypeId rt = type_borrow(c, v.type, false);
    KirRvalue rv = { .kind = KR_REF, .flags = KRF_NAME, .type = rt, .place = v };
    LocalId h = temp(L, rt, e);
    assign(L, kir_place_local(L->b, h), rv, span(L, e));
    return kir_place_project(c, L->b, kir_place_local(L->b, h), (KirProj){ .kind = KP_DEREF }, v.type);
}

static KirPlace unwrap_place(Lower *L, NodeId e)
{
    return named_payload(L, e, tested_payload(L, e));
}

/* `a!` as a value: a copy of its place. A payload that is moved is read
 * in the optional itself, which own() then moves out of a when the value
 * is consumed (5.5, 7.2); nothing continues from such a value. */
static KirOperand lower_unwrap_value(Lower *L, NodeId e)
{
    TypeId t = ntype(L, e);
    if (tracked(L, t) && !managed(L, t))
        return kir_copy(tested_payload(L, e));
    KirPlace v = tested_payload(L, e);
    if (managed(L, t) && v.base_kind == KB_LOCAL && v.nproj == 1
        && L->b->projs.items[v.first_proj].kind == KP_OPT_VALUE) {
        const KirLocal *lc = &L->b->locals.items[v.base];
        if (lc->owner && !lc->user && !lc->is_param) {
            /* A fresh optional temporary (e.g. list.pop()) owns its
             * payload until this statement ends. Hand that ownership to
             * the payload, as for an owned unwrap, instead of retaining
             * it and destroying a second copy. The null check above
             * still sees the optional's owner; afterwards consumed_place
             * moves it whole before take_part installs the new owner.
             * Source bindings and projected/borrowed places still copy. */
            KirPlace whole = kir_place_local(L->b, v.base);
            KirPlace from = consumed_place(L, node(L, e)->a, kir_copy(whole), e);
            return take_part(L, opt_value(L, from), e);
        }
    }
    return kir_copy(named_payload(L, e, v));
}

/* An optional chain (5.5): its value wrapped in an optional, or `null`
 * from a null link. */
static KirOperand lower_chain(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    TypeId t = ntype(L, e);
    bool has = t != TY_VOID && t != TY_NEVER;
    LocalId r = has ? result_temp(L, t, e) : 0;
    BlockId none = lower_new_block(L), done = lower_new_block(L), was = L->chain_exit;
    Span s = span(L, e);
    L->chain_exit = none;
    KirOperand v = value(L, n->a);
    L->chain_exit = was;
    if (has && v.type != TY_NEVER) {
        v = own(L, n->a, v);
        if (v.type != t)
            /* The wrapped value is a fresh temporary, moved on into r. */
            v = own(L, e, to_temp(L, rv_ops(L, KR_OPT_SOME, t, &v, 1), e));
        assign(L, kir_place_local(L->b, r), rv_use(L, v), s);
    }
    go(L, done, s);
    L->bb = none;
    if (has)
        assign(L, kir_place_local(L->b, r),
               rv_use(L, kir_const(c, L->b, t, (ConstValue){ .kind = CV_AGGREGATE })), s);
    go(L, done, s);
    L->bb = done;
    if (!has)
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    return kir_copy(kir_place_local(L->b, r));
}

/* `a ?? b` (5.10) */
static KirOperand lower_coalesce(Lower *L, NodeId e)
{
    const Node *n = node(L, e);
    TypeId t = ntype(L, e);
    KirOperand o = value(L, n->a);
    KirPlace v = consumed_place(L, n->a, o, e);
    LocalId r = result_temp(L, t, e);
    KirPlace rp = kir_place_local(L->b, r);
    BlockId none = lower_new_block(L), done = lower_new_block(L);
    Span s = span(L, e);
    test_some(L, v, none, s, e);
    KirOperand pv = t == v.type ? kir_copy(v) : kir_copy(opt_value(L, v));
    assign(L, rp, rv_use(L, pv), s);
    go(L, done, s);
    L->bb = none;
    KirOperand d = value(L, n->b);
    if (ntype(L, n->b) != TY_NEVER && d.type != TY_NEVER)
        assign(L, rp, rv_use(L, own(L, n->b, d)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

/* `e catch v`, `e catch (x) handler` (9.4) */
static KirOperand lower_catch(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    TypeId t = ntype(L, e);
    bool has = t != TY_VOID && t != TY_NEVER;
    KirOperand o = value(L, n->a);
    KirPlace v = consumed_place(L, n->a, o, e);
    LocalId r = has ? result_temp(L, t, e) : temp(L, TY_VOID, e);
    KirPlace rp = kir_place_local(L->b, r);
    KirOperand ov = kir_copy(v);
    KirOperand is_err = to_temp(L, rv_ops(L, KR_ERR_IS_ERR, TY_BOOL, &ov, 1), e);
    BlockId bad = lower_new_block(L), good = lower_new_block(L), done = lower_new_block(L);
    Span s = span(L, e);
    branch(L, is_err, bad, good, s);
    L->bb = good;
    if (has) {
        KirOperand sv = kir_copy(err_part(L, v, true));
        /* An expected `?T` makes the `catch` a `?T` (9.4): the success
         * value is wrapped. */
        assign(L, rp, sv.type == t ? rv_use(L, sv) : rv_ops(L, KR_OPT_SOME, t, &sv, 1), s);
    }
    go(L, done, s);
    L->bb = bad;
    Res br = L->cb->node_res[e];
    if (n->b && br.kind == RES_LOCAL) {
        /* The binding owns the error (7.2). */
        LocalId kl = bind_local(L, br.id, e);
        make_owner(L, kl, true);
        assign(L, kir_place_local(L->b, kl), rv_use(L, take_error(L, err_part(L, v, false))), s);
        /* The union itself, for the trace of a `fail e` in the handler
         * (9.8): the place v may be assigned again before it. */
        LocalId u = temp(L, v.type, e);
        assign(L, kir_place_local(L->b, u), rv_use(L, kir_copy(v)), s);
        L->caught[br.id] = u;
    } else if (tracked(L, v.type)) {
        drop_place(L, err_part(L, v, false), 0, s);
    }
    if (node(L, n->c)->kind == N_BLOCK) {
        lower_block(L, n->c);
        if (!has) {
            /* For `void ! E`, a catch block may complete normally (9.4),
             * discarding or handling the error and continuing with `void`. */
            go(L, done, s);
        } else {
            /* For non-void `T ! E`, the handler must not complete (9.4):
             * kir_check_body reports a reachable end. */
            Span hb = span(L, n->c);
            uint32_t line, col;
            source_line_col(c, hb.file, hb.end - 1, &line, &col);
            Span hs = { hb.file, hb.end - 1, hb.end, line, col };
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .implicit = true, .span = hs });
        }
    } else {
        KirOperand d = value(L, n->c);
        if (has && ntype(L, n->c) != TY_NEVER && d.type != TY_NEVER)
            assign(L, rp, rv_use(L, own(L, n->c, d)), s);
        go(L, done, s);
    }
    L->bb = done;
    if (!has)
        return kir_const(c, L->b, t, (ConstValue){ 0 });
    return kir_copy(rp);
}

/* The place a `match` or `if let` tests and binds (DESIGN.md 5.2). */
static KirPlace scrutinee_place(Lower *L, NodeId e, NodeId at)
{
    KirPlace v = place_of(L, e);
    /* A place inside a `@packed` struct, which is plain (4.7), is matched
     * on an aligned copy: tests and bindings take its address. */
    if (misaligned(L, v, v.type))
        return aligned_copy(L, v, v.type, at);
    if (v.base_kind == KB_LOCAL && L->b->locals.items[v.base].user && tracked(L, v.type)) {
        /* The operand is used where it is written, before any pattern
         * reads it: a use after a move is reported there (7.2). */
        /* The tests and bindings read it through the reference, so that
         * the operand is its one use. */
        TypeId rt = type_borrow(L->c, v.type, true);
        LocalId h = temp(L, rt, e);
        assign(L, kir_place_local(L->b, h), (KirRvalue){ .kind = KR_REF, .type = rt, .flags = KRF_MUT, .place = v }, span(L, e));
        return kir_place_project(L->c, L->b, kir_place_local(L->b, h), (KirProj){ .kind = KP_DEREF }, v.type);
    }
    return v;
}

/* `e is .V`, `e is not .V` (5.4): the variant pattern tested on e
 * where it is, through any optionals. */
static KirOperand lower_variant_test(Lower *L, NodeId e)
{
    const Node *n = node(L, e);
    Span s = span(L, e);
    bool neg = n->op != 0;
    KirPlace v = scrutinee_place(L, n->a, e);
    LocalId r = temp(L, TY_BOOL, e);
    KirPlace rp = kir_place_local(L->b, r);
    BlockId fail = lower_new_block(L), done = lower_new_block(L);
    test_pattern(L, n->b, v, fail, 0);
    assign(L, rp, rv_use(L, bool_const(L, !neg)), s);
    go(L, done, s);
    L->bb = fail;
    assign(L, rp, rv_use(L, bool_const(L, neg)), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(rp);
}

static KirOperand lower_match(Lower *L, NodeId m, bool is_expr)
{
    Compiler *c = L->c;
    const Node *n = node(L, m);
    Span s = span(L, m);
    /* The scrutinee is matched where it is (DESIGN.md 5.2): a place
     * expression is not copied, and any other value is evaluated once into
     * a temporary. Its index expressions are evaluated (into temporaries)
     * and bounds-checked once, here. Patterns test the place and bindings
     * refer to it, so that milestones 5 and 6 can make bindings borrows of
     * it, or moves out of it for `match (move s)`. 6.6 borrows the matched
     * value until an arm is chosen and while its bindings are live, so a
     * valid program cannot change it under a binding. */
    bool moving = (L->cb->node_flags[m] & NODE_MOVING) != 0;
    KirPlace v = moving ? moving_operand(L, n->a) : scrutinee_place(L, n->a, m);
    TypeId t = is_expr ? ntype(L, m) : TY_VOID;
    bool has = t != TY_NEVER && t != TY_VOID;
    LocalId r = has ? result_temp(L, t, m) : temp(L, TY_VOID, m);
    KirPlace rp = kir_place_local(L->b, r);
    BlockId done = lower_new_block(L);
    uint32_t na = ast_list_len(L->ast, n->b);
    bool has_tag = false;
    KirOperand match_tag = {0};
    TypeId vu = type_underlying(c, v.type);
    if (na >= 2 && type_kind(c, vu) == TY_ENUM && !type_c_enum_int(c, vu)) {
        KirRvalue drv = { .kind = KR_DISCRIMINANT, .type = TY_U32, .place = v };
        match_tag = to_temp(L, drv, m);
        has_tag = true;
    }
    for (uint32_t i = 0; i < na; i++) {
        NodeId arm = ast_list(L->ast, n->b)[i];
        const Node *an = node(L, arm);
        BlockId next_arm = lower_new_block(L), matched = lower_new_block(L);
        uint32_t np = ast_list_len(L->ast, an->a);
        for (uint32_t j = 0; j < np; j++) {
            NodeId p = ast_list(L->ast, an->a)[j];
            BlockId next_alt = j + 1 < np ? lower_new_block(L) : next_arm;
            bool prev_has_tag = L->has_match_tag;
            KirOperand prev_tag = L->match_tag;
            L->has_match_tag = has_tag;
            L->match_tag = match_tag;
            test_pattern(L, p, v, next_alt, 0);
            L->has_match_tag = prev_has_tag;
            L->match_tag = prev_tag;
            L->mut_bind = (n->flags & NF_MUT) != 0;
            if (moving && !an->b)
                move_bindings(L, p, v);
            else
                bind_pattern(L, p, v, 0);
            L->mut_bind = false;
            go(L, matched, span(L, arm));
            L->bb = next_alt;
        }
        L->bb = matched;
        if (an->b) {
            KirOperand g = value(L, an->b);
            BlockId body = lower_new_block(L);
            branch(L, g, body, next_arm, span(L, an->b));
            L->bb = body;
            if (moving && np == 1) {
                /* The guard saw the bindings borrowed; the arm owns them. */
                L->mut_bind = (n->flags & NF_MUT) != 0;
                move_bindings(L, ast_list(L->ast, an->a)[0], v);
                L->mut_bind = false;
            }
        }
        if (is_expr) {
            lower_into(L, an->c, rp, has, done);
        } else {
            lower_stmt(L, an->c);
            go(L, done, span(L, arm));
        }
        L->bb = next_arm;
    }
    terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
    L->bb = done;
    if (!has) {
        if (t == TY_NEVER) {
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
            dead_block(L);
        }
        return kir_const(c, L->b, t, (ConstValue){ 0 });
    }
    return kir_copy(rp);
}

/* ---- Expressions -------------------------------------------------------------------------- */

/* `move e` (5.14): the value of the place e, which ends there. An owned
 * value moves as any consuming use moves it; a managed one is handed
 * over without a retain; a plain one is copied. The value goes into a
 * temporary, which owns it until it is moved on or the statement ends. */
static KirOperand lower_move(Lower *L, NodeId e)
{
    NodeId a = node(L, e)->a;
    KirOperand o = value(L, a);
    TypeId t = o.type;
    KirOperand m = o;
    if (o.kind == KO_COPY && tracked(L, t) && !managed(L, t)) {
        m = own_implicit(L, a, o);
    } else if (o.kind == KO_COPY && o.place.base_kind == KB_LOCAL) {
        if (!o.place.nproj)
            m = kir_move(o.place);
        else if (movable_part(L, o.place))
            m = move_part(L, o.place);
    }
    LocalId r = tracked(L, t) ? owning_temp(L, t, e) : temp(L, t, e);
    assign(L, kir_place_local(L->b, r), rv_use(L, m), span(L, e));
    return kir_copy(kir_place_local(L->b, r));
}

static KirOperand lower_aggregate(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    TypeId t = ntype(L, e);
    TypeId u = type_underlying(c, t);
    switch (n->kind) {
    case N_TUPLE: case N_ARRAY_LIT: {
        ListId l = n->kind == N_TUPLE ? n->a : n->c;
        uint32_t ne = ast_list_len(L->ast, l);
        KirOperand *ops = arena_alloc(KIR_AR(c), (ne + 1) * sizeof *ops);
        for (uint32_t i = 0; i < ne; i++) {
            NodeId el = ast_list(L->ast, l)[i];
            ops[i] = stable(L, own(L, el, value(L, el)), el);
        }
        return to_temp(L, rv_ops(L, KR_AGGREGATE, t, ops, ne), e);
    }
    default: {
        ListId inits = n->kind == N_COMPOSITE ? n->b : n->a;
        if (is_simd(L, t)) {
            /* Lanes or columns in order, or none (all zero); complex
             * parts by name, 0 when left out (3.3). */
            uint32_t ni = ast_list_len(L->ast, inits);
            if (type_kind(c, u) != TY_COMPLEX && ni == 0)
                return to_temp(L, rv_ops(L, KR_AGGREGATE, t, NULL, 0), e);
            uint32_t cnt = type_kind(c, u) == TY_COMPLEX ? 2 : ni;
            KirOperand *ops = arena_alloc(KIR_AR(c), (cnt + 1) * sizeof *ops);
            TypeId et = type_elem(c, u);
            ConstValue z = { .kind = type_is_float(type_underlying(c, et)) ? CV_FLOAT : CV_INT };
            for (uint32_t i = 0; i < cnt; i++)
                ops[i] = kir_const(c, L->b, et, z);
            for (uint32_t i = 0; i < ni; i++) {
                NodeId in = ast_list(L->ast, inits)[i];
                if (node(L, in)->kind == N_NAMED_INIT)
                    ops[L->cb->node_res[in].id & 1] = stable(L, value(L, node(L, in)->b), in);
                else
                    ops[i] = stable(L, value(L, in), in);
            }
            return to_temp(L, rv_ops(L, KR_AGGREGATE, t, ops, cnt), e);
        }
        /* COMPOSITE or DOT_LIT: fields in written order, then built in
         * declaration order with defaults. */
        Res r = L->cb->node_res[e];
        uint32_t first, count;
        uint16_t op = 0;
        if (r.kind == RES_VARIANT) {
            Variant *v = decl_variant(c, type_decl(c, u), r.id);
            first = v->first_field;
            count = v->field_count;
            op = (uint16_t)r.id;
        } else {
            first = decl_get(c, type_decl(c, u))->first;
            count = decl_get(c, type_decl(c, u))->count;
        }
        if (type_kind(c, u) == TY_UNION) {
            /* One field (op), the other bytes zero (5.8). */
            NodeId in = ast_list(L->ast, inits)[0];
            KirOperand op1 = stable(L, value(L, node(L, in)->b), in);
            KirRvalue rv = rv_ops(L, KR_AGGREGATE, t, &op1, 1);
            rv.op = (uint16_t)L->cb->node_res[in].id;
            return to_temp(L, rv, e);
        }
        KirOperand *ops = arena_alloc(KIR_AR(c), (count + 1) * sizeof *ops);
        bool *have = arena_alloc(&c->arena, count + 1);
        for (uint32_t i = 0; i < ast_list_len(L->ast, inits); i++) {
            NodeId in = ast_list(L->ast, inits)[i];
            uint32_t fi = L->cb->node_res[in].id;
            ops[fi] = stable(L, own(L, node(L, in)->b, value(L, node(L, in)->b)), in);
            have[fi] = true;
        }
        for (uint32_t i = 0; i < count; i++)
            if (!have[i]) {
                Field *f = &c->prog->fields.items[first + i];
                /* A field of an instantiation of a generic type has its
                 * generic's default (field_default_value). */
                uint32_t fi = first + i;
                while (fi >= L->r->nfields && c->prog->fields.items[fi].origin)
                    fi = c->prog->fields.items[fi].origin - 1;
                if (fi < L->r->nfields && L->r->field_call[fi]) {
                    /* A call (4.4), made by each literal. */
                    InstId di = default_instance(L, fi);
                    KirOperand fo = { .kind = KO_FN, .type = type_fn(c, f->type, NULL, NULL, 0), .inst = di,
                                      .decl = L->r->field_call[fi]->fn };
                    ops[i] = own(L, e, to_temp(L, rv_ops(L, KR_CALL, f->type, &fo, 1), e));
                    continue;
                }
                ops[i] = const_operand(L, f->type, L->field_default[fi], e, 0);
            }
        KirRvalue rv = rv_ops(L, KR_AGGREGATE, t, ops, count);
        rv.op = op;
        return to_temp(L, rv, e);
    }
    }
}

/* A bound may call code that replaces the receiver. Keep its evaluated
 * handle alive, so the byte view and its owner are always the same string. */
KirPlace hold_string(Lower *L, KirPlace text, NodeId at)
{
    return own(L, at, kir_copy(text)).place;
}

/* A slice expression `a[lo..hi]`. */
KirOperand lower_slice(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    const Node *rg = node(L, ast_list(L->ast, n->b)[0]);
    /* A read-only slice only reads the place it is taken from: `xs[i][..]`
     * reads `xs` through a read-only slice of its elements (7.3). */
    bool smut = type_grants_mut(c, type_underlying(c, ntype(L, e)));
    L->reading = !smut;
    KirPlace whole = place_of(L, n->a);
    L->reading = false;
    if (type_underlying(c, whole.type) == TY_STR)
        whole = hold_string(L, whole, n->a);
    KirPlace base = seq_place_how(L, whole, smut, true, e);
    if (type_kind(c, type_underlying(c, base.type)) == TY_ARRAY)
        packed_ref(L, base, type_elem(c, type_underlying(c, ntype(L, e))), e);
    KirOperand lo = rg->a ? stable(L, value(L, rg->a), rg->a) : usize_const(L, 0);
    KirOperand hi;
    if (rg->b) {
        hi = value(L, rg->b);
        if (rg->flags & NF_INCLUSIVE)
            hi = inclusive_end(L, stable(L, hi, rg->b), e);
    } else {
        hi = len_of(L, base, e);
    }
    if (type_underlying(c, whole.type) == TY_STR) {
        /* An omitted upper bound is already the byte length. */
        KirOperand args[] = { kir_copy(whole), lo };
        if (rg->a) {
            KirRvalue off = rv_ops(L, KR_BUF, TY_I64, args, 2);
            off.op = KB_SCALAR_OFFSET;
            lo = to_temp(L, off, e);
        }
        if (rg->b) {
            args[1] = hi;
            KirRvalue off = rv_ops(L, KR_BUF, TY_I64, args, 2);
            off.op = KB_SCALAR_OFFSET;
            hi = to_temp(L, off, e);
        }
    }
    KirOperand ops[2] = { lo, hi };
    TypeId st = ntype(L, e);
    bool is_str = type_underlying(c, st) == TY_STR;
    KirRvalue rv = rv_ops(L, KR_SLICE, is_str ? base.type : st, ops, 2);
    rv.place = base;
    KirOperand part = to_temp(L, rv, e);
    if (!is_str)
        return part;
    /* A `str` slice: the bytes' range checked, then its ends at
     * character boundaries, sharing the buffer (5.7, std.md 3). */
    KirOperand sops[2] = { kir_copy(whole), part };
    KirRvalue sv = rv_ops(L, KR_BUF, st, sops, 2);
    sv.op = KB_STR_PART;
    return to_temp(L, sv, e);
}

/* `v.zyx`: a new vector of the named lanes (3.3). */
static KirOperand swizzle_lanes(Lower *L, KirPlace base, Res r, TypeId t, NodeId at)
{
    Compiler *c = L->c;
    TypeId lane = type_elem(c, type_underlying(c, t));
    KirOperand ops[4];
    for (uint32_t i = 0; i < r.id && i < 4; i++)
        ops[i] = kir_copy(lane_place(L, base, (r.aux >> (2 * i)) & 3, lane));
    return to_temp(L, rv_ops(L, KR_AGGREGATE, t, ops, r.id), at);
}

static KirOperand swizzle_value(Lower *L, NodeId e)
{
    KirPlace base = place_of(L, node(L, e)->a);
    return swizzle_lanes(L, base, L->cb->node_res[e], ntype(L, e), e);
}

static KirOperand lower_expr_raw(Lower *L, NodeId e);

KirOperand lower_expr(Lower *L, NodeId e)
{
    if (stack_deep()) {
        /* Lowering takes more stack per level than the checker (DESIGN.md
         * 1, "Bounded recursion"); never overflow it. */
        if (!L->c->too_deep)
            diag_at(L->c, L->ast, e, "nesting-too-deep", "the expression is nested too deeply to compile");
        L->c->too_deep = true;
        return kir_const(L->c, L->b, ntype(L, e), (ConstValue){ 0 });
    }
    if ((L->cb->node_flags[e] & NODE_UNWRAP) && L->raw_unwrap != e)
        return lower_unwrap(L, e);
    return lower_expr_raw(L, e);
}

/* An instance_value of type t, at node e. It is never emitted; the KIR
 * checks see a fresh value that borrows nothing, and no constant, so that
 * nothing is decided by one instantiation's value. */
static KirOperand trial_opaque(Lower *L, TypeId t, NodeId e)
{
    KirOperand f = { .kind = KO_FN, .type = type_fn(L->c, t, NULL, NULL, 0) };
    return to_temp(L, rv_ops(L, KR_CALL, t, &f, 1), e);
}

static KirOperand lower_expr_raw(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    TypeId t = ntype(L, e);
    ConstValue cv = L->cb->node_const[e];
    L->reading = false;
    L->sharing = false;
    if (cv.kind != CV_NONE)
        return const_operand(L, t, cv, e, 0);
    if (instance_value(L, e))
        return trial_opaque(L, t, e);
    switch (n->kind) {
    case N_PAREN:
        return value(L, n->a);
    case N_NAME: case N_MEMBER: case N_TUPLE_INDEX: case N_INDEX: case N_SELF_VALUE: {
        if (c->generic_trial && L->cb->node_res[e].kind == RES_CONSTRAINT_METHOD)
            return trial_opaque(L, t, e);       /* a constraint's function as a value */
        if (n->kind == N_INDEX && L->cb->node_res[e].kind == RES_DECL)
            goto fn_value;      /* `f[T]` as a value */
        if (n->kind == N_INDEX && used_kind(L, n->a) == TY_VIEW) {
            bool ranged = false;
            for (uint32_t i = 0; i < ast_list_len(L->ast, n->b); i++)
                ranged |= node(L, ast_list(L->ast, n->b)[i])->kind == N_RANGE;
            if (ranged)
                return view_ranges(L, e);
        }
        if (n->kind == N_INDEX && node(L, ast_list(L->ast, n->b)[0])->kind == N_RANGE)
            return lower_slice(L, e);
        KirPlace p;
        L->reading = true;
        bool is_place = lower_place_raw(L, e, &p);
        L->reading = false;
        if (is_place) {
            return kir_copy(p);
        }
        if (n->kind == N_MEMBER && L->cb->node_res[e].kind == RES_SWIZZLE)
            return swizzle_value(L, e);
    fn_value:;
        Res r = L->cb->node_res[e];
        if (r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN) {
            /* A function as a value (3.7); for a generic one, the
             * instantiation the checker recorded in aux. */
            const TypeId *targs = r.aux ? type_list(c, r.aux) : NULL;
            uint32_t nt = r.aux ? type_list_len(c, r.aux) : 0;
            KirOperand f = { .kind = KO_FN, .type = t, .inst = lower_fn_inst(L, r.id, targs, nt),
                             .decl = r.id };
            return to_temp(L, rv_ops(L, KR_FN_VALUE, t, &f, 1), e);
        }
        break;
    }
    case N_FN_LIT:
        return lower_closure(L, e);
    case N_SPAWN:
        return lower_spawn(L, e);
    case N_TUPLE: case N_ARRAY_LIT: case N_COMPOSITE: case N_DOT_LIT:
        return lower_aggregate(L, e);
    case N_IF_EXPR:
        return lower_if_expr(L, e);
    case N_MATCH_EXPR:
        return lower_match(L, e, true);
    case N_UNSAFE_EXPR: {
        const Node *bn = node(L, n->a);
        /* A value that is moved moves out of the block, before its
         * destruction, into a result scheduled outside it. */
        LocalId r = bn->b && tracked(L, t) ? result_temp(L, t, e) : 0;
        uint32_t mark = L->defers.len;
        for (uint32_t i = 0; i < ast_list_len(L->ast, bn->a); i++)
            lower_stmt(L, ast_list(L->ast, bn->a)[i]);
        KirOperand o = bn->b ? value(L, bn->b) : kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        if (r && o.type != TY_NEVER) {
            assign(L, kir_place_local(L->b, r), rv_use(L, own(L, bn->b, o)), span(L, e));
            o = kir_copy(kir_place_local(L->b, r));
        }
        if (L->defers.len > mark) {
            if (!r)
                o = stable(L, o, e);
            run_defers(L, mark, DM_NORMAL, e);
            L->defers.len = mark;
        }
        return o;
    }
    case N_BINARY:
        return lower_binary(L, e);
    case N_IS:
        return lower_variant_test(L, e);
    case N_CAST: {
        KirOperand a = value(L, n->a);
        if (tracked(L, t))
            a = own(L, n->a, a);    /* into or out of a distinct type: moved */
        Res cr = L->cb->node_res[e];
        DeclId rd = (cr.kind == RES_DECL && cr.id) ? (DeclId)cr.id : 0;
        if (type_kind(c, a.type) == TY_SLICE && type_kind(c, t) == TY_SLICE) {
            if (rd)
                lower_refinement_guard(L, a, rd, span(L, e), 0);
            a.type = t;
            return a;
        }
        if (a.type == t) {
            if (rd)
                lower_refinement_guard(L, a, rd, span(L, e), 0);
            return a;
        }
        if (rd) {
            Decl *dp = decl_get(c, rd);
            TypeId base = type_underlying(c, dp->type);
            KirOperand v = a;
            if (v.type != base && type_is_integer(type_underlying(c, v.type)) && type_is_integer(base)) {
                KirRvalue cv = rv_ops(L, KR_CAST, base, &v, 1);
                cv.flags = KRF_CHECKED;
                v = to_temp(L, cv, e);
            }
            lower_refinement_guard(L, v, rd, span(L, e), 0);
            if (v.type == t)
                return v;
            KirRvalue rv = rv_ops(L, KR_CAST, t, &v, 1);
            return to_temp(L, rv, e);
        }
        KirRvalue rv = rv_ops(L, KR_CAST, t, &a, 1);
        rv.flags = KRF_CHECKED;
        return to_temp(L, rv, e);
    }
    case N_UNARY: {
        if (n->op == UOP_LEXICAL_MUT || n->op == UOP_LEXICAL_REF) {
            if (type_kind(c, t) == TY_SLICE)
                return value(L, n->a);
            KirPlace p = place_of(L, n->a);
            KirRvalue rv = { .kind = KR_REF, .flags = n->op == UOP_LEXICAL_MUT ? KRF_MUT : 0, .type = t, .place = p };
            return to_temp(L, rv, e);
        }
        if (n->op == UOP_DEREF) {
            KirPlace p;
            lower_place_raw(L, e, &p);
            return kir_copy(p);
        }
        if (n->op == UOP_MOVE)
            return lower_move(L, e);
        KirOperand a = value(L, n->a);
        KirRvalue rv = rv_ops(L, KR_UNARY, t, &a, 1);
        rv.op = n->op;
        rv.flags = (L->in_kernel && n->op == UOP_NEG) ? 0 : KRF_CHECKED;
        return to_temp(L, rv, e);
    }
    case N_CALL:
        if (L->cb->node_res[e].kind == RES_VARIANT) {
            /* `E.V(x)`: a value variant, its payload of one field (3.3). */
            NodeId x = ast_list(L->ast, n->b)[0];
            KirOperand op1 = stable(L, own(L, x, value(L, x)), x);
            KirRvalue rv = rv_ops(L, KR_AGGREGATE, t, &op1, 1);
            rv.op = (uint16_t)L->cb->node_res[e].id;
            return to_temp(L, rv, e);
        }
        return lower_call(L, e);
    case N_RANGE:
        return lower_range_value(L, e);
    case N_RETURN: case N_BREAK: case N_CONTINUE: case N_FAIL:
        lower_stmt(L, e);
        return kir_const(c, L->b, TY_NEVER, (ConstValue){ 0 });
    case N_NULL_LIT:
        return kir_const(c, L->b, t, (ConstValue){ .kind = CV_AGGREGATE });
    case N_TRY:
        return value(L, n->a);
    case N_UNWRAP:
        return lower_unwrap_value(L, e);
    case N_CHAIN:
        return lower_chain(L, e);
    case N_COALESCE:
        return lower_coalesce(L, e);
    case N_CATCH:
        return lower_catch(L, e);
    default:
        break;
    }
    not_implemented(c, L->ast, e, "lowering of this expression");
    return kir_const(c, L->b, t, (ConstValue){ 0 });
}

/* ---- Loops ---------------------------------------------------------------------------------- */

static LoopFrame *find_loop(Lower *L, NodeId loop)
{
    for (uint32_t i = L->loops.len; i-- > 0;)
        if (L->loops.items[i].node == loop)
            return &L->loops.items[i];
    return NULL;
}

/* The range loop's iteration, in a wide type W (i128 or u128): the values
 * first, first + dir*k, ..., last, with last reachable exactly. */
typedef struct RangeIter {
    LocalId first, last, k;     /* W, W, W */
    bool desc;
    LocalId a, b;               /* W: the bounds as written (5.13) */
    bool incl;
} RangeIter;

static KirOperand wide(Lower *L, KirOperand o, TypeId w, NodeId at)
{
    if (o.type == w)
        return o;
    KirRvalue rv = rv_ops(L, KR_CAST, w, &o, 1);
    rv.flags = KRF_CHECKED;
    return to_temp(L, rv, at);
}

static void set_local(Lower *L, LocalId l, KirOperand o, NodeId at)
{
    assign(L, kir_place_local(L->b, l), rv_use(L, o), span(L, at));
}

static KirOperand lcopy(Lower *L, LocalId l)
{
    return kir_copy(kir_place_local(L->b, l));
}

/* The argument of `.step(m)`, which panics when it is zero. */
static KirOperand step_arg(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    Span s = span(L, e);
    NodeId arg = ast_list(L->ast, node(L, e)->b)[0];
    KirOperand m = stable(L, value(L, arg), arg);
    KirOperand isz = compare(L, BOP_LE, TY_I64, m, usize_const(L, 0), e, 0);
    BlockId bad = lower_new_block(L), good = lower_new_block(L);
    branch(L, isz, bad, good, s);
    L->bb = bad;
    ConstValue msg = { .kind = CV_STR };
    msg.str = intern(&c->names, "step of a range is zero", 23);
    KirOperand mo = kir_const(c, L->b, TY_STR, msg);
    KirStmt st = { .kind = KS_PANIC, .span = s };
    st.format = intern(&c->names, "invalid-argument", 16);
    st.first_op = kir_operands(c, L->b, &mo, 1);
    st.nops = 1;
    kir_push(c, L->b, L->bb, st);
    terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
    L->bb = good;
    return m;
}

/* Whether the range iterable `e` has a `.step(n)`. */
static bool range_steps(Lower *L, NodeId e, int depth)
{
    const Node *n = node(L, e);
    if (depth > 200)
        return true;
    if (n->kind == N_PAREN)
        return range_steps(L, n->a, depth + 1);
    if (n->kind == N_RANGE)
        return false;
    if (L->cb->node_res[n->a].id != BM_REV)
        return true;
    return range_steps(L, node(L, n->a)->a, depth + 1);
}

/* `x.count_ones()` and the other bit methods of an integer (3.2): one
 * KR_UNARY or KR_BINARY on the integer type, a distinct type's value
 * converted to its underlying type and the result back to the method's. */
KirOperand bit_method(Lower *L, NodeId e, BuiltinMethod bm)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    NodeId recv = node(L, n->a)->a;
    TypeId rt = ntype(L, e);
    KirOperand ops[2];
    ops[0] = value(L, recv);
    TypeId ut = type_underlying(c, ops[0].type);
    if (ut != ops[0].type)
        ops[0] = to_temp(L, rv_ops(L, KR_CAST, ut, &ops[0], 1), e);
    KirRvalue rv;
    if (bm == BM_ROTATE_LEFT || bm == BM_ROTATE_RIGHT) {
        ops[1] = value(L, ast_list(L->ast, n->b)[0]);
        rv = rv_ops(L, KR_BINARY, ut, ops, 2);
        rv.op = bm == BM_ROTATE_LEFT ? BOP_ROTATE_LEFT : BOP_ROTATE_RIGHT;
    } else {
        rv = rv_ops(L, KR_UNARY, bm == BM_SWAP_BYTES ? ut : TY_U32, ops, 1);
        rv.op = bm == BM_COUNT_ONES ? UOP_COUNT_ONES : bm == BM_LEADING_ZEROS ? UOP_LEADING_ZEROS
              : bm == BM_TRAILING_ZEROS ? UOP_TRAILING_ZEROS : UOP_SWAP_BYTES;
    }
    KirOperand r = to_temp(L, rv, e);
    if (r.type != rt)
        r = to_temp(L, rv_ops(L, KR_CAST, rt, &r, 1), e);
    return r;
}

/* Lowers the range iterable `e`; branches to `empty` when it has no
 * values. */
static bool lower_range(Lower *L, NodeId e, TypeId w, RangeIter *it, BlockId empty, int depth)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    Span s = span(L, e);
    if (depth > 200)
        return false;
    if (n->kind == N_PAREN)
        return lower_range(L, n->a, w, it, empty, depth + 1);
    if (n->kind == N_RANGE) {
        KirOperand a = stable(L, value(L, n->a), n->a);
        KirOperand b = value(L, n->b);
        KirOperand wa = wide(L, a, w, e), wb = wide(L, b, w, e);
        it->first = temp(L, w, e);
        it->last = temp(L, w, e);
        it->k = temp(L, w, e);
        it->desc = false;
        it->a = temp(L, w, e);
        it->b = temp(L, w, e);
        it->incl = (n->flags & NF_INCLUSIVE) != 0;
        set_local(L, it->a, wa, e);
        set_local(L, it->b, wb, e);
        set_local(L, it->first, wa, e);
        KirOperand ok = compare(L, (n->flags & NF_INCLUSIVE) ? BOP_LE : BOP_LT, w, wa, wb, e, 0);
        BlockId go_on = lower_new_block(L);
        branch(L, ok, go_on, empty, s);
        L->bb = go_on;
        KirOperand one = kir_const(c, L->b, w, (ConstValue){ .kind = CV_INT, .mag = 1 });
        if (n->flags & NF_INCLUSIVE)
            set_local(L, it->last, wb, e);
        else
            set_local(L, it->last, arith(L, BOP_SUB, w, wb, one, e), e);
        set_local(L, it->k, one, e);
        return true;
    }
    /* `.rev()` or `.step(n)` */
    const Node *cn = node(L, n->a);
    if (!lower_range(L, cn->a, w, it, empty, depth + 1))
        return false;
    Res r = L->cb->node_res[n->a];
    if (r.id == BM_REV) {
        LocalId f = it->first;
        it->first = it->last;
        it->last = f;
        it->desc = !it->desc;
        return true;
    }
    /* step(m): m == 0 panics; k *= m; last = first ± (span / k) * k */
    KirOperand m = step_arg(L, e);
    KirOperand wm = wide(L, m, w, e);
    KirOperand nk = arith(L, BOP_MUL, w, lcopy(L, it->k), wm, e);
    LocalId k2 = temp(L, w, e);
    set_local(L, k2, nk, e);
    it->k = k2;
    KirOperand span_ = it->desc ? arith(L, BOP_SUB, w, lcopy(L, it->first), lcopy(L, it->last), e)
                                : arith(L, BOP_SUB, w, lcopy(L, it->last), lcopy(L, it->first), e);
    KirOperand q = arith(L, BOP_DIV, w, span_, lcopy(L, k2), e);
    KirOperand qk = arith(L, BOP_MUL, w, q, lcopy(L, k2), e);
    KirOperand nl = arith(L, it->desc ? BOP_SUB : BOP_ADD, w, lcopy(L, it->first), qk, e);
    LocalId l2 = temp(L, w, e);
    set_local(L, l2, nl, e);
    it->last = l2;
    return true;
}

/* ---- Range values (5.13) ---------------------------------------------------------------- */

/* A range value is the C struct { T f0 (first); T f1 (last); u128 f2
 * (stride); bool f3 (descending); bool f4 (empty) } (types.c layout), with
 * last the final value itself. Values are built from the static forms
 * lower_range takes, and `rev` and `step` of any other range value by
 * range_value_op, on its fields. */

static TypeId range_wide(Compiler *c, TypeId et)
{
    return type_is_signed(type_underlying(c, et)) ? TY_I128 : TY_U128;
}

static KirOperand narrow(Lower *L, KirOperand o, TypeId t, NodeId at)
{
    if (o.type == t)
        return o;
    KirRvalue rv = rv_ops(L, KR_CAST, t, &o, 1);
    return to_temp(L, rv, at);
}

static bool range_in_place(Lower *L, NodeId e, int depth);

/* `r.rev()` or `r.step(m)` of a range value r that is not a static form:
 * the same computation on the stored fields, with `desc` known only at
 * run time. An empty range stays empty. The span and the new last value
 * are computed in u128, where they always fit. */
static KirOperand range_value_op(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    Span s = span(L, e);
    const Node *n = node(L, e);
    NodeId base = node(L, n->a)->a;
    TypeId rt = ntype(L, e), et = type_elem(c, rt), w = range_wide(c, et);
    LocalId bl = temp(L, rt, base);
    set_local(L, bl, value(L, base), base);
    KirPlace bp = kir_place_local(L->b, bl);
    LocalId res = temp(L, rt, e);
    if (L->cb->node_res[n->a].id == BM_REV) {
        KirOperand ops[8] = {
            range_field(L, bp, 1, et), range_field(L, bp, 0, et), range_field(L, bp, 2, TY_U128),
            compare(L, BOP_EQ, TY_BOOL, range_field(L, bp, 3, TY_BOOL), bool_const(L, false), e, 0),
            range_field(L, bp, 4, TY_BOOL), range_field(L, bp, 5, et), range_field(L, bp, 6, et),
            range_field(L, bp, 7, TY_BOOL),
        };
        assign(L, kir_place_local(L->b, res), rv_ops(L, KR_AGGREGATE, rt, ops, 8), s);
        return lcopy(L, res);
    }
    KirOperand m = step_arg(L, e);
    set_local(L, res, lcopy(L, bl), e);
    BlockId done = lower_new_block(L), nonempty = lower_new_block(L);
    branch(L, range_field(L, bp, 4, TY_BOOL), done, nonempty, s);
    L->bb = nonempty;
    KirOperand k2 = arith(L, BOP_MUL, TY_U128, range_field(L, bp, 2, TY_U128), wide(L, m, TY_U128, e), e);
    k2 = stable(L, k2, e);
    KirOperand first = stable(L, wide(L, range_field(L, bp, 0, et), w, e), e);
    KirOperand last = wide(L, range_field(L, bp, 1, et), w, e);
    LocalId spn = temp(L, TY_U128, e), nl = temp(L, w, e);
    BlockId up = lower_new_block(L), down = lower_new_block(L), join = lower_new_block(L);
    branch(L, range_field(L, bp, 3, TY_BOOL), down, up, s);
    L->bb = up;
    set_local(L, spn, wide(L, arith(L, BOP_SUB, w, last, first, e), TY_U128, e), e);
    go(L, join, s);
    L->bb = down;
    set_local(L, spn, wide(L, arith(L, BOP_SUB, w, first, last, e), TY_U128, e), e);
    go(L, join, s);
    L->bb = join;
    KirOperand qk = arith(L, BOP_MUL, TY_U128, arith(L, BOP_DIV, TY_U128, lcopy(L, spn), k2, e), k2, e);
    qk = stable(L, wide(L, qk, w, e), e);
    BlockId up2 = lower_new_block(L), down2 = lower_new_block(L), join2 = lower_new_block(L);
    branch(L, range_field(L, bp, 3, TY_BOOL), down2, up2, s);
    L->bb = up2;
    set_local(L, nl, arith(L, BOP_ADD, w, first, qk, e), e);
    go(L, join2, s);
    L->bb = down2;
    set_local(L, nl, arith(L, BOP_SUB, w, first, qk, e), e);
    go(L, join2, s);
    L->bb = join2;
    KirOperand ops[8] = {
        range_field(L, bp, 0, et), narrow(L, lcopy(L, nl), et, e), k2, range_field(L, bp, 3, TY_BOOL),
        bool_const(L, false), range_field(L, bp, 5, et), range_field(L, bp, 6, et), range_field(L, bp, 7, TY_BOOL),
    };
    assign(L, kir_place_local(L->b, res), rv_ops(L, KR_AGGREGATE, rt, ops, 8), s);
    go(L, done, s);
    L->bb = done;
    return lcopy(L, res);
}

/* `r.len()`: 0 when empty, else span / stride + 1, which must fit usize. */
KirOperand range_len(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    Span s = span(L, e);
    NodeId base = node(L, node(L, e)->a)->a;
    TypeId rt = ntype(L, base), et = type_elem(c, type_underlying(c, rt)), w = range_wide(c, et);
    LocalId bl = temp(L, rt, base);
    set_local(L, bl, value(L, base), base);
    KirPlace bp = kir_place_local(L->b, bl);
    LocalId res = temp(L, TY_I64, e), spn = temp(L, TY_U128, e);
    set_local(L, res, usize_const(L, 0), e);
    BlockId done = lower_new_block(L), nonempty = lower_new_block(L), up = lower_new_block(L), down = lower_new_block(L);
    BlockId join = lower_new_block(L);
    branch(L, range_field(L, bp, 4, TY_BOOL), done, nonempty, s);
    L->bb = nonempty;
    KirOperand first = stable(L, wide(L, range_field(L, bp, 0, et), w, e), e);
    KirOperand last = stable(L, wide(L, range_field(L, bp, 1, et), w, e), e);
    branch(L, range_field(L, bp, 3, TY_BOOL), down, up, s);
    L->bb = up;
    set_local(L, spn, wide(L, arith(L, BOP_SUB, w, last, first, e), TY_U128, e), e);
    go(L, join, s);
    L->bb = down;
    set_local(L, spn, wide(L, arith(L, BOP_SUB, w, first, last, e), TY_U128, e), e);
    go(L, join, s);
    L->bb = join;
    KirOperand q = arith(L, BOP_DIV, TY_U128, lcopy(L, spn), range_field(L, bp, 2, TY_U128), e);
    KirOperand one = kir_const(c, L->b, TY_U128, (ConstValue){ .kind = CV_INT, .mag = 1 });
    set_local(L, res, wide(L, arith(L, BOP_ADD, TY_U128, q, one, e), TY_I64, e), e);
    go(L, done, s);
    L->bb = done;
    return lcopy(L, res);
}

KirOperand lower_range_value(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    Span s = span(L, e);
    TypeId rt = ntype(L, e);
    TypeId et = type_elem(c, rt);
    TypeId w = range_wide(c, et);
    if (!range_in_place(L, e, 0))
        return range_value_op(L, e);
    LocalId res = temp(L, rt, e);
    BlockId empty = lower_new_block(L), done = lower_new_block(L);
    RangeIter it;
    if (!lower_range(L, e, w, &it, empty, 0)) {
        not_implemented(c, L->ast, e, "this range");
        return kir_copy(kir_place_local(L->b, res));
    }
    KirOperand ops[8] = {
        narrow(L, lcopy(L, it.first), et, e), narrow(L, lcopy(L, it.last), et, e),
        narrow(L, lcopy(L, it.k), TY_U128, e), bool_const(L, it.desc), bool_const(L, false),
        narrow(L, lcopy(L, it.a), et, e), narrow(L, lcopy(L, it.b), et, e), bool_const(L, it.incl),
    };
    assign(L, kir_place_local(L->b, res), rv_ops(L, KR_AGGREGATE, rt, ops, 8), s);
    go(L, done, s);
    L->bb = empty;
    KirOperand zops[8] = {
        kir_const(c, L->b, et, (ConstValue){ .kind = CV_INT }), kir_const(c, L->b, et, (ConstValue){ .kind = CV_INT }),
        kir_const(c, L->b, TY_U128, (ConstValue){ .kind = CV_INT, .mag = 1 }), bool_const(L, false),
        bool_const(L, true), narrow(L, lcopy(L, it.a), et, e), narrow(L, lcopy(L, it.b), et, e),
        bool_const(L, it.incl),
    };
    assign(L, kir_place_local(L->b, res), rv_ops(L, KR_AGGREGATE, rt, zops, 8), s);
    go(L, done, s);
    L->bb = done;
    return kir_copy(kir_place_local(L->b, res));
}

KirOperand range_field(Lower *L, KirPlace r, uint32_t i, TypeId t)
{
    return kir_copy(kir_place_project(L->c, L->b, r, (KirProj){ .kind = KP_FIELD, .a = i }, t));
}

/* `r.next()` on the range at place rp (5.13): null once it is done; else
 * its first value, and the range moves on to the next one, or is done
 * after the last. The value of type ?T, in a temporary. */
KirOperand range_next_at(Lower *L, KirPlace rp, NodeId e)
{
    Compiler *c = L->c;
    Span s = span(L, e);
    TypeId rt = type_underlying(c, rp.type), et = type_elem(c, rt), w = range_wide(c, et);
    TypeId ot = type_optional(c, et);
    KirPlace f0 = kir_place_project(c, L->b, rp, (KirProj){ .kind = KP_FIELD, .a = 0 }, et);
    KirPlace f4 = kir_place_project(c, L->b, rp, (KirProj){ .kind = KP_FIELD, .a = 4 }, TY_BOOL);
    LocalId res = temp(L, ot, e);
    BlockId empty = lower_new_block(L), some = lower_new_block(L), fin = lower_new_block(L), step = lower_new_block(L);
    BlockId down = lower_new_block(L), up = lower_new_block(L), done = lower_new_block(L);
    branch(L, range_field(L, rp, 4, TY_BOOL), empty, some, s);
    L->bb = empty;
    assign(L, kir_place_local(L->b, res), rv_use(L, kir_const(c, L->b, ot, (ConstValue){ .kind = CV_AGGREGATE })), s);
    go(L, done, s);
    L->bb = some;
    KirOperand v = range_field(L, rp, 0, et);
    assign(L, kir_place_local(L->b, res), rv_ops(L, KR_OPT_SOME, ot, &v, 1), s);
    KirOperand at_end = compare(L, BOP_EQ, w, wide(L, range_field(L, rp, 0, et), w, e),
                                wide(L, range_field(L, rp, 1, et), w, e), e, 0);
    branch(L, at_end, fin, step, s);
    L->bb = fin;
    assign(L, f4, rv_use(L, bool_const(L, true)), s);
    go(L, done, s);
    L->bb = step;
    branch(L, range_field(L, rp, 3, TY_BOOL), down, up, s);
    for (int d = 0; d < 2; d++) {
        L->bb = d ? up : down;
        KirOperand nx = arith(L, d ? BOP_ADD : BOP_SUB, w, wide(L, range_field(L, rp, 0, et), w, e),
                              wide(L, range_field(L, rp, 2, TY_U128), w, e), e);
        assign(L, f0, w == et ? rv_use(L, nx) : rv_ops(L, KR_CAST, et, &nx, 1), s);
        go(L, done, s);
    }
    L->bb = done;
    return kir_copy(kir_place_local(L->b, res));
}

/* `r.contains(x)`: x lies between first and last, and its distance from
 * first is a multiple of the stride. */
KirOperand range_contains(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    Span s = span(L, e);
    NodeId base = node(L, n->a)->a, arg = ast_list(L->ast, n->b)[0];
    TypeId rt = ntype(L, base), et = type_elem(c, type_underlying(c, rt)), w = range_wide(c, et);
    LocalId rl = temp(L, rt, base);
    set_local(L, rl, value(L, base), base);
    KirPlace rp = kir_place_local(L->b, rl);
    KirOperand x = stable(L, value(L, arg), arg);
    LocalId res = temp(L, TY_BOOL, e), dist = temp(L, w, e);
    set_local(L, res, bool_const(L, false), e);
    BlockId done = lower_new_block(L), nonempty = lower_new_block(L);
    branch(L, range_field(L, rp, 4, TY_BOOL), done, nonempty, s);
    L->bb = nonempty;
    KirOperand first = wide(L, range_field(L, rp, 0, et), w, e);
    KirOperand last = wide(L, range_field(L, rp, 1, et), w, e);
    KirOperand k = wide(L, range_field(L, rp, 2, TY_U128), w, e);
    KirOperand xw = wide(L, x, w, e);
    BlockId up = lower_new_block(L), down = lower_new_block(L), up_in = lower_new_block(L), down_in = lower_new_block(L);
    BlockId modb = lower_new_block(L);
    branch(L, compare(L, BOP_LE, w, first, xw, e, 0), up, down, s);
    L->bb = up;
    branch(L, compare(L, BOP_LE, w, xw, last, e, 0), up_in, done, s);
    L->bb = up_in;
    set_local(L, dist, arith(L, BOP_SUB, w, xw, first, e), e);
    go(L, modb, s);
    L->bb = down;
    branch(L, compare(L, BOP_GE, w, xw, last, e, 0), down_in, done, s);
    L->bb = down_in;
    set_local(L, dist, arith(L, BOP_SUB, w, first, xw, e), e);
    go(L, modb, s);
    L->bb = modb;
    KirOperand rem = arith(L, BOP_REM, w, lcopy(L, dist), k, e);
    set_local(L, res, compare(L, BOP_EQ, w, rem, kir_const(c, L->b, w, (ConstValue){ .kind = CV_INT }), e, 0), e);
    go(L, done, s);
    L->bb = done;
    return lcopy(L, res);
}

/* `a.contains(x)` on an array or slice: a loop comparing by `==`. */
KirOperand seq_contains(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    Span s = span(L, e);
    NodeId base = node(L, n->a)->a, arg = ast_list(L->ast, n->b)[0];
    KirPlace seq = place_of(L, base);
    KirOperand x = stable(L, value(L, arg), arg);
    TypeId et = type_elem(c, type_underlying(c, seq.type));
    KirOperand len = stable(L, len_of(L, seq, e), e);
    LocalId res = temp(L, TY_BOOL, e), idx = temp(L, TY_I64, e);
    set_local(L, res, bool_const(L, false), e);
    set_local(L, idx, usize_const(L, 0), e);
    BlockId head = lower_new_block(L), body = lower_new_block(L), found = lower_new_block(L), next = lower_new_block(L);
    BlockId done = lower_new_block(L);
    go(L, head, s);
    L->bb = head;
    branch(L, compare(L, BOP_LT, TY_I64, lcopy(L, idx), len, e, 0), body, done, s);
    L->bb = body;
    KirPlace elem = kir_place_project(c, L->b, seq, (KirProj){ .kind = KP_INDEX, .a = idx }, et);
    branch(L, compare(L, BOP_EQ, et, kir_copy(elem), x, e, 0), found, next, s);
    L->bb = found;
    set_local(L, res, bool_const(L, true), e);
    go(L, done, s);
    L->bb = next;
    set_local(L, idx, arith(L, BOP_ADD, TY_I64, lcopy(L, idx), usize_const(L, 1), e), e);
    go(L, head, s);
    L->bb = done;
    return lcopy(L, res);
}

static void bind_destructure(Lower *L, NodeId b, KirPlace v, bool user, int depth);
static void bind_consumed(Lower *L, NodeId b, KirPlace v, int depth);

/* A call of method r.id (RES_METHOD, with its instantiation in aux) on
 * the operands ops, the receiver first, already in the modes of the
 * method's parameters. */
KirOperand method_call(Lower *L, Res r, const KirOperand *args, uint32_t na, NodeId at)
{
    Compiler *c = L->c;
    TypeId sig = decl_get(c, r.id)->type;
    const TypeId *targs = NULL;
    uint32_t nt = 0;
    if (r.aux) {
        targs = type_list(c, r.aux);
        nt = type_list_len(c, r.aux);
        sig = type_subst(c, sig, r.id, targs, nt);
    }
    TypeId rt = type_fn_ret(c, sig);
    KirOperand *ops = arena_alloc(KIR_AR(c), (na + 2) * sizeof *ops);
    ops[0] = (KirOperand){ .kind = KO_FN, .type = sig, .inst = kir_instance(c, L->kp, r.id, targs, nt), .decl = r.id };
    for (uint32_t i = 0; i < na; i++) {
        ops[i + 1] = args[i];
        if (lower_param_by_ref(c, r.id, i)) {
            KirRvalue rv = { .kind = KR_REF, .flags = KRF_LEND, .type = type_borrow(c, args[i].type, false),
                             .place = place_of_operand(L, args[i], at) };
            ops[i + 1] = to_temp(L, rv, at);
        }
    }
    LocalId t = result_temp(L, rt, at);
    assign(L, kir_place_local(L->b, t), rv_ops(L, KR_CALL, rt, ops, na + 1), span(L, at));
    return kir_copy(kir_place_local(L->b, t));
}

/* Whether e is a range written in place, which lower_range lowers: a
 * range expression, or `rev` or `step` of one (5.13). */
static bool range_in_place(Lower *L, NodeId e, int depth)
{
    const Node *n = node(L, e);
    if (depth > 200)
        return false;
    if (n->kind == N_PAREN)
        return range_in_place(L, n->a, depth + 1);
    if (n->kind == N_RANGE)
        return true;
    return n->kind == N_CALL && L->cb->node_res[n->a].kind == RES_BUILTIN_METHOD
           && (L->cb->node_res[n->a].id == BM_REV || L->cb->node_res[n->a].id == BM_STEP)
           && range_in_place(L, node(L, n->a)->a, depth + 1);
}

/* The locals of a loop over a range (6.5): with two names, the first is
 * the count, set from local count; the local of the value, to be set. */
static LocalId range_vars(Lower *L, const uint32_t *vars, uint32_t nv, TypeId et, LocalId count, NodeId s)
{
    Compiler *c = L->c;
    if (nv == 2) {
        uint32_t li = L->cb->node_res[vars[0]].id;
        LocalId kc = kir_local(c, L->b, TY_I64, node(L, vars[0])->a, span(L, vars[0]), false);
        L->lmap[li] = kc;
        set_local(L, kc, lcopy(L, count), s);
    }
    NodeId v = vars[nv - 1];
    LocalId kl = kir_local(c, L->b, et, node(L, v)->a, span(L, v), false);
    L->lmap[L->cb->node_res[v].id] = kl;
    return kl;
}

/* A `for` over a stored range value, an iterator advanced in place (5.13,
 * 6.5): each step reads `first`, and moves it toward `last` by the stride,
 * or marks the range empty once it has given `last`. */
static void lower_stored_range_for(Lower *L, NodeId s, LoopFrame frame, TypeId it_type)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    LoopRecord lr = ast_loop_record(L->ast, s);
    const uint32_t *vars = ast_list(L->ast, lr.vars);
    Span sp = span(L, s);
    TypeId et = type_elem(c, type_underlying(c, it_type));
    TypeId w = type_is_signed(type_underlying(c, et)) ? TY_I128 : TY_U128;
    uint32_t nv = ast_list_len(L->ast, lr.vars);
    /* The loop iterates a copy of the range (6.5 rule 1): the range
     * itself keeps all its values. */
    LocalId t = temp(L, it_type, n->a);
    set_local(L, t, value(L, n->a), n->a);
    KirPlace rp = kir_place_local(L->b, t);
    LocalId count = 0;
    if (nv == 2) {
        count = temp(L, TY_I64, s);
        set_local(L, count, usize_const(L, 0), s);
    }
    KirPlace f[5];
    for (uint32_t i = 0; i < 5; i++)
        f[i] = kir_place_project(c, L->b, rp, (KirProj){ .kind = KP_FIELD, .a = i },
                                 i < 2 ? et : i == 2 ? TY_U128 : TY_BOOL);
    frame.defers = L->defers.len;
    vec_push(&c->arena, &L->loops, frame);
    BlockId head = lower_new_block(L), adv = lower_new_block(L), fin = lower_new_block(L), step = lower_new_block(L);
    BlockId down = lower_new_block(L), up = lower_new_block(L), body = lower_new_block(L);
    go(L, head, sp);
    L->bb = head;
    branch(L, kir_copy(f[4]), frame.brk, adv, sp);
    L->bb = adv;
    LocalId kl = range_vars(L, vars, nv, et, count, s);
    set_local(L, kl, kir_copy(f[0]), s);
    KirOperand at_end = compare(L, BOP_EQ, w, wide(L, kir_copy(f[0]), w, s), wide(L, kir_copy(f[1]), w, s), s, 0);
    branch(L, at_end, fin, step, sp);
    L->bb = fin;
    assign(L, f[4], rv_use(L, kir_const(c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = 1 })), sp);
    go(L, body, sp);
    L->bb = step;
    branch(L, kir_copy(f[3]), down, up, sp);
    for (int d = 0; d < 2; d++) {
        L->bb = d ? up : down;
        KirOperand nx = arith(L, d ? BOP_ADD : BOP_SUB, w, wide(L, kir_copy(f[0]), w, s),
                              wide(L, kir_copy(f[2]), w, s), s);
        assign(L, f[0], w == et ? rv_use(L, nx) : rv_ops(L, KR_CAST, et, &nx, 1), sp);
        go(L, body, sp);
    }
    L->bb = body;
    lower_block(L, n->b);
    go(L, frame.cont, sp);
    L->bb = frame.cont;
    if (nv == 2)
        set_local(L, count, arith(L, BOP_ADD, TY_I64, lcopy(L, count), usize_const(L, 1), s), s);
    go(L, head, sp);
    L->loops.len--;
    L->bb = frame.brk;
}

/* Whether a `for` variable, or a name inside its tuple binding, is
 * bound to an element in place (`mut`, 6.5). */
static bool for_var_mut(Lower *L, NodeId v, int depth)
{
    const Node *n = node(L, v);
    if (n->kind == N_FOR_VAR)
        return L->cb->node_res[v].kind == RES_LOCAL
            && L->cb->locals.items[L->cb->node_res[v].id].kind == LK_ELEM_REF;
    if (n->kind != N_FOR_TUPLE || depth > 200)
        return false;
    for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++)
        if (for_var_mut(L, ast_list(L->ast, n->a)[i], depth + 1))
            return true;
    return false;
}

static void finish_for_each(Lower *L, NodeId s, KirOperand result, LocalId env, const uint32_t *esc, uint32_t nesc)
{
    blk_dispatch(L, env, esc, nesc, s);
    if (node(L, s)->flags & NF_TRY_FOR)
        (void)unwrap_result(L, s, result, span(L, s), (Res){ 0 });
}

/* `for (x in e)` over a declared type (6.5 rule 3): `e.each() do (x)
 * body`, or `each_mut`, `each_move`, a method in the checker's Res of the
 * loop, through a `dyn` value's table or directly. */
static void lower_for_each(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    Res r = L->cb->node_res[s];
    Res br = L->cb->node_res[n->b];
    NodeId recv = n->a;
    LocalId env = 0;
    uint32_t *esc = NULL, nesc = 0;
    if (r.kind == RES_DYN_METHOD) {
        KirOperand ro = borrow_recv(L, value(L, recv), recv);
        IfaceMethod im;
        if (!iface_method(c, type_elem(c, ro.type), ro.type, r.id, &im)) {
            not_implemented(c, L->ast, s, "this `for` over a `dyn` value");
            return;
        }
        TypeId bt = type_fn_param(c, im.type, 1);
        KirOperand bv = lower_block_value(L, br.id, s, n->b, bt, &env, &esc, &nesc);
        KirOperand result = dyn_call(L, ro, r.id, &bv, 1, type_fn_ret(c, im.type),
                                     type_fn_param_mode(c, im.type, 0) == PM_MUT, s);
        finish_for_each(L, s, result, env, esc, nesc);
        return;
    }
    DeclId d = r.id;
    TypeId sig = decl_get(c, d)->type;
    if (r.aux)
        sig = type_subst(c, sig, d, type_list(c, r.aux), type_list_len(c, r.aux));
    ParamMode mode = type_fn_param_mode(c, sig, 0);
    TypeId st = type_fn_param(c, sig, 0);
    KirOperand args[2];
    if (lower_param_by_ref(c, d, 0)) {
        args[0] = lent_value(L, recv);      /* method_call lends it */
    } else if (mode == PM_MUT) {
        KirPlace pl = place_of(L, recv);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, st, true), .place = pl };
        args[0] = to_temp(L, rv, recv);
    } else if (mode == PM_MOVE) {
        args[0] = stable(L, own_implicit(L, recv, value(L, recv)), recv);
    } else {
        args[0] = borrow_arg_(L, lent_value(L, recv), recv, true);
    }
    TypeId bt = type_fn_param(c, sig, 1);
    args[1] = lower_block_value(L, br.id, s, n->b, bt, &env, &esc, &nesc);
    KirOperand result = method_call(L, r, args, 2, s);
    finish_for_each(L, s, result, env, esc, nesc);
}

static void lower_for(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    if (L->cb->node_flags[s] & NODE_BLOCK_LOOP) {
        lower_for_each(L, s);
        return;
    }
    LoopRecord lr = ast_loop_record(L->ast, s);
    uint32_t nv = ast_list_len(L->ast, lr.vars);
    const uint32_t *vars = ast_list(L->ast, lr.vars);
    Span sp = span(L, s);
    BlockId exit = lower_new_block(L), cont = lower_new_block(L);
    /* The loop's frame begins after the iterable is evaluated: its
     * temporaries live until the end of the loop (5.1). */
    LoopFrame frame = { s, exit, cont, 0 };
    TypeId it_type = ntype(L, n->a);
    /* A distinct type over a range loops as the range (3.3). */
    bool range = it_type && type_kind(c, type_underlying(c, it_type)) == TY_RANGE;
    if (range && !range_in_place(L, n->a, 0)) {
        lower_stored_range_for(L, s, frame, it_type);
        return;
    }
    if (range) {
        TypeId et = type_elem(c, it_type);
        TypeId w = type_is_signed(type_underlying(c, et)) ? TY_I128 : TY_U128;
        /* Without a step, the values are first, first ± 1, ..., last, and
         * the loop tests `cur == last` before it moves cur, so cur never
         * leaves T: it counts in T itself. */
        if (et == type_underlying(c, et) && type_is_integer(et) && et != TY_I128 && et != TY_U128
            && !range_steps(L, n->a, 0))
            w = et;
        RangeIter it;
        if (!lower_range(L, n->a, w, &it, exit, 0)) {
            not_implemented(c, L->ast, s, "this range");
            return;
        }
        frame.defers = L->defers.len;
        vec_push(&c->arena, &L->loops, frame);
        LocalId cur = temp(L, w, s);
        set_local(L, cur, lcopy(L, it.first), s);
        LocalId count = 0;
        if (nv == 2) {
            count = temp(L, TY_I64, s);
            set_local(L, count, usize_const(L, 0), s);
        }
        BlockId body = lower_new_block(L);
        L->b->blocks.items[body].unroll_hint = (uint16_t)lr.unroll;
        go(L, body, sp);
        L->bb = body;
        LocalId kl = range_vars(L, vars, nv, et, count, s);
        KirOperand cv = lcopy(L, cur);
        if (w != et) {
            KirRvalue rv = rv_ops(L, KR_CAST, et, &cv, 1);
            assign(L, kir_place_local(L->b, kl), rv, sp);
        } else {
            set_local(L, kl, cv, s);
        }
        lower_block(L, n->b);
        go(L, cont, sp);
        L->bb = cont;
        KirOperand at_end = compare(L, BOP_EQ, w, lcopy(L, cur), lcopy(L, it.last), s, 0);
        BlockId step = lower_new_block(L);
        branch(L, at_end, exit, step, sp);
        L->bb = step;
        set_local(L, cur, arith(L, it.desc ? BOP_SUB : BOP_ADD, w, lcopy(L, cur), lcopy(L, it.k), s), s);
        if (nv == 2)
            set_local(L, count, arith(L, BOP_ADD, TY_I64, lcopy(L, count), usize_const(L, 1), s), s);
        go(L, body, sp);
    } else if (L->cb->node_res[s].kind == RES_METHOD) {
        /* A consuming loop over a List or an array (6.5, for_take): the
         * operand moves into the collection's `loop_take`, an array
         * wrapped in the prelude's ArrayLoop first, and `next` hands each
         * element over until it returns null. */
        Res ir = L->cb->node_res[n->b];
        KirOperand recv = own_implicit(L, n->a, value(L, n->a));
        if (type_kind(c, type_underlying(c, recv.type)) == TY_ARRAY) {
            const Type *ty = type_get(c, type_underlying(c, recv.type));
            TypeId args[2] = { type_elem(c, type_underlying(c, recv.type)),
                               (ty->flags & TYF_PLEN) ? (TypeId)ty->n : type_constarg(c, TY_I64, ty->n) };
            TypeId at = instantiate_type(c, c->prog->array_loop_decl, args);
            recv = own(L, n->a, to_temp(L, rv_ops(L, KR_AGGREGATE, at, &recv, 1), n->a));
        }
        KirOperand r = method_call(L, ir, &recv, 1, s);
        KirPlace itp = operand_place(L, r, s);
        frame.defers = L->defers.len;
        vec_push(&c->arena, &L->loops, frame);
        LocalId count = temp(L, TY_I64, s);
        set_local(L, count, usize_const(L, 0), s);
        BlockId head = lower_new_block(L), body = lower_new_block(L);
        go(L, head, sp);
        L->bb = head;
        TypeId bt = type_borrow(c, itp.type, true);
        KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = bt, .place = itp };
        KirOperand nrecv = to_temp(L, ref, s);
        KirOperand got = method_call(L, L->cb->node_res[s], &nrecv, 1, s);
        KirPlace gp = operand_place(L, got, s);
        /* The element `next` returned is destroyed after each iteration,
         * and when the loop is left (7.4). */
        KirOperand go_on = kir_copy(gp);
        branch(L, to_temp(L, rv_ops(L, KR_OPT_IS_SOME, TY_BOOL, &go_on, 1), s), body, exit, sp);
        L->bb = body;
        TypeId et = type_elem(c, type_underlying(c, gp.type));
        KirPlace elem = kir_place_project(c, L->b, gp, (KirProj){ .kind = KP_OPT_VALUE }, et);
        /* A name bound to an element of a type that is moved or counted
         * owns it, as a `let` would, so the body may move it on; the
         * element was returned by value (6.5). */
        NodeId ev = vars[nv - 1];
        bool consuming = (L->cb->node_flags[s] & NODE_MOVING) != 0 && tracked(L, et);
        bool owns = tracked(L, et) && node(L, ev)->kind != N_FOR_TUPLE && L->cb->node_res[ev].kind == RES_LOCAL;
        if (owns || consuming)
            elem = opt_value(L, consumed_place(L, s, kir_copy(gp), s));
        for (uint32_t i = 0; i < nv; i++) {
            bool is_index = nv == 2 && i == 0;
            if (consuming && !is_index) {
                /* The owned names of a consuming loop take their parts of
                 * the element, as a `let` binding does (6.5). */
                LocalId t = temp(L, et, s);
                assign(L, kir_place_local(L->b, t), rv_use(L, kir_copy(elem)), sp);
                bind_consumed(L, vars[i], kir_place_local(L->b, t), 0);
                continue;
            }
            if (node(L, vars[i])->kind == N_FOR_TUPLE) {
                bind_destructure(L, vars[i], elem, false, 0);
                continue;
            }
            uint32_t lv = L->cb->node_res[vars[i]].id;
            if (L->cb->node_res[vars[i]].kind != RES_LOCAL)
                continue;
            const LocalInfo *li = &L->cb->locals.items[lv];
            KirPlace ep = elem;
            TypeId kt = is_index ? TY_I64 : et;
            if (!is_index && li->kind == LK_VALUE && type_kind(c, et) == TY_BORROW && type_elem(c, et) == li->type) {
                /* The element itself, of type T, read through the `&T`
                 * the collection's iterator gave: a copy (6.5). */
                ep = kir_place_project(c, L->b, elem, (KirProj){ .kind = KP_DEREF }, li->type);
                kt = li->type;
            }
            LocalId kl = kir_local(c, L->b, kt, li->name, span(L, vars[i]), false);
            L->lmap[lv] = kl;
            if (is_index) {
                set_local(L, kl, lcopy(L, count), s);
            } else {
                if (owns)
                    make_owner(L, kl, true);
                assign(L, kir_place_local(L->b, kl), rv_use(L, kir_copy(ep)), sp);
            }
        }
        lower_block(L, n->b);
        go(L, cont, sp);
        L->bb = cont;
        flush_temps(L, frame.defers, s);
        if (nv == 2)
            set_local(L, count, arith(L, BOP_ADD, TY_I64, lcopy(L, count), usize_const(L, 1), s), s);
        go(L, head, sp);
    } else {
        /* Arrays and slices, by index; a List as its slice. An array is
         * indexed through a reference held for the whole loop, which
         * borrows it (7.3), mutably for a loop with a `mut` name. */
        bool mut = false;
        for (uint32_t i = 0; i < nv; i++)
            mut |= for_var_mut(L, vars[i], 0);
        /* A loop that only reads the elements borrows its operand: an
         * `if` or `match` there lends the branch it chooses (5.12). */
        KirPlace base = mut ? place_of(L, n->a) : lent_place(L, n->a);
        if (type_kind(c, type_underlying(c, base.type)) == TY_ARRAY && !misaligned(L, base, base.type)) {
            TypeId rt = type_borrow(c, base.type, mut);
            KirRvalue rv = { .kind = KR_REF, .flags = mut ? KRF_MUT : 0, .type = rt, .place = base };
            LocalId h = temp(L, rt, s);
            assign(L, kir_place_local(L->b, h), rv, sp);
            base = kir_place_project(c, L->b, kir_place_local(L->b, h), (KirProj){ .kind = KP_DEREF }, base.type);
        }
        /* A List's slice is read-only unless the loop has a `mut` name. */
        KirPlace seq = seq_place(L, base, mut, s);
        KirOperand len = stable(L, len_of(L, seq, s), s);
        frame.defers = L->defers.len;
        vec_push(&c->arena, &L->loops, frame);
        LocalId idx = temp(L, TY_I64, s);
        set_local(L, idx, usize_const(L, 0), s);
        BlockId head = lower_new_block(L), body = lower_new_block(L);
        go(L, head, sp);
        L->bb = head;
        KirOperand more = compare(L, BOP_LT, TY_I64, lcopy(L, idx), len, s, 0);
        branch(L, more, body, exit, sp);
        L->bb = body;
        TypeId et = type_elem(c, type_underlying(c, seq.type));
        KirPlace elem = kir_place_project(c, L->b, seq, (KirProj){ .kind = KP_INDEX, .a = idx }, et);
        for (uint32_t i = 0; i < nv; i++) {
            uint32_t lv = L->cb->node_res[vars[i]].id;
            const LocalInfo *li = node(L, vars[i])->kind == N_FOR_TUPLE ? NULL : &L->cb->locals.items[lv];
            bool is_index = nv == 2 && i == 0;
            if (node(L, vars[i])->kind == N_FOR_TUPLE) {
                /* Names bound by reference: `mut` ones, and every part
                 * of an element that is not plain. */
                if (type_class(c, et) != TC_PLAIN || for_var_mut(L, vars[i], 0))
                    packed_ref(L, elem, et, vars[i]);
                bind_destructure(L, vars[i], elem, false, 0);
            } else if (is_index) {
                LocalId kl = kir_local(c, L->b, TY_I64, li->name, span(L, vars[i]), false);
                L->lmap[lv] = kl;
                set_local(L, kl, lcopy(L, idx), s);
            } else if ((node(L, vars[i])->flags & NF_FOR_REF) != 0) {
                packed_ref(L, elem, et, vars[i]);
                TypeId rt = type_borrow(c, et, false);
                LocalId kl = kir_local(c, L->b, rt, li->name, span(L, vars[i]), false);
                L->lmap[lv] = kl;
                KirRvalue rv = { .kind = KR_REF, .type = rt, .place = elem };
                assign(L, kir_place_local(L->b, kl), rv, sp);
            } else if (li->kind == LK_ELEM_REF) {
                packed_ref(L, elem, et, vars[i]);
                TypeId rt = type_borrow(c, et, true);
                LocalId kl = kir_local(c, L->b, rt, li->name, span(L, vars[i]), false);
                L->lmap[lv] = kl;
                KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = rt, .place = elem };
                assign(L, kir_place_local(L->b, kl), rv, sp);
            } else if (li->kind == LK_ELEM_VIEW) {
                /* The element itself, through a read-only reference (6.5
                 * rule 2). Over an array of plain elements inside a
                 * `@packed` struct the checker made x a copy (LK_VALUE). */
                packed_ref(L, elem, et, vars[i]);
                TypeId rt = type_borrow(c, li->type, false);
                LocalId kl = kir_local(c, L->b, rt, li->name, span(L, vars[i]), false);
                L->lmap[lv] = kl;
                KirRvalue rv = { .kind = KR_REF, .type = rt, .place = elem };
                assign(L, kir_place_local(L->b, kl), rv, sp);
            } else {
                /* A copy of the element. */
                LocalId kl = kir_local(c, L->b, li->type, li->name, span(L, vars[i]), false);
                L->lmap[lv] = kl;
                assign(L, kir_place_local(L->b, kl), rv_use(L, kir_copy(elem)), sp);
            }
        }
        lower_block(L, n->b);
        go(L, cont, sp);
        L->bb = cont;
        set_local(L, idx, arith(L, BOP_ADD, TY_I64, lcopy(L, idx), usize_const(L, 1), s), s);
        go(L, head, sp);
    }
    L->loops.len--;
    L->bb = exit;
}

/* ---- Statements -------------------------------------------------------------------------------- */

static const BinaryOp assign_binop[] = {
    [AOP_ADD] = BOP_ADD, [AOP_SUB] = BOP_SUB, [AOP_MUL] = BOP_MUL, [AOP_DIV] = BOP_DIV,
    [AOP_REM] = BOP_REM, [AOP_ADD_WRAP] = BOP_ADD_WRAP, [AOP_SUB_WRAP] = BOP_SUB_WRAP,
    [AOP_MUL_WRAP] = BOP_MUL_WRAP, [AOP_BIT_AND] = BOP_BIT_AND, [AOP_BIT_OR] = BOP_BIT_OR,
    [AOP_BIT_XOR] = BOP_BIT_XOR, [AOP_SHL] = BOP_SHL, [AOP_SHR] = BOP_SHR,
};

/* A name, or tuple binding, of a consuming loop (6.5), bound to the owned
 * value at v, the part of a temporary that owns nothing: each name's
 * local owns its part, destroyed at the end of the turn, and a part bound
 * to `_` is destroyed now. A name the checker typed `&T`, as an
 * iterator's element is, is a reference to that local, through which
 * own() moves the element out (deref_owner). */
static void bind_consumed(Lower *L, NodeId b, KirPlace v, int depth)
{
    Compiler *c = L->c;
    const Node *n = node(L, b);
    if (depth > 200)
        return;
    if (n->kind == N_FOR_VAR) {
        Res r = L->cb->node_res[b];
        if (r.kind != RES_LOCAL) {
            drop_place(L, v, 0, span(L, b));
            return;
        }
        const LocalInfo *li = &L->cb->locals.items[r.id];
        LocalId ow = kir_local(c, L->b, v.type, li->name, span(L, b), true);
        make_owner(L, ow, false);
        assign(L, kir_place_local(L->b, ow), rv_use(L, kir_copy(v)), span(L, b));
        vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .dead = ow }));
        if (L->b->locals.items[ow].flag)
            vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .drop = ow }));
        LocalId kl = ow;
        if (li->type != v.type && type_kind(c, li->type) == TY_BORROW) {
            kl = kir_local(c, L->b, li->type, li->name, span(L, b), false);
            KirRvalue rv = { .kind = KR_REF, .type = li->type, .place = kir_place_local(L->b, ow) };
            assign(L, kir_place_local(L->b, kl), rv, span(L, b));
            u32map_put(&c->arena, &L->deref_owner, kl + 1, ow + 1);
        }
        L->lmap[r.id] = kl;
        return;
    }
    TypeId t = type_underlying(c, v.type);
    for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
        KirPlace ev = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_TUPLE, .a = i }, type_list(c, t)[i]);
        bind_consumed(L, ast_list(L->ast, n->a)[i], ev, depth + 1);
    }
}

static void bind_destructure(Lower *L, NodeId b, KirPlace v, bool user, int depth)
{
    Compiler *c = L->c;
    const Node *n = node(L, b);
    if (depth > 200)
        return;
    if (n->kind == N_BIND_NAME || n->kind == N_FOR_VAR) {
        Res r = L->cb->node_res[b];
        if (r.kind != RES_LOCAL) {
            /* `_` in a binding of an owned value: destroyed now. */
            if (user)
                drop_place(L, v, 0, span(L, b));
            return;
        }
        const LocalInfo *li = &L->cb->locals.items[r.id];
        if (li->kind == LK_ELEM_REF) {
            /* A `mut` name of a `for` tuple binding: a reference to its
             * part of the element, in place (6.5). */
            TypeId rt = type_borrow(c, v.type, true);
            LocalId kl = kir_local(c, L->b, rt, li->name, span(L, b), false);
            L->lmap[r.id] = kl;
            KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = rt, .place = v };
            assign(L, kir_place_local(L->b, kl), rv, span(L, b));
            return;
        }
        if (li->kind == LK_ELEM_VIEW) {
            /* A name of a `for` tuple binding over an `&T` part, or a
             * part within one: a read-only reference to it, through which
             * the name is its target (6.5). */
            bool ref = type_kind(c, v.type) == TY_BORROW;
            TypeId rt = ref ? v.type : type_borrow(c, v.type, false);
            LocalId kl = kir_local(c, L->b, rt, li->name, span(L, b), false);
            L->lmap[r.id] = kl;
            KirRvalue rv = ref ? rv_use(L, kir_copy(v)) : (KirRvalue){ .kind = KR_REF, .type = rt, .place = v };
            assign(L, kir_place_local(L->b, kl), rv, span(L, b));
            return;
        }
        if (!user && type_kind(c, v.type) == TY_BORROW && type_elem(c, v.type) == li->type)
            v = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_DEREF }, li->type);   /* (&K, &V) */
        LocalId kl = kir_local(c, L->b, li->type, li->name, span(L, b), user);
        if (user)
            make_owner(L, kl, false);
        L->lmap[r.id] = kl;
        /* A name of a `for` tuple binding stands for its part of the
         * element, as a pattern binding does (6.5, 7.3 rule 5). */
        KirRvalue rv = rv_use(L, kir_copy(v));
        if (!user)
            rv.flags |= KRF_BORROW;
        assign(L, kir_place_local(L->b, kl), rv, span(L, b));
        return;
    }
    if (!user && type_kind(c, v.type) == TY_BORROW)
        /* A `for` tuple binding of an `&(A, B)`: its target's parts (6.5). */
        v = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_DEREF }, type_elem(c, v.type));
    TypeId t = type_underlying(c, v.type);
    for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
        KirPlace ev = kir_place_project(c, L->b, v, (KirProj){ .kind = KP_TUPLE, .a = i }, type_list(c, t)[i]);
        bind_destructure(L, ast_list(L->ast, n->a)[i], ev, user, depth + 1);
    }
}

static void lower_binding(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    if (n->op == BK_CONST)
        return;
    const Node *bn = node(L, n->a);
    uint32_t mark = L->defers.len;
    if (bn->kind == N_BIND_NAME) {
        Res r = L->cb->node_res[n->a];
        if (r.kind != RES_LOCAL) {
            if (n->c)
                (void)value(L, n->c);
            flush_temps(L, mark, s);
            return;
        }
        const LocalInfo *li = &L->cb->locals.items[r.id];
        LocalId kl = kir_local(c, L->b, li->type, li->name, span(L, n->a), true);
        if (li->is_workgroup)
            L->b->locals.items[kl].is_workgroup = true;
        make_owner(L, kl, false);
        if (n->c) {
            KirOperand o = value(L, n->c);
            if (o.type != TY_NEVER && ntype(L, n->c) != TY_NEVER)
                assign(L, kir_place_local(L->b, kl), rv_use(L, own(L, n->c, o)), span(L, s));
        }
        L->lmap[r.id] = kl;
        /* The initializer's temporaries are destroyed; the local lives to
         * the end of its block (7.4). */
        flush_temps(L, mark, s);
        vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .dead = kl }));
        if (L->b->locals.items[kl].flag)
            vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .drop = kl }));
        return;
    }
    TypeId vt = ntype(L, n->c);
    if (tracked(L, vt)) {
        /* The value moves into a temporary that owns nothing, whose parts
         * the bindings take; a part bound to `_` is destroyed now. */
        KirOperand o = own(L, n->c, value(L, n->c));
        LocalId t = temp(L, vt, n->c);
        assign(L, kir_place_local(L->b, t), rv_use(L, o), span(L, s));
        uint32_t first = L->b->locals.len;
        bind_destructure(L, n->a, kir_place_local(L->b, t), true, 0);
        uint32_t last = L->b->locals.len;
        flush_temps(L, mark, s);
        for (LocalId l = first; l < last; l++)
            if (L->b->locals.items[l].user) {
                vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .dead = l }));
                if (L->b->locals.items[l].flag)
                    vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .drop = l }));
            }
        return;
    }
    KirPlace v = place_of(L, n->c);
    if (v.base_kind == KB_LOCAL && !L->b->locals.items[v.base].user && v.nproj == 0) {
        bind_destructure(L, n->a, v, true, 0);
        flush_temps(L, mark, s);
        return;
    }
    LocalId t = temp(L, ntype(L, n->c), n->c);
    assign(L, kir_place_local(L->b, t), rv_use(L, kir_copy(v)), span(L, s));
    bind_destructure(L, n->a, kir_place_local(L->b, t), true, 0);
    flush_temps(L, mark, s);
}

static void lower_assign(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    Span sp = span(L, s);
    const Node *tn = node(L, n->a);
    if (tn->kind == N_NAME && L->cb->node_res[n->a].kind == RES_NONE) {
        /* `_ = e;`: a temporary (5.1), destroyed at the end of the
         * statement. */
        KirOperand o = value(L, n->b);
        TypeId t = ntype(L, n->b);
        if (t != TY_VOID && t != TY_NEVER && o.kind != KO_CONST) {
            if (o.kind == KO_COPY && o.place.base_kind == KB_LOCAL
                && !L->b->locals.items[o.place.base].owner)
                return;
            LocalId tl = result_temp(L, t, n->b);
            assign(L, kir_place_local(L->b, tl), rv_use(L, own(L, n->b, o)), sp);
        }
        return;
    }
    /* The right side first, then the place, fixed once (its indexes and
     * bounds checks), then the store (5.1, 6.2). */
    NodeId tx = n->a;
    while (node(L, tx)->kind == N_PAREN)
        tx = node(L, tx)->a;
    if (n->op == AOP_ASSIGN && node(L, tx)->kind == N_NAME && L->cb->node_res[tx].kind == RES_LOCAL
        && L->cb->locals.items[L->cb->node_res[tx].id].kind == LK_MUT_PARAM
        && type_is_mut_view(c, ntype(L, n->a)))
        L->mv_store_rhs = n->b;
    KirOperand v = value(L, n->b);
    if (ntype(L, n->b) == TY_NEVER)
        return;
    if (n->op == AOP_ASSIGN)
        v = own(L, n->b, v);
    v = stable(L, v, n->b);
    if (tn->kind == N_MEMBER && L->cb->node_res[n->a].kind == RES_SWIZZLE && L->cb->node_res[n->a].id > 1) {
        /* `v.xy = w`: the value, then the place, then lane by lane. */
        Res r = L->cb->node_res[n->a];
        TypeId t = ntype(L, n->a);
        TypeId lane = type_elem(c, type_underlying(c, t));
        KirPlace base = place_of(L, tn->a);
        if (n->op != AOP_ASSIGN) {
            KirOperand cur = swizzle_lanes(L, base, r, t, s);
            KirOperand ops[2] = { cur, v };
            BinaryOp bop = kernel_wrap_op(L, assign_binop[n->op], t);
            KirRvalue rv = rv_ops(L, KR_BINARY, t, ops, 2);
            rv.op = bop;
            rv.flags = (bop == BOP_ADD_WRAP || bop == BOP_SUB_WRAP || bop == BOP_MUL_WRAP) ? 0 : KRF_CHECKED;
            v = to_temp(L, rv, s);
        }
        v = to_temp(L, rv_use(L, v), s);
        for (uint32_t i = 0; i < r.id && i < 4; i++)
            assign(L, lane_place(L, base, (r.aux >> (2 * i)) & 3, lane),
                   rv_use(L, kir_copy(lane_place(L, v.place, i, lane))), sp);
        return;
    }
    KirPlace p;
    if (!lower_place(L, n->a, &p)) {
        not_implemented(c, L->ast, s, "assignment to this place");
        return;
    }
    if (n->op == AOP_ASSIGN) {
        bool is_out_deref = p.base_kind == KB_LOCAL && p.nproj == 1
            && L->b->projs.items[p.first_proj].kind == KP_DEREF
            && L->b->locals.items[p.base].is_out_param;
        if (is_out_deref) {
            LocalId fl = L->b->locals.items[p.base].flag;
            if (needs_drop(L, p.type) && fl) {
                BlockId do_drop = lower_new_block(L);
                BlockId after = lower_new_block(L);
                branch(L, lcopy(L, fl), do_drop, after, sp);
                L->bb = do_drop;
                drop_place(L, p, 0, sp);
                go(L, after, sp);
                L->bb = after;
            }
            assign(L, p, rv_use(L, v), sp);
            if (fl)
                assign(L, kir_place_local(L->b, fl), rv_use(L, bool_const(L, true)), sp);
            return;
        }
        /* Destroying the old value of a place reached through a
         * reference runs drop glue, which may reach the place's object
         * (7.6): the old value moves out and the new one in before it is
         * destroyed (6.2). */
        bool detach = false;
        if (needs_drop(L, ntype(L, n->a)))
            for (uint32_t i = 0; i < p.nproj && !detach; i++)
                detach = L->b->projs.items[p.first_proj + i].kind == KP_DEREF;
        if (detach) {
            LocalId old = temp(L, p.type, n->a);
            assign(L, kir_place_local(L->b, old), rv_use(L, kir_copy(p)), sp);
            assign(L, p, rv_use(L, v), sp);
            drop_place(L, kir_place_local(L->b, old), 0, sp);
            return;
        }
        if (needs_drop(L, p.type)) {
            if (p.base_kind == KB_LOCAL && p.nproj == 0)
                drop_local(L, p.base, sp);
            else
                drop_place(L, p, 0, sp);
        }
        assign(L, p, rv_use(L, v), sp);
        return;
    }
    BinaryOp op = kernel_wrap_op(L, assign_binop[n->op], p.type);
    if (op == BOP_ADD && p.type == TY_STR) {
        KirOperand cur = stable(L, kir_copy(p), s);
        KirOperand ops[2] = { cur, v };
        KirRvalue rv = rv_ops(L, KR_BUF, TY_STR, ops, 2);
        rv.op = KB_STR_CONCAT;
        KirOperand res = own(L, s, to_temp(L, rv, s));
        bool detach = false;
        for (uint32_t i = 0; i < p.nproj && !detach; i++)
            detach = L->b->projs.items[p.first_proj + i].kind == KP_DEREF;
        if (detach) {
            LocalId old = temp(L, p.type, n->a);
            assign(L, kir_place_local(L->b, old), rv_use(L, kir_copy(p)), sp);
            assign(L, p, rv_use(L, res), sp);
            drop_place(L, kir_place_local(L->b, old), 0, sp);
            return;
        }
        if (p.base_kind == KB_LOCAL && p.nproj == 0)
            drop_local(L, p.base, sp);
        else
            drop_place(L, p, 0, sp);
        assign(L, p, rv_use(L, res), sp);
        return;
    }
    KirOperand cur = stable(L, kir_copy(p), s);
    KirOperand ops[2] = { cur, v };
    KirRvalue rv = rv_ops(L, KR_BINARY, p.type, ops, 2);
    rv.op = op;
    rv.flags = (op == BOP_ADD_WRAP || op == BOP_SUB_WRAP || op == BOP_MUL_WRAP) ? 0 : KRF_CHECKED;
    assign(L, p, rv, sp);
}

/* ---- scope and select (11.2-11.5; DESIGN.md 7.3, 7.6) ------------------------------- */

/* `scope (options) { ... }`: the handle is made by bhop_task_scope_begin
 * from the options, and every exit from the block, its normal end
 * included, waits for its tasks (bhop_task_scope_end) before the block's
 * deferred statements run and its locals are destroyed. */
static void lower_scope(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    Span sp = span(L, s);
    uint32_t mark = L->defers.len;
    LocalId h = bind_local(L, L->cb->node_res[s].id, s);
    TypeId ht = L->b->locals.items[h].type;
    assign(L, kir_place_local(L->b, h), rv_use(L, kir_const(c, L->b, ht, zero_value(c, ht))), sp);
    /* bhop_task_scope_begin(&mut handle, flags, timeout, deadline). */
    KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, ht, true),
                      .place = kir_place_local(L->b, h) };
    KirOperand ops[4] = { to_temp(L, ref, s), kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT }),
                          kir_const(c, L->b, TY_I64, (ConstValue){ .kind = CV_INT }),
                          kir_const(c, L->b, TY_I64, (ConstValue){ .kind = CV_INT }) };
    uint32_t flags = 0;
    for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
        const Node *on = node(L, ast_list(L->ast, n->a)[i]);
        const char *name = sym_text(&c->names, on->a);
        if (!on->b) {
            if (!strcmp(name, "fail_fast"))
                flags |= 1;
            continue;
        }
        /* A Duration or an Instant: both hold nanoseconds. */
        uint32_t slot = !strcmp(name, "timeout") ? 2 : 3;
        flags |= slot == 2 ? 2 : 4;
        ops[slot] = stable(L, value(L, on->b), on->b);
    }
    ops[1] = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = flags });
    runtime_call(L, "bhop_task_scope_begin", ops, 4, s);
    vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .dead = h }));
    vec_push(&c->arena, &L->task_scopes, ((TaskScope){ h, L->defers.len, (flags & 1) != 0, s }));
    const Node *bn = node(L, n->b);
    uint32_t inner = L->defers.len;
    for (uint32_t i = 0; i < ast_list_len(L->ast, bn->a); i++)
        lower_stmt(L, ast_list(L->ast, bn->a)[i]);
    leave_task_scopes(L, inner - 1, n->b, false, DM_NORMAL);
    run_defers(L, inner, DM_NORMAL, n->b);
    L->defers.len = inner;
    L->task_scopes.len--;
    run_defers(L, mark, DM_NORMAL, s);
    L->defers.len = mark;
}

/* A `select` without a `cancelled` arm in cancelled code fails the
 * function with its error type's cancellation error, E.cancelled(), or
 * for `Error` the runtime's `Cancelled` (11.5). */
static void select_cancelled(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    TypeId et = type_kind(c, L->ret) == TY_ERRUNION ? type_err(c, L->ret) : TY_ERROR;
    if (et == TY_ANYERROR) {
        LocalId t = temp(L, et, s);
        assign(L, kir_place_local(L->b, t), rv_use(L, kir_const(c, L->b, et, zero_value(c, et))), span(L, s));
        KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, et, true),
                          .place = kir_place_local(L->b, t) };
        KirOperand o = to_temp(L, ref, s);
        runtime_call(L, "bhop_task_cancel_error", &o, 1, s);
        return_error(L, kir_copy(kir_place_local(L->b, t)), s, NULL);
        return;
    }
    InstId mi = et != TY_ERROR ? method_inst(L, et, intern(&c->names, "cancelled", 9)) : 0;
    if (!mi) {
        not_implemented(c, L->ast, s, "a `select` without a `cancelled` arm here");
        terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = span(L, s) });
        return;
    }
    DeclId md = L->kp->instances.items[mi].fn;
    KirOperand f = { .kind = KO_FN, .type = decl_get(c, md)->type, .inst = mi, .decl = md };
    LocalId t = temp(L, et, s);
    assign(L, kir_place_local(L->b, t), rv_ops(L, KR_CALL, et, &f, 1), span(L, s));
    return_error(L, kir_copy(kir_place_local(L->b, t)), s, NULL);
}

/* `select { ... }`: the operations are evaluated in order, then
 * bhop_task_select(ops, flags, &index) completes one, or picks the default
 * or cancelled arm; each arm takes its operation's result
 * (bhop_task_op_result). Without a `cancelled` arm, cancellation fails the
 * function with E.cancelled() (part 2: bhop_task_select_cancelled, here a
 * path that does not return). A `move self` operation such as `join_op`
 * leaves its receiver in place until its arm runs, which moves it. */
static void lower_select(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    Span sp = span(L, s);
    uint32_t na = ast_list_len(L->ast, n->a);
    const NodeId *arms = ast_list(L->ast, n->a);
    KirOperand *opv = arena_alloc(KIR_AR(c), (na + 1) * sizeof *opv);
    NodeId *recv = arena_alloc(&c->arena, (na + 1) * sizeof *recv);
    uint32_t nops = 0, flags = 0;
    int32_t dflt = -1, canc = -1;
    for (uint32_t i = 0; i < na; i++) {
        const Node *an = node(L, arms[i]);
        Res ar = L->cb->node_res[arms[i]];
        recv[i] = 0;
        if (ar.aux == SEL_DEFAULT) {
            dflt = (int32_t)i;
            flags |= 1;
            continue;
        }
        if (ar.aux == SEL_CANCELLED) {
            canc = (int32_t)i;
            flags |= 2;
            continue;
        }
        NodeId op = an->b;
        while (node(L, op)->kind == N_PAREN)
            op = node(L, op)->a;
        const Node *on = node(L, op);
        Res cr = node(L, op)->kind == N_CALL ? L->cb->node_res[on->a] : (Res){ 0 };
        if (cr.kind == RES_METHOD && type_fn_param_mode(c, decl_get(c, cr.id)->type, 0) == PM_MOVE) {
            NodeId cal = node(L, on->a)->kind == N_INDEX ? node(L, on->a)->a : on->a;
            NodeId rcv = node(L, cal)->a;
            if (spawn_root(L, rcv) != UINT32_MAX && node(L, rcv)->kind == N_NAME)
                recv[i] = rcv;
        }
        L->keep_recv = recv[i];
        uint32_t mark = L->defers.len;
        KirOperand o = value(L, an->b);
        L->keep_recv = 0;
        /* The operation lives until the select completes. */
        LocalId ol = temp(L, o.type, an->b);
        assign(L, kir_place_local(L->b, ol), rv_use(L, o), span(L, an->b));
        (void)mark;
        opv[nops++] = kir_copy(kir_place_local(L->b, ol));
    }
    /* bhop_task_select(op..., flags, &index). */
    LocalId idx = temp(L, TY_U32, s);
    assign(L, kir_place_local(L->b, idx), rv_use(L, kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT })), sp);
    KirRvalue iref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_U32, true),
                       .place = kir_place_local(L->b, idx) };
    KirOperand *sops = arena_alloc(KIR_AR(c), (nops + 2) * sizeof *sops);
    memcpy(sops, opv, nops * sizeof *sops);
    sops[nops] = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = flags });
    sops[nops + 1] = to_temp(L, iref, s);
    runtime_call(L, "bhop_task_select", sops, nops + 2, s);
    /* index: the operation's arm 0..nops-1, nops for the default arm,
     * nops + 1 for cancellation. */
    BlockId done = lower_new_block(L);
    uint32_t k = 0;
    for (uint32_t i = 0; i <= na; i++) {
        bool cancel_path = i == na;
        if (cancel_path && canc >= 0)
            break;
        uint32_t want = cancel_path ? nops + 1 : (int32_t)i == dflt ? nops : (int32_t)i == canc ? nops + 1 : k++;
        KirOperand cmp[2] = { kir_copy(kir_place_local(L->b, idx)),
                              kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = want }) };
        KirRvalue eq = rv_ops(L, KR_BINARY, TY_BOOL, cmp, 2);
        eq.op = BOP_EQ;
        BlockId yes = lower_new_block(L), no = lower_new_block(L);
        branch(L, to_temp(L, eq, s), yes, no, sp);
        L->bb = yes;
        if (cancel_path) {
            select_cancelled(L, s);
            L->bb = no;
            break;
        }
        const Node *an = node(L, arms[i]);
        Res ar = L->cb->node_res[arms[i]];
        uint32_t mark = L->defers.len;
        if (recv[i]) {
            /* The handle moves on this arm's path only (11.5). */
            KirOperand mv = own_implicit(L, recv[i], value(L, recv[i]));
            LocalId gone = temp(L, mv.type, recv[i]);
            assign(L, kir_place_local(L->b, gone), rv_use(L, mv), span(L, recv[i]));
        }
        if (ar.aux == SEL_OP && ar.id) {
            LocalId bl = bind_local(L, ar.id - 1, arms[i]);
            TypeId bt = L->b->locals.items[bl].type;
            vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .dead = bl }));
            make_owner(L, bl, true);
            /* The value is the runtime's: a placeholder here. */
            assign(L, kir_place_local(L->b, bl), rv_use(L, kir_const(c, L->b, bt, zero_value(c, bt))),
                   span(L, arms[i]));
            KirRvalue bref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, bt, true),
                               .place = kir_place_local(L->b, bl) };
            KirOperand rops[2] = { opv[want], to_temp(L, bref, arms[i]) };
            runtime_call_aux(L, "bhop_task_op_result", rops, 2, arms[i], 0);
        } else if (ar.aux == SEL_OP) {
            /* No binding: the result is destroyed. */
            TypeId ot = opv[want].type;
            TypeId rt = type_kind(c, ot) == TY_STRUCT && decl_get(c, type_decl(c, ot))->targs
                            ? decl_get(c, type_decl(c, ot))->targs[0] : TY_VOID;
            runtime_call_aux(L, "bhop_task_op_discard", &opv[want], 1, arms[i],
                             c->generic_trial ? 0 : drop_glue(L, rt, 0));
        }
        lower_block(L, an->c);
        run_defers(L, mark, DM_NORMAL, arms[i]);
        L->defers.len = mark;
        go(L, done, sp);
        L->bb = no;
    }
    go(L, done, sp);
    L->bb = done;
}

void lower_block(Lower *L, NodeId block)
{
    const Node *n = node(L, block);
    if (n->kind != N_BLOCK) {
        lower_stmt(L, block);
        return;
    }
    uint32_t mark = L->defers.len;
    for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++)
        lower_stmt(L, ast_list(L->ast, n->a)[i]);
    if (n->b)
        (void)value(L, n->b);
    run_defers(L, mark, DM_NORMAL, block);
    L->defers.len = mark;
}

static void lower_stmt_kind(Lower *L, NodeId s);

/* A statement; the temporaries it creates are destroyed at its end (5.1),
 * those of a binding's initializer before the binding's scope begins. */
static void lower_stmt(Lower *L, NodeId s)
{
    if (stack_deep()) {
        if (!L->c->too_deep)
            diag_at(L->c, L->ast, s, "nesting-too-deep", "the statement is nested too deeply to compile");
        L->c->too_deep = true;
        return;
    }
    uint32_t mark = L->defers.len;
    uint16_t k = node(L, s)->kind;
    /* A statement inside a held value (a block's) holds nothing of it. */
    lower_stmt_kind(L, s);
    if (k != N_BINDING && k != N_DEFER && k != N_ERRDEFER && L->defers.len > mark)
        flush_temps(L, mark, s);
}

static void lower_stmt_kind(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const Node *n = node(L, s);
    Span sp = span(L, s);
    switch (n->kind) {
    case N_BINDING:
        lower_binding(L, s);
        break;
    case N_ASSIGN:
        lower_assign(L, s);
        break;
    case N_EXPR_STMT:
        (void)value(L, n->a);
        break;
    case N_BLOCK:
        lower_block(L, s);
        break;
    case N_UNSAFE_STMT:
        lower_block(L, n->a);
        break;
    case N_IF_STMT: {
        BlockId done = lower_new_block(L);
        for (uint32_t i = 0; i < ast_list_len(L->ast, n->a); i++) {
            const Node *arm = node(L, ast_list(L->ast, n->a)[i]);
            BlockId yes = lower_new_block(L), no = lower_new_block(L);
            if (arm->flags & NF_LET) {
                /* Like one match arm (lower_match), which falls through to
                 * the next `else if` instead of trapping. */
                NodeId an = ast_list(L->ast, n->a)[i];
                bool moving = (L->cb->node_flags[an] & NODE_MOVING) != 0;
                KirPlace v = moving ? moving_operand(L, arm->c) : scrutinee_place(L, arm->c, an);
                uint32_t np = ast_list_len(L->ast, arm->a);
                for (uint32_t j = 0; j < np; j++) {
                    NodeId p = ast_list(L->ast, arm->a)[j];
                    BlockId next_alt = j + 1 < np ? lower_new_block(L) : no;
                    test_pattern(L, p, v, next_alt, 0);
                    L->mut_bind = (arm->flags & NF_MUT) != 0;
                    if (moving)
                        move_bindings(L, p, v);
                    else
                        bind_pattern(L, p, v, 0);
                    L->mut_bind = false;
                    go(L, yes, sp);
                    L->bb = next_alt;
                }
            } else {
                uint32_t mark = L->defers.len;
                KirOperand cond = value(L, arm->a);
                flush_temps(L, mark, arm->a);
                branch(L, cond, yes, no, sp);
            }
            L->bb = yes;
            lower_block(L, arm->b);
            go(L, done, sp);
            L->bb = no;
        }
        if (n->b)
            lower_block(L, n->b);
        go(L, done, sp);
        L->bb = done;
        break;
    }
    case N_WHILE: {
        LoopRecord lr = ast_loop_record(L->ast, s);
        BlockId head = lower_new_block(L), body = lower_new_block(L), exit = lower_new_block(L);
        L->b->blocks.items[head].unroll_hint = (uint16_t)lr.unroll;
        go(L, head, sp);
        L->bb = head;
        const Node *cn = node(L, n->a);
        while (cn->kind == N_PAREN)
            cn = node(L, cn->a);
        if (cn->kind == N_BOOL_LIT && cn->op) {
            go(L, body, sp);
        } else {
            uint32_t mark = L->defers.len;
            KirOperand cond = value(L, n->a);
            flush_temps(L, mark, n->a);
            branch(L, cond, body, exit, sp);
        }
        vec_push(&c->arena, &L->loops, ((LoopFrame){ s, exit, head, L->defers.len }));
        L->bb = body;
        lower_block(L, n->b);
        go(L, head, sp);
        L->loops.len--;
        L->bb = exit;
        break;
    }
    case N_FOR:
        lower_for(L, s);
        break;
    case N_SCOPE:
        lower_scope(L, s);
        break;
    case N_PARALLEL:
        lower_parallel(L, s);
        break;
    case N_SELECT:
        lower_select(L, s);
        break;
    case N_MATCH_STMT:
        (void)lower_match(L, s, false);
        break;
    case N_RETURN:
        lower_return(L, n->a, s);
        break;
    case N_FAIL:
        lower_fail(L, s);
        break;
    case N_ASM: {
        uint32_t nops = ast_list_len(L->ast, n->b);
        const uint32_t *olist = ast_list(L->ast, n->b);
        KirAsm ka = { 0 };
        ka.tmpl = node(L, n->a)->a;
        ka.is_volatile = (n->flags & NF_MUT) != 0;
        ka.ops = arena_alloc(KIR_AR(c), (nops + 1) * sizeof *ka.ops);
        ka.nops = nops;
        for (uint32_t i = 0; i < nops; i++) {
            const Node *on = node(L, olist[i]);
            const uint32_t *orec = &L->ast->extra.items[on->c];
            KirAsmOp *ko = &ka.ops[i];
            ko->kind = on->op;
            ko->name = orec[0];
            ko->reg = orec[1];
            ko->is_freg = orec[2] == 1;
            if (ko->kind == ASM_CLOBBER) {
                ko->reg = node(L, on->a)->a;
            } else if (ko->kind == ASM_CONST) {
                ConstValue cv = L->cb->node_const[on->a];
                ko->const_val = cv.neg ? -(int64_t)cv.mag : (int64_t)cv.mag;
            } else {
                if (on->a) {
                    ko->in_val = stable(L, value(L, on->a), on->a);
                    ko->type = ko->in_val.type;
                }
                if (on->b) {
                    ko->out_place = place_of(L, on->b);
                    ko->type = ko->out_place.type;
                }
            }
        }
        uint32_t idx = L->b->asms.len;
        vec_push(KIR_AR(c), &L->b->asms, ka);
        kir_push(c, L->b, L->bb, (KirStmt){ .kind = KS_ASM, .aux = idx, .span = sp });
        break;
    }
    case N_STATIC_ASSERT:
        break;
    case N_ASSERT:
        fail_unless(L, value(L, n->a), "assert-failed", "assertion failed", sp);
        break;
    case N_DEFER:
        vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .stmt = n->a, .node = s }));
        break;
    case N_ERRDEFER:
        vec_push(KIR_AR(c), &L->defers, ((DeferEntry){ .stmt = n->b, .node = s, .err = true }));
        break;
    case N_BREAK: case N_CONTINUE: {
        LoopFrame *f = find_loop(L, L->cb->node_res[s].id);
        if (f) {
            leave_task_scopes(L, f->defers, s, true, DM_NORMAL);
            go(L, ladder(L, f->defers, DM_NORMAL, n->kind == N_BREAK ? f->brk : f->cont, s), sp);
        } else if (L->blk) {
            /* A labelled jump to a loop around the call (5.15). */
            blk_leave(L, BLK_JUMP + 2 * L->cb->node_res[s].id + (n->kind == N_CONTINUE), s);
        }
        dead_block(L);
        break;
    }
    default:
        not_implemented(c, L->ast, s, "lowering of this statement");
        break;
    }
}

/* ---- Bodies and the program -------------------------------------------------------------------- */

/* The end of a body whose block was lowered: falling off the end of a
 * `void ! E` function returns success; of any other non-void one, it is
 * `missing-return` (kir_check_body). */
static void finish_body(Lower *L, NodeId bnode)
{
    Compiler *c = L->c;
    TypeId ret = L->ret;
    bool void_ok = type_kind(c, ret) == TY_ERRUNION && type_elem(c, ret) == TY_VOID;
    run_defers(L, 0, DM_NORMAL, bnode);     /* the `move` parameters (7.4) */
    L->defers.len = 0;
    if (void_ok)
        kir_push(c, L->b, L->bb, (KirStmt){ .kind = KS_ASSIGN, .place = kir_place_local(L->b, 0),
                                            .rv = rv_ops(L, KR_ERR_OK, ret, NULL, 0),
                                            .span = L->b->closing_brace });
    kir_terminate(L->b, L->bb, (KirTerm){ .kind = KT_RETURN, .implicit = ret != TY_VOID && !void_ok,
                                          .span = L->b->closing_brace });
    finish_parts(L);
}

/* The parameters among checker locals [from, to) that own their values
 * (7.2): `move` parameters, destroyed after the locals in reverse order
 * (7.4), and parameters of types that grant mutable access, which the
 * body may move. */
static void own_params(Lower *L, const CheckedBody *cb, uint32_t from, uint32_t to, TypeId closure)
{
    Compiler *c = L->c;
    for (uint32_t i = from; i < to; i++) {
        const LocalInfo *li = &cb->locals.items[i];
        if ((!li->is_param && !closure) || li->kind == LK_MUT_PARAM || L->b->locals.items[L->lmap[i]].by_ref)
            continue;
        bool mv = false;
        if (closure)
            mv = type_fn_param_mode(c, closure, i - from) == PM_MOVE;
        else if (li->param_index < decl_get(c, cb->fn)->count)
            mv = decl_param(c, cb->fn, li->param_index)->mode == PM_MOVE;
        LocalId l = L->lmap[i];
        /* Every `move` parameter is the callee's own place (7.5), also
         * one of a type that needs no ownership tracking (a `fn`). */
        L->b->locals.items[l].move_param = mv;
        if (!tracked(L, li->type))
            continue;
        if (!mv && !(type_class(c, li->type) == TC_SECOND_CLASS && !needs_drop(L, li->type)))
            continue;
        L->b->locals.items[l].user = true;
        make_owner(L, l, true);
        if (L->b->locals.items[l].flag)
            assign(L, kir_place_local(L->b, L->b->locals.items[l].flag), rv_use(L, bool_const(L, true)),
                   L->b->locals.items[l].span);
    }
}

static KirBody *lower_body_ex(Compiler *c, KirProgram *kp, const CheckResult *r, const CheckedBody *cb, bool kwrap);

static KirBody *lower_body(Compiler *c, KirProgram *kp, const CheckResult *r, const CheckedBody *cb)
{
    return lower_body_ex(c, kp, r, cb, false);
}

static KirBody *lower_body_ex(Compiler *c, KirProgram *kp, const CheckResult *r, const CheckedBody *cb, bool kwrap)
{
    Decl *d = decl_get(c, cb->fn);
    const Ast *ast = file_ast(c, d->file);
    NodeId bnode = d->kind == DK_ONCE_LET ? ast_node(ast, d->node)->c : ast_node(ast, d->node)->b;
    /* The overlap rule of 7.3 (memcheck.c): a generic definition reports,
     * its instances only take the copy decisions. */
    if (!kwrap)
        memcheck_body(c, cb, cb->targs == 0);
    Lower L = { 0 };
    L.c = c;
    L.kp = kp;
    L.cb = cb;
    L.field_default = r->field_default;
    L.r = r;
    L.ast = ast;
    bool is_k = (d->kind == DK_FN && (ast_node(ast, d->node)->flags & NF_KERNEL) != 0);
    bool is_kp = (d->kind == DK_FN && (ast_node(ast, d->node)->flags & NF_KERNEL_POLY) != 0);
    L.in_kernel = is_k && (!is_kp || kwrap);
    L.ret = cb->ret;
    InstId inst = kwrap ? kir_kernel_wrap_instance(c, kp, cb->fn, cb->args, cb->ntargs)
                        : kir_instance(c, kp, cb->fn, cb->args, cb->ntargs);
    L.b = kir_body_new(c, inst, cb->fn, cb->ret);
    L.lmap = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L.lmap);
    L.caught = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L.caught);
    L.payload = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L.payload);
    Span close = ast_span(ast, bnode);
    uint32_t line, col;
    source_line_col(c, close.file, close.end - 1, &line, &col);
    L.b->closing_brace = (Span){ close.file, close.end - 1, close.end, line, col };
    L.bb = kir_block(c, L.b);
    for (uint32_t i = 0; i < cb->locals.len; i++) {
        const LocalInfo *li = &cb->locals.items[i];
        if (!li->is_param)
            continue;
        bool mut = li->kind == LK_MUT_PARAM;
        bool by_ref = !mut && lower_param_by_ref(c, cb->fn, li->param_index);
        TypeId t = mut || by_ref ? type_borrow(c, li->type, mut) : li->type;
        LocalId l = kir_local(c, L.b, t, li->name, ast_span(ast, li->node), li->is_out_param);
        L.b->locals.items[l].is_param = true;
        L.b->locals.items[l].is_out_param = li->is_out_param;
        L.b->locals.items[l].by_pointer = mut || by_ref;
        L.b->locals.items[l].by_ref = by_ref;
        L.lmap[i] = l;
        L.b->nparams++;
        if (li->is_out_param && tracked(&L, li->type)) {
            LocalId fl = kir_local(c, L.b, TY_BOOL, 0, ast_span(ast, li->node), false);
            L.b->locals.items[fl].is_flag = true;
            L.b->locals.items[l].flag = fl;
            assign(&L, kir_place_local(L.b, fl), rv_use(&L, bool_const(&L, false)), ast_span(ast, li->node));
            vec_push(KIR_AR(c), &L.defers, ((DeferEntry){ .err = true, .out_param_drop = true, .drop = l }));
        }
    }
    if (d->kind == DK_ONCE_LET) {
        /* The initializer of a `once let` (4.6): its value is the result. */
        KirOperand v = value(&L, bnode);
        assign(&L, kir_place_local(L.b, 0), rv_use(&L, v), ast_span(ast, bnode));
        kir_terminate(L.b, L.bb, (KirTerm){ .kind = KT_RETURN, .span = L.b->closing_brace });
        return L.b;
    }
    own_params(&L, cb, 0, cb->locals.len, 0);
    lower_param_refinements(&L, cb, 0, cb->locals.len, false);
    lower_block(&L, bnode);
    finish_body(&L, bnode);
    return L.b;
}

/* Every value of a body lives in a local, so checking their types finds
 * every type larger than the maximum object size (TYPE_MAX_SIZE, 5.9:
 * `type-too-large`). A type that is written is reported there
 * (program.c, written_size), so this reports only one that is inferred,
 * such as an instance written nowhere, and only when nothing was
 * reported before: never again at the uses of a reported type or in
 * generated code (5.9). Each body reports its first. */
static void check_sizes(Compiler *c, const KirBody *b)
{
    if (c->prog->too_large_any)
        return;
    for (uint32_t i = 0; i < b->locals.len; i++) {
        const KirLocal *l = &b->locals.items[i];
        if (!type_too_large(c, l->type) || !l->span.line || c->files.items[l->span.file]->generated)
            continue;
        c->prog->too_large_any = true;
        diag_report(c, SEV_ERROR, "type-too-large", l->span.file, l->span.start,
                    span_head_end(c, l->span.file, l->span.start, l->span.end), l->span.line, l->span.col,
                    "a value of type `%s` is larger than the maximum object size, 2^47 bytes",
                    type_name(c, l->type));
        return;
    }
}

typedef struct CapW {
    KPlaces *P;
    bool *written;
    uint32_t ncap;
} CapW;

/* A capture is written (5.11) by an effect that writes (assigns, moves,
 * drops, borrows mutably or lends) a place of the captured variable's
 * own storage: no dereference after the capture's own (its BDEREF, at
 * depth 2 under the environment's tuple), so a field, an element of an
 * array or of a List it owns (DATA), an optional's payload, also through
 * `!`, whose name is resolved by the canonical place. A write through a
 * reference, slice, view or `shared` the variable holds writes its target,
 * not the variable. A mutable view is used mutably by any such effect. */
static void capture_written(void *ctx, const KEffect *e)
{
    CapW *x = ctx;
    if (!ke_writes(e->eff) || !e->node)
        return;
    const KPNode *n = &x->P->pl.items[e->node];
    if (!kp_is_env(x->P, n->root) || !n->top)
        return;
    const KPNode *t = &x->P->pl.items[n->top];
    if (t->kind != PK_TUPLE || t->a >= x->ncap || x->written[t->a])
        return;
    bool own = n->depth < 2 || !n->lbo || x->P->pl.items[n->lbo].depth <= 2;
    if (!own) {
        TypeId ct = x->P->pl.items[kp_anc_at(x->P, e->node, 2)].type;
        own = ct && type_grants_mut(x->P->c, ct);
    }
    if (own)
        x->written[t->a] = true;
}

/* Which captures closure body b writes (capture_written). */
static void closure_writes(Compiler *c, KirBody *b, bool *written, uint32_t ncap)
{
    Arena scratch = { 0 };
    KPlaces P;
    kp_init(&P, c, b, &scratch);
    memset(written, 0, ncap + 1);
    CapW x = { &P, written, ncap };
    for (uint32_t bb = 0; bb < b->blocks.len; bb++)
        for (uint32_t j = 0; j < b->blocks.items[bb].stmts.len; j++)
            kir_stmt_effects(c, b, &P, &b->blocks.items[bb].stmts.items[j], capture_written, &x);
    kp_release(&P);
    arena_release(&scratch);
}

/* The loans of the spawns in literal ci into the scopes of this body
 * (SPF_LIT; 11.2, Spawning from a function literal): the references of
 * the environment to the captures they lend (refs, which the closure
 * already holds, read-only unless it writes them) are stored into the
 * scope's handle, so this body holds them from where it forms the
 * literal until the scope exits. A scope of a body further out is that
 * body's, which forms the literal enclosing this one. */
static void lend_literal_spawns(Lower *L, const ClosureInfo *ci, const KirOperand *refs, NodeId e)
{
    Compiler *c = L->c;
    if (!L->lit_lends || !ci->spawns.len || ci->managed)
        return;
    for (uint32_t s = 0; s < ci->spawns.len; s++) {
        NodeId sp = ci->spawns.items[s];
        uint32_t target = L->cb->node_res[sp].id;
        if (L->captured && L->captured[target])
            continue;
        KirOperand *ops = arena_alloc(KIR_AR(c), (ci->captures.len + 3) * sizeof *ops);
        uint32_t n = 0;
        ops[n++] = usize_const(L, 0);
        for (uint32_t i = 0; i + 1 < L->lit_lends->len; i += 2) {
            if (L->lit_lends->items[i] != sp)
                continue;
            uint32_t l = L->lit_lends->items[i + 1];
            for (uint32_t j = 0; j < ci->captures.len; j++) {
                if (ci->captures.items[j] != l)
                    continue;
                bool seen = false;
                for (uint32_t q = 1; q < n && !seen; q++)
                    seen = ops[q].place.base == refs[j].place.base;
                if (!seen)
                    ops[n++] = refs[j];
                break;
            }
        }
        if (n == 1)
            continue;
        KirPlace hp = local_place(L, target);
        if (hp.base_kind != KB_LOCAL || hp.nproj)
            continue;
        ops[n++] = usize_const(L, 0);
        ops[n++] = usize_const(L, 0);
        KirRvalue rv = rv_ops(L, KR_CALL, TY_VOID, ops, n);
        rv.flags |= KRF_SPAWN;
        rv.op = SPF_FRAME | SPF_LEND;
        rv.aux = hp.base + 1;
        assign(L, kir_place_local(L->b, temp(L, TY_VOID, e)), rv, span(L, e));
    }
}

/* A `fn` function literal (5.11): a body of its own, whose environment
 * holds `&mut` references to the places it captured, and the function
 * value pairing that body with a reference to the environment. The
 * closure borrows: the environment lives in the enclosing body. */
static KirOperand lower_closure(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const CheckedBody *cb = L->cb;
    const ClosureInfo *ci = &cb->closures.items[cb->node_res[e].id];
    TypeId ft = ntype(L, e);
    Span sp = span(L, e);

    /* The environment, in the enclosing body. */
    uint32_t ncap = ci->captures.len;
    TypeId *elems = arena_alloc(&c->arena, (ncap + 1) * sizeof *elems);
    KirOperand *refs = arena_alloc(KIR_AR(c), (ncap + 1) * sizeof *refs);
    KirPlace *places = arena_alloc(&c->arena, (ncap + 1) * sizeof *places);
    uint32_t *ref_at = arena_alloc(&c->arena, (ncap + 1) * sizeof *ref_at);
    BlockId ref_bb = L->bb;
    /* A `shared fn` literal (3.7) copies or moves its captures into an
     * object of its own, which the value holds; a `fn` literal holds
     * references to them. */
    bool managed_env = ci->managed;
    for (uint32_t i = 0; i < ncap; i++) {
        uint32_t l = ci->captures.items[i];
        if ((cb->locals.items[l].kind == LK_PAYLOAD || L->payload[l].type) && !(L->captured && L->captured[l]))
            places[i] = L->payload[l];
        else
            places[i] = local_place(L, l);
        if (managed_env) {
            elems[i] = places[i].type;
            refs[i] = own_implicit(L, ci->capture_at.items[i], kir_copy(places[i]));
            if (ci->once) {
                elems[i] = type_optional(c, elems[i]);
                refs[i] = own(L, e, to_temp(L, rv_ops(L, KR_OPT_SOME, elems[i], &refs[i], 1), e));
            }
            continue;
        }
        elems[i] = type_borrow(c, places[i].type, true);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT | KRF_CAPTURE, .type = elems[i], .place = places[i] };
        refs[i] = to_temp(L, rv, e);
        ref_at[i] = L->b->blocks.items[L->bb].stmts.len - 1;
    }
    TypeId envt = ncap ? type_tuple(c, elems, ncap) : TY_U8;
    /* A `shared fn` literal that captures nothing has no environment:
     * its value is static, as a named function's is (5.11). */
    bool static_lit = managed_env && !ncap;
    LocalId env = static_lit ? 0 : managed_env ? owning_temp(L, envt, e) : temp(L, envt, e);
    if (static_lit) {
    } else if (ncap) {
        KirRvalue agg = rv_ops(L, KR_AGGREGATE, envt, refs, ncap);
        assign(L, kir_place_local(L->b, env), agg, sp);
    } else {
        assign(L, kir_place_local(L->b, env), rv_use(L, kir_const(c, L->b, TY_U8, (ConstValue){ .kind = CV_INT })),
               sp);
    }
    TypeId envref = type_borrow(c, envt, false);
    KirOperand envop = { 0 };
    if (static_lit) {
    } else if (managed_env) {
        KirOperand ev = tracked(L, envt) ? kir_move(kir_place_local(L->b, env)) : kir_copy(kir_place_local(L->b, env));
        KirRvalue nr = rv_ops(L, KR_MANAGED, type_shared(c, envt), &ev, 1);
        nr.op = KM_NEW;
        nr.aux = drop_glue(L, envt, 0);
        envop = own(L, e, to_temp(L, nr, e));
    } else {
        KirRvalue er = { .kind = KR_REF, .flags = KRF_ENV, .type = envref,
                         .place = kir_place_local(L->b, env) };
        envop = to_temp(L, er, e);
    }

    /* The body. */
    const Node *n = node(L, e);
    TypeId ret = type_fn_ret(c, ft);
    /* Named by its number in its declaration, under the instance of that
     * declaration (DESIGN.md 7.11): a specialization calls it by name. */
    InstId root = L->b->inst;
    for (int i = 0; i < 1000 && L->kp->instances.items[root].kind == KI_CLOSURE; i++)
        root = L->kp->instances.items[root].aux;
    uint32_t num = fn_lit_number(c, cb->fn, e);
    if (num == UINT32_MAX) {
        uint32_t made = 0;
        u32map_get(&L->kp->closures_made, root, &made);
        u32map_put(&c->arena, &L->kp->closures_made, root, made + 1);
        num = LIT_UNNUMBERED + made;
    }
    InstId inst = kir_closure_ref(c, L->kp, cb->fn, e, root, num, ft);
    Lower L2 = { 0 };
    L2.c = c;
    L2.kp = L->kp;
    L2.cb = cb;
    L2.field_default = L->field_default;
    L2.r = L->r;
    L2.ast = L->ast;
    L2.in_kernel = L->in_kernel;
    L2.ret = ret;
    L2.b = kir_body_new(c, inst, cb->fn, ret);
    L2.b->closure = true;
    L2.b->managed_lit = managed_env;
    L2.b->lit_span = sp;
    /* The per-local tables are the enclosing body's: the literal's own
     * locals are disjoint from the others, and the captures' entries are
     * restored below, so lowering stays linear in the number of literals. */
    if (!L->captured) {
        L->captured = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L->captured);
        L->capture = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L->capture);
    }
    L2.lmap = L->lmap;
    L2.caught = L->caught;
    L2.payload = L->payload;
    L2.captured = L->captured;
    L2.capture = L->capture;
    if (!managed_env && ci->spawns.len && !L->lit_lends) {
        L->lit_lends = arena_alloc(&c->arena, sizeof *L->lit_lends);
        memset(L->lit_lends, 0, sizeof *L->lit_lends);
    }
    L2.lit_lends = L->lit_lends;
    bool *was_captured = arena_alloc(&c->arena, (ncap + 1) * sizeof *was_captured);
    KirPlace *was_capture = arena_alloc(&c->arena, (ncap + 1) * sizeof *was_capture);
    Span close = span(L, n->c);
    uint32_t line, col;
    source_line_col(c, close.file, close.end - 1, &line, &col);
    L2.b->closing_brace = (Span){ close.file, close.end - 1, close.end, line, col };
    L2.bb = kir_block(c, L2.b);
    LocalId envl = kir_local(c, L2.b, envref, 0, sp, false);
    L2.b->locals.items[envl].is_param = true;
    L2.b->nparams = 1;
    for (uint32_t i = 0; i < ci->nparams; i++) {
        uint32_t l = ci->first_local + i;
        const LocalInfo *li = &cb->locals.items[l];
        bool mut = li->kind == LK_MUT_PARAM;
        bool by_ref = !mut && lower_fn_type_by_ref(c, ft, i);
        TypeId t = mut || by_ref ? type_borrow(c, li->type, mut) : li->type;
        LocalId kl = kir_local(c, L2.b, t, li->name, ast_span(L->ast, li->node), false);
        L2.b->locals.items[kl].is_param = true;
        L2.b->locals.items[kl].by_pointer = mut || by_ref;
        L2.b->locals.items[kl].by_ref = by_ref;
        L2.lmap[l] = kl;
        L2.b->nparams++;
    }
    own_params(&L2, cb, ci->first_local, ci->first_local + ci->nparams, ft);
    lower_param_refinements(&L2, cb, ci->first_local, ci->first_local + ci->nparams, true);
    KirPlace envp = kir_place_project(c, L2.b, kir_place_local(L2.b, envl), (KirProj){ .kind = KP_DEREF }, envt);
    for (uint32_t i = 0; i < ncap; i++) {
        uint32_t l = ci->captures.items[i];
        KirPlace f = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = i }, elems[i]);
        was_captured[i] = L2.captured[l];
        was_capture[i] = L2.capture[l];
        /* Each once capture starts present. Transfer it to an invocation local
         * and clear its slot so environment destruction cannot drop it again. */
        if (ci->once) {
            TypeId t = places[i].type;
            LocalId slot = owning_temp(&L2, t, e);
            KirPlace dst = kir_place_local(L2.b, slot);
            KirPlace src = kir_place_project(c, L2.b, f, (KirProj){ .kind = KP_OPT_VALUE }, t);
            assign(&L2, dst, rv_use(&L2, kir_copy(src)), sp);
            assign(&L2, f, rv_ops(&L2, KR_OPT_NULL, elems[i], NULL, 0), sp);
            L2.captured[l] = true;
            L2.capture[l] = dst;
            continue;
        }
        L2.captured[l] = true;
        L2.capture[l] = managed_env ? f
                                    : kir_place_project(c, L2.b, f, (KirProj){ .kind = KP_DEREF }, places[i].type);
    }
    uint32_t lit_errs = c->error_count;
    if (n->flags & NF_ARROW)
        lower_return(&L2, n->c, n->c);
    else
        lower_block(&L2, n->c);
    finish_body(&L2, n->c);
    for (uint32_t i = ncap; i-- > 0;) {
        uint32_t l = ci->captures.items[i];
        L2.captured[l] = was_captured[i];
        L2.capture[l] = was_capture[i];
    }
    /* The closure borrows the captures it never modifies read-only
     * (5.11): their references lose KRF_MUT, for the borrow checker. */
    bool *written = arena_alloc(&c->arena, ncap + 1);
    memset(written, 0, ncap + 1);
    if (!managed_env)
        closure_writes(c, L2.b, written, ncap);
    for (uint32_t i = 0; i < ncap && !managed_env; i++)
        if (!written[i])
            L->b->blocks.items[ref_bb].stmts.items[ref_at[i]].rv.flags &= (uint16_t)~KRF_MUT;
    /* The captures it uses mutably, those it modifies and the mutable
     * views (5.11): no source of its result or of its stores (7.5). */
    if (!managed_env) {
        bool *mc = arena_alloc(&c->arena, ncap + 1);
        for (uint32_t i = 0; i < ncap; i++)
            mc[i] = written[i] || type_is_mut_view(c, places[i].type);
        L2.b->mut_cap = mc;
        L2.b->ncap = ncap;
        if (n->flags & NF_DECORATED) {
            uint32_t *dc = arena_alloc(&c->arena, (ncap + 1) * sizeof *dc);
            for (uint32_t i = 0; i < ncap; i++) {
                const LocalInfo *li = &cb->locals.items[ci->captures.items[i]];
                dc[i] = li->is_param ? li->param_index + 1 : 0;
            }
            L2.b->deco_cap = dc;
        }
    }
    kir_check_body(c, L2.b);
    check_sizes(c, L2.b);
    vec_push(&c->arena, &L->kp->bodies, L2.b);
    if (c->error_count != lit_errs)
        L->b->lit_failed = true;

    KirOperand ops[2] = { { .kind = KO_FN, .type = ft, .inst = inst, .decl = cb->fn }, envop };
    if (managed_env)
        return to_temp(L, rv_ops(L, KR_FN_VALUE, ci->once ? type_once_fn(c, ft) : type_shared(c, ft), ops, static_lit ? 1 : 2), e);
    KirOperand fv = to_temp(L, rv_ops(L, KR_FN_VALUE, ft, ops, 2), e);
    for (uint32_t i = 0; i < ncap; i++)
        if (written[i])
            L->b->locals.items[fv.place.base].mut_closure = true;
    lend_literal_spawns(L, ci, refs, e);
    return fv;
}

/* Structured disjoint-chunk `parallel` statement (11.6).
 * Lifts the body into a KI_CLOSURE of type `fn(usize) void` whose environment
 * holds read-only references to captured outer locals plus each base output
 * slice and chunk stride, then dispatches via `bhop_par_for`. */
static void lower_parallel(Lower *L, NodeId s)
{
    Compiler *c = L->c;
    const CheckedBody *cb = L->cb;
    const Node *n = node(L, s);
    Span sp = span(L, s);
    const ClosureInfo *ci = &cb->closures.items[cb->node_res[s].id];
    uint32_t nb = ast_list_len(L->ast, n->a);
    const uint32_t *binds = ast_list(L->ast, n->a);
    uint32_t ncap = ci->captures.len;

    TypeId p_usize = TY_I64;
    uint8_t m_move = PM_MOVE;
    TypeId ft = type_fn(c, TY_VOID, &p_usize, &m_move, 1);

    KirOperand *base_ops = arena_alloc(KIR_AR(c), (nb + 1) * sizeof *base_ops);
    KirOperand *stride_ops = arena_alloc(KIR_AR(c), (nb + 1) * sizeof *stride_ops);
    TypeId *slice_ts = arena_alloc(&c->arena, (nb + 1) * sizeof *slice_ts);

    LocalId num_chunks_loc = temp(L, TY_I64, s);
    for (uint32_t i = 0; i < nb; i++) {
        NodeId b = binds[i];
        const Node *bn = node(L, b);
        NodeId src = bn->b;
        while (src && node(L, src)->kind == N_PAREN)
            src = node(L, src)->a;
        const Node *cn = node(L, src);
        NodeId target = node(L, cn->a)->a;
        NodeId size_expr = ast_list(L->ast, cn->b)[0];
        TypeId st = ntype(L, b);
        slice_ts[i] = st;

        TypeId tt = type_underlying(c, ntype(L, target));
        if (type_kind(c, tt) == TY_SLICE) {
            KirOperand bo = stable(L, value(L, target), target);
            if (bo.type != st)
                bo = whole_slice(L, place_of_operand(L, bo, target), st, target);
            base_ops[i] = bo;
        } else {
            KirPlace tp = place_of(L, target);
            base_ops[i] = whole_slice(L, tp, st, target);
        }
        stride_ops[i] = stable(L, value(L, size_expr), size_expr);

        /* stride == 0 traps with invalid-argument. */
        KirOperand z = usize_const(L, 0);
        KirOperand nz_ops[2] = { stride_ops[i], z };
        KirRvalue nz_rv = rv_ops(L, KR_BINARY, TY_BOOL, nz_ops, 2);
        nz_rv.op = BOP_GT;
        fail_unless(L, to_temp(L, nz_rv, size_expr), "invalid-argument",
                    "parallel chunk size must be positive", span(L, size_expr));

        /* chunks_i = len == 0 ? 0 : (len - 1) / stride + 1 */
        KirOperand len_op = len_of(L, place_of_operand(L, base_ops[i], target), target);
        LocalId ci_loc = temp(L, TY_I64, b);
        KirOperand eq_ops[2] = { len_op, z };
        KirRvalue eq_rv = rv_ops(L, KR_BINARY, TY_BOOL, eq_ops, 2);
        eq_rv.op = BOP_EQ;
        KirOperand is_zero = to_temp(L, eq_rv, b);
        BlockId bb_zero = kir_block(c, L->b);
        BlockId bb_pos = kir_block(c, L->b);
        BlockId bb_join = kir_block(c, L->b);
        branch(L, is_zero, bb_zero, bb_pos, sp);

        L->bb = bb_zero;
        assign(L, kir_place_local(L->b, ci_loc), rv_use(L, z), sp);
        go(L, bb_join, sp);

        L->bb = bb_pos;
        KirOperand one = usize_const(L, 1);
        KirOperand sub_ops[2] = { len_op, one };
        KirRvalue sub_rv = rv_ops(L, KR_BINARY, TY_I64, sub_ops, 2);
        sub_rv.op = BOP_SUB;
        KirOperand lm1 = to_temp(L, sub_rv, b);
        KirOperand div_ops[2] = { lm1, stride_ops[i] };
        KirRvalue div_rv = rv_ops(L, KR_BINARY, TY_I64, div_ops, 2);
        div_rv.op = BOP_DIV;
        KirOperand q = to_temp(L, div_rv, b);
        KirOperand add_ops[2] = { q, one };
        KirRvalue add_rv = rv_ops(L, KR_BINARY, TY_I64, add_ops, 2);
        add_rv.op = BOP_ADD;
        assign(L, kir_place_local(L->b, ci_loc), add_rv, sp);
        go(L, bb_join, sp);

        L->bb = bb_join;
        if (i == 0) {
            assign(L, kir_place_local(L->b, num_chunks_loc), rv_use(L, kir_copy(kir_place_local(L->b, ci_loc))), sp);
        } else {
            KirOperand cmp_ops[2] = { kir_copy(kir_place_local(L->b, ci_loc)), kir_copy(kir_place_local(L->b, num_chunks_loc)) };
            KirRvalue cmp_rv = rv_ops(L, KR_BINARY, TY_BOOL, cmp_ops, 2);
            cmp_rv.op = BOP_EQ;
            fail_unless(L, to_temp(L, cmp_rv, b), "invalid-argument",
                        "parallel chunk bindings must have the same number of chunks", span(L, b));
        }
    }

    /* Build environment tuple: [captures (&T)..., (base_slice, stride)...] */
    uint32_t nelems = ncap + 2 * nb;
    TypeId *elems = arena_alloc(&c->arena, (nelems + 1) * sizeof *elems);
    KirOperand *refs = arena_alloc(KIR_AR(c), (nelems + 1) * sizeof *refs);
    KirPlace *places = arena_alloc(&c->arena, (ncap + 1) * sizeof *places);
    for (uint32_t i = 0; i < ncap; i++) {
        uint32_t l = ci->captures.items[i];
        if ((cb->locals.items[l].kind == LK_PAYLOAD || L->payload[l].type) && !(L->captured && L->captured[l]))
            places[i] = L->payload[l];
        else
            places[i] = local_place(L, l);
        elems[i] = type_borrow(c, places[i].type, false);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_CAPTURE, .type = elems[i], .place = places[i] };
        refs[i] = to_temp(L, rv, s);
    }
    for (uint32_t i = 0; i < nb; i++) {
        elems[ncap + 2 * i] = slice_ts[i];
        refs[ncap + 2 * i] = base_ops[i];
        elems[ncap + 2 * i + 1] = TY_I64;
        refs[ncap + 2 * i + 1] = stride_ops[i];
    }
    TypeId envt = type_tuple(c, elems, nelems);
    LocalId env = temp(L, envt, s);
    assign(L, kir_place_local(L->b, env), rv_ops(L, KR_AGGREGATE, envt, refs, nelems), sp);
    TypeId envref = type_borrow(c, envt, false);
    KirRvalue er = { .kind = KR_REF, .flags = KRF_ENV, .type = envref, .place = kir_place_local(L->b, env) };
    KirOperand envop = to_temp(L, er, s);

    /* Lift body into a KI_CLOSURE `fn(usize) void`. */
    InstId root = L->b->inst;
    for (int i = 0; i < 1000 && L->kp->instances.items[root].kind == KI_CLOSURE; i++)
        root = L->kp->instances.items[root].aux;
    uint32_t made = 0;
    u32map_get(&L->kp->closures_made, root, &made);
    u32map_put(&c->arena, &L->kp->closures_made, root, made + 1);
    InstId inst = kir_closure_ref(c, L->kp, cb->fn, s, root, LIT_UNNUMBERED + made, ft);

    Lower L2 = { 0 };
    L2.c = c;
    L2.kp = L->kp;
    L2.cb = cb;
    L2.field_default = L->field_default;
    L2.r = L->r;
    L2.ast = L->ast;
    L2.ret = TY_VOID;
    L2.b = kir_body_new(c, inst, cb->fn, TY_VOID);
    L2.b->closure = true;
    L2.b->lit_span = sp;
    if (!L->captured) {
        L->captured = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L->captured);
        L->capture = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L->capture);
    }
    L2.lmap = L->lmap;
    L2.caught = L->caught;
    L2.payload = L->payload;
    L2.captured = L->captured;
    L2.capture = L->capture;
    bool *was_captured = arena_alloc(&c->arena, (ncap + 1) * sizeof *was_captured);
    KirPlace *was_capture = arena_alloc(&c->arena, (ncap + 1) * sizeof *was_capture);

    Span close = span(L, n->b);
    uint32_t line, col;
    source_line_col(c, close.file, close.end - 1, &line, &col);
    L2.b->closing_brace = (Span){ close.file, close.end - 1, close.end, line, col };

    L2.bb = kir_block(c, L2.b);
    LocalId envl = kir_local(c, L2.b, envref, 0, sp, false);
    L2.b->locals.items[envl].is_param = true;
    L2.b->nparams = 1;

    /* Param 1: chunk index `k: usize`. */
    const LocalInfo *idx_li = &cb->locals.items[ci->first_local];
    LocalId kl = kir_local(c, L2.b, TY_I64, idx_li->name, sp, false);
    L2.b->locals.items[kl].is_param = true;
    L2.lmap[ci->first_local] = kl;
    L2.b->nparams++;

    KirPlace envp = kir_place_project(c, L2.b, kir_place_local(L2.b, envl), (KirProj){ .kind = KP_DEREF }, envt);
    for (uint32_t i = 0; i < ncap; i++) {
        uint32_t l = ci->captures.items[i];
        KirPlace f = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = i }, elems[i]);
        was_captured[i] = L2.captured[l];
        was_capture[i] = L2.capture[l];
        L2.captured[l] = true;
        L2.capture[l] = kir_place_project(c, L2.b, f, (KirProj){ .kind = KP_DEREF }, places[i].type);
    }

    /* Slice each chunk binding `dst_i = base_i[lo..hi]`. */
    for (uint32_t i = 0; i < nb; i++) {
        NodeId b = binds[i];
        uint32_t bl_chk = cb->node_res[b].id;
        const LocalInfo *bli = &cb->locals.items[bl_chk];
        LocalId bl = kir_local(c, L2.b, slice_ts[i], bli->name, span(L, b), false);
        L2.lmap[bl_chk] = bl;

        KirPlace base_p = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = ncap + 2 * i }, slice_ts[i]);
        KirPlace stride_p = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = ncap + 2 * i + 1 }, TY_I64);
        KirOperand stride_v = kir_copy(stride_p);
        KirOperand k_v = kir_copy(kir_place_local(L2.b, kl));
        KirOperand mul_ops[2] = { k_v, stride_v };
        KirRvalue mul_rv = rv_ops(&L2, KR_BINARY, TY_I64, mul_ops, 2);
        mul_rv.op = BOP_MUL;
        KirOperand lo = to_temp(&L2, mul_rv, b);
        KirOperand len_v = len_of(&L2, base_p, b);
        KirOperand sub_ops[2] = { len_v, lo };
        KirRvalue sub_rv = rv_ops(&L2, KR_BINARY, TY_I64, sub_ops, 2);
        sub_rv.op = BOP_SUB;
        KirOperand rem = to_temp(&L2, sub_rv, b);

        KirOperand lt_ops[2] = { rem, stride_v };
        KirRvalue lt_rv = rv_ops(&L2, KR_BINARY, TY_BOOL, lt_ops, 2);
        lt_rv.op = BOP_LT;
        KirOperand is_tail = to_temp(&L2, lt_rv, b);

        LocalId hi_loc = temp(&L2, TY_I64, b);
        BlockId bb_tail = kir_block(c, L2.b);
        BlockId bb_full = kir_block(c, L2.b);
        BlockId bb_done = kir_block(c, L2.b);
        branch(&L2, is_tail, bb_tail, bb_full, sp);

        L2.bb = bb_tail;
        assign(&L2, kir_place_local(L2.b, hi_loc), rv_use(&L2, len_v), sp);
        go(&L2, bb_done, sp);

        L2.bb = bb_full;
        KirOperand add_ops[2] = { lo, stride_v };
        KirRvalue add_rv = rv_ops(&L2, KR_BINARY, TY_I64, add_ops, 2);
        add_rv.op = BOP_ADD;
        assign(&L2, kir_place_local(L2.b, hi_loc), add_rv, sp);
        go(&L2, bb_done, sp);

        L2.bb = bb_done;
        KirOperand sl_ops[2] = { lo, kir_copy(kir_place_local(L2.b, hi_loc)) };
        KirRvalue sl_rv = rv_ops(&L2, KR_SLICE, slice_ts[i], sl_ops, 2);
        sl_rv.place = base_p;
        assign(&L2, kir_place_local(L2.b, bl), sl_rv, span(L, b));
    }

    uint32_t lit_errs = c->error_count;
    lower_block(&L2, n->b);
    finish_body(&L2, n->b);
    for (uint32_t i = ncap; i-- > 0;) {
        uint32_t l = ci->captures.items[i];
        L2.captured[l] = was_captured[i];
        L2.capture[l] = was_capture[i];
    }
    kir_check_body(c, L2.b);
    check_sizes(c, L2.b);
    vec_push(&c->arena, &L->kp->bodies, L2.b);
    if (c->error_count != lit_errs)
        L->b->lit_failed = true;

    KirOperand fops[2] = { { .kind = KO_FN, .type = ft, .inst = inst, .decl = cb->fn }, envop };
    KirOperand fn_val = to_temp(L, rv_ops(L, KR_FN_VALUE, ft, fops, 2), s);
    KirOperand par_ops[2] = { kir_copy(kir_place_local(L->b, num_chunks_loc)), fn_val };
    runtime_call(L, "bhop_par_for", par_ops, 2, s);
}


/* ---- Blocks (5.15) ---------------------------------------------------------------------- */

/* The exit block of a block body for `code`: stores it and returns
 * false. */
static BlockId blk_exit_block(Lower *L, uint32_t code, NodeId at)
{
    for (uint32_t i = 0; i + 1 < L->blk_exits.len; i += 2)
        if (L->blk_exits.items[i] == code)
            return L->blk_exits.items[i + 1];
    BlockId b = lower_new_block(L), bb = L->bb;
    L->bb = b;
    assign(L, L->blk_code, rv_use(L, kir_const(L->c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = code })),
           span(L, at));
    assign(L, kir_place_local(L->b, 0), rv_use(L, bool_const(L, false)), span(L, at));
    terminate(L, (KirTerm){ .kind = KT_RETURN, .span = span(L, at) });
    L->bb = bb;
    vec_push(KIR_AR(L->c), &L->blk_exits, code);
    vec_push(KIR_AR(L->c), &L->blk_exits, b);
    return b;
}

/* Leaves a block body by a labelled jump to a loop outside it: the call
 * stops with `code`, which the caller dispatches. */
static void blk_leave(Lower *L, uint32_t code, NodeId at)
{
    bool seen = false;
    for (uint32_t i = 0; i < L->blk_escapes.len && !seen; i++)
        seen = L->blk_escapes.items[i] == code;
    if (!seen)
        vec_push(KIR_AR(L->c), &L->blk_escapes, code);
    leave_task_scopes(L, 0, at, true, DM_NORMAL);
    go(L, ladder(L, 0, DM_NORMAL, blk_exit_block(L, code, at), at), span(L, at));
}

/* After a call given a block whose environment is local env (5.15): a
 * jump the block asked for is made from here. `return` returns (the
 * result is in the enclosing function's _0 already, or is passed on by a
 * block), a labelled jump goes to its loop, or leaves this block too. */
void blk_dispatch(Lower *L, LocalId env, const uint32_t *esc, uint32_t nesc, NodeId at)
{
    Compiler *c = L->c;
    if (!env) return;
    Span s = span(L, at);
    KirPlace cp = kir_place_project(c, L->b, kir_place_local(L->b, env), (KirProj){ .kind = KP_TUPLE, .a = 0 },
                                    TY_U32);
    KirOperand code = stable(L, kir_copy(cp), at);
    BlockId on = lower_new_block(L), jump = lower_new_block(L);
    KirOperand two = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = BLK_RETURN });
    branch(L, compare(L, BOP_GE, TY_U32, code, two, at, 0), jump, on, s);
    L->bb = jump;
    for (uint32_t i = 0; i < nesc; i++) {
        BlockId yes = lower_new_block(L), no = lower_new_block(L);
        KirOperand k = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = esc[i] });
        branch(L, compare(L, BOP_EQ, TY_U32, code, k, at, 0), yes, no, s);
        L->bb = yes;
        NodeId loop = (esc[i] - BLK_JUMP) / 2;
        bool cont = (esc[i] - BLK_JUMP) & 1;
        LoopFrame *f = find_loop(L, loop);
        if (f) {
            leave_task_scopes(L, f->defers, at, true, DM_NORMAL);
            go(L, ladder(L, f->defers, DM_NORMAL, cont ? f->cont : f->brk, at), s);
        } else if (L->blk) {
            blk_leave(L, esc[i], at);
        } else {
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
        }
        L->bb = no;
    }
    /* BLK_RETURN. */
    bool eu = type_kind(c, L->ret) == TY_ERRUNION;
    do_return(L, eu ? DM_DYNAMIC : DM_NORMAL, at);
    L->bb = on;
}

/* The value of a block (5.15) of block type bt: the closure lowered from
 * body, whose checker record is closures[ci_index] (owner its BLOCK_ARG
 * or FOR node), with a new environment: the exit code, a reference to
 * the enclosing function's result, then references to the captures.
 * *env_out: the environment local, or zero if dispatch is unnecessary.
 * *escapes gets the labelled
 * jumps that leave it. */
KirOperand lower_block_value(Lower *L, uint32_t ci_index, NodeId owner, NodeId body, TypeId bt,
                                    LocalId *env_out, uint32_t **esc, uint32_t *nesc)
{
    Compiler *c = L->c;
    const CheckedBody *cb = L->cb;
    const ClosureInfo *ci = &cb->closures.items[ci_index];
    Span sp = span(L, owner);
    bool has_ret = L->ret != TY_VOID && L->ret != TY_NEVER;
    uint32_t ncap = ci->captures.len, first = has_ret ? 2 : 1;
    uint32_t nel = first + ncap;
    TypeId *elems = arena_alloc(&c->arena, (nel + 1) * sizeof *elems);
    KirOperand *ops = arena_alloc(KIR_AR(c), (nel + 1) * sizeof *ops);
    KirPlace *places = arena_alloc(&c->arena, (ncap + 1) * sizeof *places);
    elems[0] = TY_U32;
    ops[0] = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT });
    if (has_ret) {
        elems[1] = type_borrow(c, L->ret, true);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT | KRF_CAPTURE, .type = elems[1], .place = ret_place(L) };
        ops[1] = to_temp(L, rv, owner);
    }
    for (uint32_t i = 0; i < ncap; i++) {
        uint32_t l = ci->captures.items[i];
        if ((cb->locals.items[l].kind == LK_PAYLOAD || L->payload[l].type) && !(L->captured && L->captured[l]))
            places[i] = L->payload[l];
        else
            places[i] = local_place(L, l);
        elems[first + i] = type_borrow(c, places[i].type, true);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT | KRF_CAPTURE, .type = elems[first + i],
                         .place = places[i] };
        ops[first + i] = to_temp(L, rv, owner);
    }
    TypeId envt = type_tuple(c, elems, nel);
    LocalId env = temp(L, envt, owner);
    assign(L, kir_place_local(L->b, env), rv_ops(L, KR_AGGREGATE, envt, ops, nel), sp);
    TypeId envref = type_borrow(c, envt, true);
    KirRvalue er = { .kind = KR_REF, .flags = KRF_ENV | KRF_MUT, .type = envref, .place = kir_place_local(L->b, env) };
    KirOperand envop = to_temp(L, er, owner);
    *env_out = env;

    /* The body. */
    InstId root = L->b->inst;
    for (int i = 0; i < 1000 && L->kp->instances.items[root].kind == KI_CLOSURE; i++)
        root = L->kp->instances.items[root].aux;
    uint32_t made = 0;
    u32map_get(&L->kp->closures_made, root, &made);
    u32map_put(&c->arena, &L->kp->closures_made, root, made + 1);
    InstId inst = kir_closure_ref(c, L->kp, cb->fn, owner, root, LIT_UNNUMBERED + made, bt);
    Lower L2 = { 0 };
    L2.c = c;
    L2.kp = L->kp;
    L2.cb = cb;
    L2.field_default = L->field_default;
    L2.r = L->r;
    L2.ast = L->ast;
    L2.ret = L->ret;
    L2.blk = true;
    L2.b = kir_body_new(c, inst, cb->fn, TY_BOOL);
    L2.b->closure = true;
    L2.b->lit_span = sp;
    if (!L->captured) {
        L->captured = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L->captured);
        L->capture = arena_alloc(KIR_AR(c), (cb->locals.len + 1) * sizeof *L->capture);
    }
    L2.lmap = L->lmap;
    L2.caught = L->caught;
    L2.payload = L->payload;
    L2.captured = L->captured;
    L2.capture = L->capture;
    L2.lit_lends = L->lit_lends;
    bool *was_captured = arena_alloc(&c->arena, (ncap + 1) * sizeof *was_captured);
    KirPlace *was_capture = arena_alloc(&c->arena, (ncap + 1) * sizeof *was_capture);
    Span close = span(L, body);
    uint32_t line, col;
    source_line_col(c, close.file, close.end - 1, &line, &col);
    L2.b->closing_brace = (Span){ close.file, close.end - 1, close.end, line, col };
    L2.bb = kir_block(c, L2.b);
    LocalId envl = kir_local(c, L2.b, envref, 0, sp, false);
    L2.b->locals.items[envl].is_param = true;
    L2.b->nparams = 1;
    for (uint32_t i = 0; i < ci->nparams; i++) {
        uint32_t l = ci->first_local + i;
        const LocalInfo *li = &cb->locals.items[l];
        bool mut = type_fn_param_mode(c, bt, i) == PM_MUT;
        bool by_ref = !mut && lower_fn_type_by_ref(c, bt, i);
        TypeId t = mut || by_ref ? type_borrow(c, li->type, mut) : li->type;
        LocalId kl = kir_local(c, L2.b, t, li->name, ast_span(L->ast, li->node), false);
        L2.b->locals.items[kl].is_param = true;
        L2.b->locals.items[kl].by_pointer = mut || by_ref;
        L2.b->locals.items[kl].by_ref = by_ref;
        L2.lmap[l] = kl;
        L2.b->nparams++;
    }
    own_params(&L2, cb, ci->first_local, ci->first_local + ci->nparams, bt);
    if (node(L, owner)->kind == N_FOR) {
        /* `for ((a, b) in e)`: a tuple binding takes its parameter apart
         * (6.5). */
        LoopRecord lr = ast_loop_record(L->ast, owner);
        for (uint32_t i = 0; i < ci->nparams && i < ast_list_len(L->ast, lr.vars); i++) {
            NodeId pv = ast_list(L->ast, lr.vars)[i];
            if (node(L, pv)->kind != N_FOR_VAR)
                bind_destructure(&L2, pv, kir_place_local(L2.b, L2.lmap[ci->first_local + i]), false, 0);
        }
    }
    KirPlace envp = kir_place_project(c, L2.b, kir_place_local(L2.b, envl), (KirProj){ .kind = KP_DEREF }, envt);
    L2.blk_code = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = 0 }, TY_U32);
    if (has_ret) {
        KirPlace f = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = 1 }, elems[1]);
        L2.blk_ret = kir_place_project(c, L2.b, f, (KirProj){ .kind = KP_DEREF }, L->ret);
    } else {
        L2.blk_ret = kir_place_local(L2.b, 0);      /* never written */
    }
    for (uint32_t i = 0; i < ncap; i++) {
        uint32_t l = ci->captures.items[i];
        KirPlace f = kir_place_project(c, L2.b, envp, (KirProj){ .kind = KP_TUPLE, .a = first + i }, elems[first + i]);
        was_captured[i] = L2.captured[l];
        was_capture[i] = L2.capture[l];
        L2.captured[l] = true;
        L2.capture[l] = kir_place_project(c, L2.b, f, (KirProj){ .kind = KP_DEREF }, places[i].type);
    }
    /* `continue` and the end give true; `break` stops the call. */
    BlockId cont = lower_new_block(&L2), brk = lower_new_block(&L2), entry = L2.bb;
    L2.bb = cont;
    assign(&L2, kir_place_local(L2.b, 0), rv_use(&L2, bool_const(&L2, true)), L2.b->closing_brace);
    kir_terminate(L2.b, cont, (KirTerm){ .kind = KT_RETURN, .span = L2.b->closing_brace });
    L2.bb = brk;
    assign(&L2, L2.blk_code, rv_use(&L2, kir_const(c, L2.b, TY_U32, (ConstValue){ .kind = CV_INT,
                                                                               .mag = BLK_BREAK })), sp);
    assign(&L2, kir_place_local(L2.b, 0), rv_use(&L2, bool_const(&L2, false)), sp);
    kir_terminate(L2.b, brk, (KirTerm){ .kind = KT_RETURN, .span = sp });
    L2.bb = entry;
    vec_push(&c->arena, &L2.loops, ((LoopFrame){ owner, brk, cont, 0 }));
    lower_block(&L2, body);
    run_defers(&L2, 0, DM_NORMAL, body);     /* the `move` parameters (7.4) */
    L2.defers.len = 0;
    go(&L2, cont, L2.b->closing_brace);
    finish_parts(&L2);
    for (uint32_t i = ncap; i-- > 0;) {
        uint32_t l = ci->captures.items[i];
        L2.captured[l] = was_captured[i];
        L2.capture[l] = was_capture[i];
    }
    kir_check_body(c, L2.b);
    check_sizes(c, L2.b);
    vec_push(&c->arena, &L->kp->bodies, L2.b);
    /* Only the lowered block can write its private control field. The
     * synthetic break epilogue exists even when no path enters it. */
    Arena scratch = { 0 };
    KirCfg cfg;
    kir_cfg(L2.b, &scratch, &cfg);
    bool can_stop = false;
    for (uint32_t i = 0; i < cfg.nr && !can_stop; i++) {
        const KirBlock *bb = &L2.b->blocks.items[cfg.order[i]];
        for (uint32_t j = 0; j < bb->stmts.len; j++) {
            const KirStmt *st = &bb->stmts.items[j];
            if (st->kind == KS_ASSIGN && st->place.base_kind == KB_LOCAL &&
                st->place.base == envl && st->place.nproj == 2) {
                const KirProj *p = &L2.b->projs.items[st->place.first_proj];
                if (p[0].kind == KP_DEREF && p[1].kind == KP_TUPLE && p[1].a == 0) {
                    can_stop = true;
                    break;
                }
            }
        }
    }
    arena_release(&scratch);
    L2.b->block_always_continues = !can_stop;
    if (!can_stop) *env_out = 0;
    *esc = L2.blk_escapes.items;
    *nesc = L2.blk_escapes.len;
    KirOperand fops[2] = { { .kind = KO_FN, .type = bt, .inst = inst, .decl = cb->fn }, envop };
    return to_temp(L, rv_ops(L, KR_FN_VALUE, bt, fops, 2), owner);
}

uint32_t lower_type_glue(Compiler *c, KirProgram *kp, TypeId t)
{
    Lower L = { .c = c, .kp = kp };
    return drop_glue(&L, t, 0);
}

void lower_decl_extras(Compiler *c, KirProgram *kp, CheckResult *r, DeclId d)
{
    Lower L = { .c = c, .kp = kp, .r = r, .field_default = r->field_default };
    const Decl *dp = decl_get(c, d);
    /* The fields of an instance of a generic type have its generic's
     * defaults, which the generic's unit owns. */
    if (dp->generic && dp->kind != DK_DISTINCT)
        return;
    if (dp->kind == DK_STRUCT) {
        for (uint32_t i = 0; i < dp->count; i++) {
            uint32_t fi = dp->first + i;
            if (c->prog->fields.items[fi].default_value && field_default_is_call(c, fi) && r->field_call[fi])
                default_instance(&L, fi);
        }
    } else if (dp->kind == DK_ENUM) {
        for (uint32_t v = 0; v < dp->count; v++) {
            const Variant *var = decl_variant(c, d, v);
            for (uint32_t i = 0; i < var->field_count; i++) {
                uint32_t fi = var->first_field + i;
                if (c->prog->fields.items[fi].default_value && field_default_is_call(c, fi) && r->field_call[fi])
                    default_instance(&L, fi);
            }
        }
    }
}

/* Each function is lowered and checked in an arena of its own (DESIGN.md
 * 4.26): its bodies, and the bodies of the literals and glue it made
 * (kp->bodies from `from` on), are then copied out at their final sizes,
 * and the copies growth left behind are freed with the arena. */
static void body_arena_begin(Compiler *c, Arena *scratch)
{
    *scratch = (Arena){ 0 };
    c->kir_arena = scratch;
}

static bool body_arena_end(Compiler *c, Arena *scratch, KirProgram *kp, uint32_t from, KirBody *b)
{
    c->kir_arena = NULL;
    if (kp && c->discard_kir && !(b && b->fn && decl_is_kernel(c, b->fn))) {
        kp->bodies.len = from;
        kp = NULL;
    }
    if (kp) {
        /* Also with errors: the build cache keeps the KIR of a run
         * that failed, and a build must not depend on it (DESIGN.md 9). */
        for (uint32_t i = from; i < kp->bodies.len; i++) {
            kir_forward_moves(c, kp->bodies.items[i], scratch);
            kir_body_compact(kp->bodies.items[i], &c->arena);
        }
        if (b) {
            kir_forward_moves(c, b, scratch);
            kir_body_compact(b, &c->arena);
        }
    }
    arena_release(scratch);
    return kp != NULL;
}

/* The trial of generic body gb was dropped: the construct that dropped
 * it is not implemented, there, as checking a generic body. The run
 * fails (exit 2) and nothing of it is cached (incr_finish). */
static void trial_dropped(Compiler *c, const CheckedBody *gb)
{
    if (!c->trial_miss.set) {
        const Decl *d = decl_get(c, gb->fn);
        not_implemented(c, file_ast(c, d->file), d->node, "checking this generic body");
        return;
    }
    const char *what = c->trial_miss.what, *pre = "not implemented yet: ";
    if (!strncmp(what, pre, strlen(pre)))
        what += strlen(pre);
    compiler_unimplemented(c, "not-implemented", c->trial_miss.file, c->trial_miss.offset, c->trial_miss.end,
                           c->trial_miss.line, c->trial_miss.col,
                           "not implemented yet: checking a generic body containing this construct (%s)", what);
}

/* Whether a node of body cb's tree has the error type. */
typedef struct ErrWalk {
    const CheckedBody *cb;
    const Ast *ast;
    Vec(NodeId) stack;
    Arena *a;
    bool bad;
} ErrWalk;

static void err_walk_push(void *ctx, NodeId child)
{
    ErrWalk *w = ctx;
    vec_push(w->a, &w->stack, child);
}

static bool body_has_error_type(Compiler *c, const CheckedBody *cb, const Ast *ast, NodeId root, Arena *a)
{
    (void)c;
    ErrWalk w = { .cb = cb, .ast = ast, .a = a };
    vec_push(a, &w.stack, root);
    while (w.stack.len && !w.bad) {
        NodeId n = w.stack.items[--w.stack.len];
        if (!n)
            continue;
        if (cb->node_type[n] == TY_ERROR)
            w.bad = true;
        else
            ast_children(ast, n, err_walk_push, &w);
    }
    return w.bad;
}

void lower_clean_bodies(Compiler *c, CheckResult *r)
{
    if (c->unimplemented || !r)
        return;
    uint32_t base = c->diags.len;
    Arena tmp = { 0 };
    KirProgram *kp = arena_alloc(&c->arena, sizeof *kp);
    bool discard = c->discard_kir;
    c->discard_kir = true;
    /* The bodies of plain functions, then the generic ones as they are
     * declared (lower_program's trials). */
    for (uint32_t bi = 1; bi < r->count + r->generics.len; bi++) {
        bool generic = bi >= r->count;
        const CheckedBody *cb = generic ? r->generics.items[bi - r->count] : r->bodies[bi];
        if (!cb)
            continue;
        const Decl *dp = decl_get(c, cb->fn);
        if (dp->kind != DK_FN)
            continue;
        const Ast *ast = file_ast(c, dp->file);
        Span sp = ast_span(ast, dp->node);
        bool clean = true;
        for (uint32_t i = 0; i < base && clean; i++) {
            const Diagnostic *g = &c->diags.items[i];
            /* A receiver-alignment diagnostic does not invalidate its
             * typed AST. Keep lowering it to find other reference errors;
             * the final pass removes duplicates already reported above. */
            if (g->severity == SEV_ERROR && g->file == sp.file
                && g->offset >= sp.start && g->offset < sp.end
                && (!g->slug || strcmp(g->slug, "packed-field-reference")))
                clean = false;
        }
        if (!clean || body_has_error_type(c, cb, ast, dp->node, &tmp))
            continue;
        uint32_t ndiags = c->diags.len, errs = c->error_count, unimpl = c->unimplemented;
        c->quiet_unimplemented = true;
        c->generic_trial = generic;
        c->trial_base = unimpl;
        c->trial_miss.set = false;
        Arena scratch;
        uint32_t from = kp->bodies.len;
        body_arena_begin(c, &scratch);
        KirBody *b = lower_body(c, kp, r, cb);
        if (c->unimplemented == unimpl)
            kir_check_body(c, b);
        body_arena_end(c, &scratch, kp, from, b);
        c->quiet_unimplemented = false;
        c->generic_trial = false;
        if (c->unimplemented != unimpl) {
            c->diags.len = ndiags;
            c->error_count = errs;
            c->unimplemented = unimpl;
        }
    }
    c->discard_kir = discard;
    arena_release(&tmp);
    /* An error the checker reported on the same line is not repeated. */
    uint32_t w = base;
    for (uint32_t i = base; i < c->diags.len; i++) {
        Diagnostic g = c->diags.items[i];
        bool dup = false;
        for (uint32_t j = 0; j < base && !dup; j++) {
            const Diagnostic *e = &c->diags.items[j];
            dup = e->severity == SEV_ERROR && e->file == g.file && e->line == g.line && e->slug && g.slug
                  && !strcmp(e->slug, g.slug);
        }
        if (dup) {
            if (g.severity == SEV_ERROR)
                c->error_count--;
            continue;
        }
        c->diags.items[w++] = g;
    }
    c->diags.len = w;
}

KirProgram *lower_program(Compiler *c, CheckResult *r)
{
    KirProgram *kp = arena_alloc(&c->arena, sizeof *kp);
    if (c->prog->main)
        kp->main = kir_instance(c, kp, c->prog->main, NULL, 0);
    for (DeclId d = 1; d < c->prog->decls.len; d++) {
        Decl *dp = decl_get(c, d);
        /* The hidden whole of a tuple `let` is never read: its names are
         * globals of their own. */
        if ((dp->kind == DK_LET || dp->kind == DK_VAR || dp->kind == DK_ONCE_LET || dp->kind == DK_TASK_LOCAL
             || (dp->kind == DK_CONST && type_kind(c, dp->type) == TY_ARRAY))
            && dp->name) {
            if (!c->prog->too_large_any && type_too_large(c, dp->type))
                report_too_large(c, file_ast(c, dp->file), dp->node, dp->type);
            vec_push(&c->arena, &kp->globals, d);
            vec_push(&c->arena, &kp->global_init, r->decl_const[d]);
        }
    }
    if (c->incr)
        incr_lower_begin(c);
    for (DeclId d = 1; d < r->count; d++) {
        if (!r->bodies[d])
            continue;
        /* The build cache keeps what lowering finds per unit (incr.h). */
        c->cur_unit = c->incr ? incr_lower_unit(c, d) : 0;
        Arena scratch;
        uint32_t from = kp->bodies.len;
        body_arena_begin(c, &scratch);
        KirBody *b = lower_body(c, kp, r, r->bodies[d]);
        kir_check_body(c, b);
        check_sizes(c, b);
        bool keep = body_arena_end(c, &scratch, kp, from, b);
        c->cur_unit = 0;
        if (keep)
            vec_push(&c->arena, &kp->bodies, b);
    }
    /* Generic bodies are checked at their declaration (8.2): each is
     * lowered once more with its type parameters as they are, into a
     * program of its own that is never emitted, and its KIR checked, which
     * finds the moves of values of concrete types and the borrows. What
     * only an instantiation fixes is opaque there: a constant whose value
     * it decides (trial_opaque), the table of a `dyn` (vtable). A
     * construct the lowering cannot do there drops the trial and its
     * diagnostics, and is reported not implemented: the body would
     * otherwise go unchecked. */
    bool *failed = arena_alloc(&c->arena, c->prog->decls.len + 1);
    for (uint32_t i = 0; i < r->generics.len; i++) {
        const CheckedBody *gb = r->generics.items[i];
        uint32_t ndiags = c->diags.len, errs = c->error_count, unimpl = c->unimplemented;
        KirProgram *trial = arena_alloc(&c->arena, sizeof *trial);
        c->quiet_unimplemented = true;
        c->generic_trial = true;
        c->trial_base = unimpl;
        c->trial_miss.set = false;
        c->cur_unit = c->incr ? incr_lower_unit(c, gb->fn) : 0;
        /* The trial's KIR is never kept. */
        Arena scratch;
        body_arena_begin(c, &scratch);
        KirBody *b = lower_body(c, trial, r, gb);
        if (c->unimplemented == unimpl)
            kir_check_body(c, b);
        body_arena_end(c, &scratch, NULL, 0, NULL);
        c->quiet_unimplemented = false;
        c->generic_trial = false;
        if (c->unimplemented != unimpl) {
            c->cur_unit = 0;
            c->diags.len = ndiags;
            c->error_count = errs;
            c->unimplemented = unimpl;
            trial_dropped(c, gb);
            continue;
        }
        if (c->error_count != errs) {
            failed[gb->fn] = true;
            if (c->cur_unit)
                incr_note_trial_failed(c, gb->fn);
        }
        c->cur_unit = 0;
    }
    /* The trials of the generic bodies the build cache did not check
     * again: their diagnostics, and which failed. */
    if (c->incr)
        incr_replay_lowering(c, failed);
    /* The instantiations of generic functions (8.2). */
    for (uint32_t i = 0; i < r->instances.len; i++) {
        uint32_t ndiags = c->diags.len, errs = c->error_count;
        Arena scratch;
        uint32_t from = kp->bodies.len;
        body_arena_begin(c, &scratch);
        KirBody *b = lower_body(c, kp, r, r->instances.items[i]);
        kir_check_body(c, b);
        if (c->error_count == errs)
            check_sizes(c, b);
        bool keep = body_arena_end(c, &scratch, kp, from, b);
        if (c->error_count != errs) {
            /* The generic body was checked above: an instantiation that
             * finds more is beyond this compiler, and one whose generic
             * body had errors repeats them. When the program already has
             * errors, the instance may come from a rejected call (a
             * function argument that does not convert, 7.5), and its
             * errors are dropped: the program is rejected anyway. */
            const char *what = c->diags.len > ndiags && !strncmp(c->diags.items[ndiags].slug, "borrow", 6)
                                   ? "a borrow error that only this instantiation has"
                                   : "a move error that only this instantiation has";
            c->diags.len = ndiags;
            c->error_count = errs;
            Decl *d = decl_get(c, r->instances.items[i]->fn);
            if (!failed[r->instances.items[i]->fn] && !errs)
                not_implemented(c, file_ast(c, d->file), d->node, what);
            continue;
        }
        if (keep)
            vec_push(&c->arena, &kp->bodies, b);
    }
    /* Wrapping specializations of `kernel? fn`s called from kernel code (12.2). */
    /* Track lowered instance IDs separately from kp->bodies because
     * `bhopc check` sets c->discard_kir (`keep == false`) and drops bodies. */
    Vec(uint8_t) lowered = { 0 };
    for (;;) {
        bool added = false;
        for (InstId id = 1; id < kp->instances.len; id++) {
            while (lowered.len <= id) vec_push(&c->arena, &lowered, 0);
            if (lowered.items[id]) continue;
            const KirInstance *in = &kp->instances.items[id];
            if (in->kind != KI_FN || in->aux != 1) continue;
            bool have = false;
            for (uint32_t bi = 0; bi < kp->bodies.len; bi++) {
                if (kp->bodies.items[bi]->inst == id) { have = true; break; }
            }
            if (have) { lowered.items[id] = 1; continue; }
            const CheckedBody *cb = NULL;
            if (!in->ntargs && in->fn < r->count) {
                cb = r->bodies[in->fn];
            } else {
                for (uint32_t j = 0; j < r->instances.len; j++) {
                    const CheckedBody *cand = r->instances.items[j];
                    if (cand->fn == in->fn && cand->ntargs == in->ntargs &&
                        (!in->ntargs || !memcmp(cand->args, in->targs, in->ntargs * sizeof *in->targs))) {
                        cb = cand; break;
                    }
                }
            }
            if (!cb) { lowered.items[id] = 1; continue; }
            lowered.items[id] = 1;
            Arena scratch;
            uint32_t from = kp->bodies.len;
            body_arena_begin(c, &scratch);
            KirBody *b = lower_body_ex(c, kp, r, cb, true);
            kir_check_body(c, b);
            check_sizes(c, b);
            bool keep = body_arena_end(c, &scratch, kp, from, b);
            if (keep) vec_push(&c->arena, &kp->bodies, b);
            added = true;
        }
        if (!added) break;
    }
    if (c->prog->main) {
        /* An error from `main` is printed by its type's `format` (9.11). */
        const Decl *md = decl_get(c, c->prog->main);
        TypeId rt = md->base;
        if (type_kind(c, rt) == TY_ERRUNION && !runtime_prints(type_err(c, rt))) {
            Lower L = { .c = c, .kp = kp, .ast = file_ast(c, md->file) };
            kp->main_error_fmt = formatter(&L, type_err(c, rt), md->node, 0);
        }
    }
    kir_check_uniformity(c, kp);
    if (c->discard_kir)
        kp->bodies.len = 0;
    memcheck_filter_diags(c, 0);
    return kp;
}

/* ---- Tables for KIR kept by the build cache (incr_kir.c) -------------------------------- */

uint32_t lower_drop_glue(Compiler *c, KirProgram *kp, TypeId t)
{
    Lower L = { .c = c, .kp = kp };
    return drop_glue(&L, t, 0);
}

/* The glue a spawn's task needs (cgen.c, emit_spawn), found by type: the
 * result's drop glue, and the drop glue and formatter of the errors that
 * a `fail_fast` scope records from the
 * function's error. The decoder of cached KIR calls it too. */
void lower_spawn_glue(Compiler *c, KirProgram *kp, TypeId tt, uint32_t flags)
{
    Lower L = { .c = c, .kp = kp };
    /* A pinned spawn gives `Task[R] ! SpawnError` (11.2). */
    if ((flags & SPF_PINNED) && type_kind(c, tt) == TY_ERRUNION)
        tt = type_get(c, tt)->a;
    if (type_kind(c, tt) != TY_STRUCT)
        return;
    const Decl *td = decl_get(c, type_decl(c, tt));
    if (!td->targs)
        return;
    TypeId r = td->targs[0];
    drop_glue(&L, r, 0);
    if (type_kind(c, r) == TY_ERRUNION) {
        TypeId et = type_err(c, r);
        drop_glue(&L, et, 0);
        /* Only an error that converts to `Error` is recorded by a
         * `fail_fast` scope; any other reaches `join` alone (11.2). */
        if (!runtime_prints(et) && error_converts(c, et))
            formatter(&L, et, 0, 0);
    }
}

uint32_t lower_formatter(Compiler *c, KirProgram *kp, TypeId t)
{
    Lower L = { .c = c, .kp = kp };
    return formatter(&L, t, 0, 0);
}

uint32_t lower_vtable(Compiler *c, KirProgram *kp, TypeId t, TypeId iface)
{
    Lower L = { .c = c, .kp = kp };
    return vtable(&L, t, iface, 0);
}

uint32_t lower_add_path(Compiler *c, KirProgram *kp, const uint32_t *v, uint32_t n)
{
    Lower L = { .c = c, .kp = kp };
    return add_path(&L, v, n);
}

InstId lower_compare_inst(Compiler *c, KirProgram *kp, TypeId t, uint8_t op, uint8_t flags, bool *made)
{
    uint32_t key[3] = { t, (uint32_t)op, flags };
    uint32_t h = hash_bytes(key, sizeof key), head = 0;
    h = h ? h : 1;
    u32map_get(&kp->compare_by_hash, h, &head);
    *made = false;
    for (uint32_t i = head; i; i = kp->compares.items[i].next) {
        const KirCompareGlue *gl = &kp->compares.items[i];
        if (gl->type == t && gl->op == op && gl->flags == flags)
            return gl->inst;
    }
    InstId inst = kir_closure_instance(c, kp, KI_COMPARE, 0, 0, kp->compares.len ? kp->compares.len : 1);
    if (!kp->compares.len)
        vec_push(&c->arena, &kp->compares, ((KirCompareGlue){ 0 }));
    vec_push(&c->arena, &kp->compares, ((KirCompareGlue){ t, op, flags, inst, head }));
    u32map_put(&c->arena, &kp->compare_by_hash, h, kp->compares.len - 1);
    *made = true;
    return inst;
}

KirBody *lower_one(Compiler *c, KirProgram *kp, CheckResult *r, DeclId d)
{
    if (!r->bodies[d])
        return NULL;
    Arena scratch;
    uint32_t from = kp->bodies.len;
    body_arena_begin(c, &scratch);
    KirBody *b = lower_body(c, kp, r, r->bodies[d]);
    kir_check_body(c, b);
    check_sizes(c, b);
    if (!body_arena_end(c, &scratch, kp, from, b))
        return NULL;
    vec_push(&c->arena, &kp->bodies, b);
    return b;
}
