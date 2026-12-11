/* The places of one KIR body, canonical (kplace.h). Moved from borrow.c,
 * which asks the most of them. */
#include "kplace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const KirProj *kp_projs(KPlaces *k, const KirPlace *p)
{
    return &k->b->projs.items[p->first_proj];
}

bool kp_is_temp(KPlaces *k, LocalId l)
{
    const KirLocal *lo = &k->b->locals.items[l];
    return !lo->name && !lo->is_param && !lo->const_copy && l != 0;
}

bool kp_is_env(KPlaces *k, LocalId l)
{
    return k->b->closure && l == 1;
}

bool kp_is_ptr_param(KPlaces *k, LocalId l)
{
    const KirLocal *lo = &k->b->locals.items[l];
    return lo->is_param && (lo->by_pointer || lo->by_ref);
}

TypeKind kp_ukind(KPlaces *k, TypeId t)
{
    return t ? type_kind(k->c, type_underlying(k->c, t)) : TY_ERROR;
}

/* Whether a value of type t refers to other storage: a `&T`, slice, view
 * or `dyn` (what it refers to is a BDEREF). */
bool kp_refers(KPlaces *k, TypeId t)
{
    TypeKind tk = kp_ukind(k, t);
    return tk == TY_BORROW || tk == TY_SLICE || tk == TY_VIEW || tk == TY_DYN;
}

/* The type of the place one projection pj further than a place of type t,
 * or 0 when unknown. */
TypeId kp_proj_type(KPlaces *k, TypeId t, const KirProj *pj)
{
    Compiler *c = k->c;
    if (!t)
        return 0;
    TypeKind tk = type_kind(c, t);
    switch (pj->kind) {
    case KP_FIELD:
        if (tk == TY_RANGE)
            return pj->a < 2 ? type_elem(c, t) : pj->a == 2 ? TY_U128 : TY_BOOL;
        if (tk == TY_PAYLOAD) {
            Variant *v = decl_variant(c, type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
            return c->prog->fields.items[v->first_field + pj->a].type;
        }
        if (tk == TY_STRUCT || tk == TY_UNION)
            return decl_field(c, type_decl(c, t), pj->a)->type;
        return 0;
    case KP_PAYLOAD:
        return type_payload(c, type_decl(c, t), pj->a);
    case KP_TUPLE:
        return type_list(c, t)[pj->a];
    case KP_INDEX:
        return tk == TY_MATRIX ? type_vector(c, type_elem(c, t), (uint32_t)(type_get(c, t)->n & 0xFF))
               : tk == TY_STR ? TY_U8 : type_elem(c, t);
    case KP_VARIANT_FIELD: {
        Variant *v = decl_variant(c, type_decl(c, t), pj->a);
        return c->prog->fields.items[v->first_field + pj->b].type;
    }
    case KP_OPT_VALUE: case KP_ERR_VALUE:
        return tk != TY_SHARED ? type_elem(c, t) : t;
    case KP_ERR_ERROR:
        return type_err(c, t);
    default:
        return type_elem(c, t);
    }
}

static uint64_t mix4(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    uint64_t h = (((a * 0x9E3779B97F4A7C15ull ^ b) * 0xC2B2AE3D27D4EB4Full ^ c) * 0x9E3779B97F4A7C15ull ^ d)
                 * 0xC2B2AE3D27D4EB4Full;
    return h ^ (h >> 31);
}

static uint64_t pl_hash(KPlaces *k, uint32_t n)
{
    const KPNode *q = &k->pl.items[n];
    return mix4(q->parent, q->kind, q->a, q->b);
}

static bool pl_eq(KPlaces *k, uint32_t n, const KPNode *p)
{
    const KPNode *q = &k->pl.items[n];
    return q->parent == p->parent && q->kind == p->kind && q->a == p->a && q->b == p->b;
}

/* The slot of node key in the table of interned nodes: the one holding
 * it, or an empty one, where the caller stores it. */
static uint32_t *pl_slot(KPlaces *k, const KPNode *key)
{
    KPTab *t = &k->ht;
    if (t->n * 2 >= t->cap) {
        uint32_t ncap = t->cap ? t->cap * 2 : 256;
        uint32_t *nt = calloc(ncap, sizeof *nt);
        if (!nt)
            fatal("out of memory");
        for (uint32_t i = 0; i < t->cap; i++)
            if (t->t[i]) {
                uint32_t j = (uint32_t)pl_hash(k, t->t[i] - 1) & (ncap - 1);
                while (nt[j])
                    j = (j + 1) & (ncap - 1);
                nt[j] = t->t[i];
            }
        free(t->t);
        t->t = nt;
        t->cap = ncap;
    }
    uint32_t j = (uint32_t)mix4(key->parent, key->kind, key->a, key->b) & (t->cap - 1);
    while (t->t[j] && !pl_eq(k, t->t[j] - 1, key))
        j = (j + 1) & (t->cap - 1);
    return &t->t[j];
}

/* The node (parent, kind, a, b), made on first use. A root (parent 0)
 * is made once by kp_root, which keeps it, so only the other nodes are
 * interned. */
static uint32_t pl_intern(KPlaces *k, uint32_t parent, uint8_t kind, uint32_t a, uint32_t b, TypeId type, LocalId root)
{
    KPNode n = { .parent = parent, .a = a, .b = b, .type = type, .root = root, .kind = kind };
    uint32_t *slot = NULL;
    if (parent) {
        slot = pl_slot(k, &n);
        if (*slot)
            return *slot - 1;
    }
    if (parent) {
        const KPNode *p = &k->pl.items[parent];
        const KPNode *P = k->pl.items, *j = &P[p->jump];
        n.depth = p->depth + 1;
        n.top = p->kind == PK_ROOT ? k->pl.len : p->top;
        /* Myers' skew-binary jumps: a jump's length depends only on the
         * depth, and any ancestor is O(log depth) jumps away. */
        n.jump = p->depth - j->depth == j->depth - P[j->jump].depth ? j->jump : parent;
        n.lbd = kind == PK_BDEREF ? k->pl.len : p->lbd;
        n.lbo = kind == PK_BDEREF || kind == PK_ODEREF ? k->pl.len : p->lbo;
        n.data = p->data || kind == PK_DATA;
        n.fd = p->fd;
        n.fdn = p->fdn;
        bool deref = kind == PK_BDEREF || kind == PK_ODEREF || kind == PK_DATA;
        if (deref && !p->fd) {
            n.fd = kind;
            n.fdn = k->pl.len;
        }
    } else {
        n.jump = k->pl.len;
    }
    vec_push_heap(&k->pl, n);
    if (slot) {
        *slot = k->pl.len;
        k->ht.n++;
    }
    return k->pl.len - 1;
}

/* The node of local l itself. A parameter passed by pointer, and a
 * literal's environment, stand for what they point at. */
uint32_t kp_root(KPlaces *k, LocalId l)
{
    if (!k->root[l]) {
        const KirLocal *lo = &k->b->locals.items[l];
        TypeId t = lo->type;
        if ((kp_is_ptr_param(k, l) || kp_is_env(k, l)) && type_kind(k->c, t) == TY_BORROW)
            t = type_elem(k->c, t);
        k->root[l] = pl_intern(k, 0, PK_ROOT, l, 0, t, l);
    }
    return k->root[l];
}

uint32_t kp_child(KPlaces *k, uint32_t n, uint8_t kind, uint32_t a, uint32_t b, TypeId type)
{
    return pl_intern(k, n, kind, a, b, type, k->pl.items[n].root);
}

/* What the value at node n refers to, by its type. */
uint32_t kp_deref_by_type(KPlaces *k, uint32_t n)
{
    Compiler *c = k->c;
    TypeId t = k->pl.items[n].type, u = t ? type_underlying(c, t) : 0;
    switch (u ? type_kind(c, u) : TY_ERROR) {
    case TY_SHARED:
        return kp_child(k, n, PK_ODEREF, 0, 0, type_elem(c, u));
    case TY_STR:
        return kp_child(k, n, PK_DATA, 0, 0, TY_U8);
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_PTR:
        return kp_child(k, n, PK_BDEREF, 0, 0, type_elem(c, u));
    default:
        return kp_child(k, n, PK_BDEREF, 0, 0, t);
    }
}

/* What node n refers to: of a local, what it stands for (kp_ensure). */
uint32_t kp_child_deref(KPlaces *k, uint32_t n)
{
    const KPNode *p = &k->pl.items[n];
    if (p->kind == PK_ROOT && !kp_is_ptr_param(k, p->root) && !kp_is_env(k, p->root)) {
        kp_ensure(k, p->root);
        return k->dplace[p->root];
    }
    return kp_deref_by_type(k, n);
}

/* Node n one projection pj further. */
uint32_t kp_project(KPlaces *k, uint32_t n, const KirProj *pj)
{
    TypeId t = k->pl.items[n].type;
    TypeId pt = kp_proj_type(k, t ? type_underlying(k->c, t) : 0, pj);
    switch (pj->kind) {
    case KP_DEREF:
        return kp_child_deref(k, n);
    case KP_INDEX: {
        TypeKind tk = kp_ukind(k, t);
        if (tk == TY_SLICE || tk == TY_VIEW || tk == TY_STR || tk == TY_BORROW)
            return kp_child_deref(k, n);
        return kp_child(k, n, PK_ELEM, 0, 0, pt);
    }
    case KP_FIELD:
        return kp_child(k, n, PK_FIELD, pj->a, 0, pt);
    case KP_TUPLE:
        return kp_child(k, n, PK_TUPLE, pj->a, 0, pt);
    case KP_PAYLOAD:
        return kp_child(k, n, PK_PAYLOAD, pj->a, 0, pt);
    case KP_VARIANT_FIELD:
        return kp_child(k, n, PK_VFIELD, pj->a, pj->b, pt);
    case KP_OPT_VALUE:
        return kp_child(k, n, PK_OPT, 0, 0, pt);
    case KP_ERR_VALUE:
        return kp_child(k, n, PK_ERRV, 0, 0, pt);
    case KP_ERR_ERROR:
        return kp_child(k, n, PK_ERRE, 0, 0, pt);
    default:
        return kp_child(k, n, PK_LANE, pj->a, 0, pt);
    }
}

/* Whether projection pj of a value of type t goes through what the value
 * refers to: a dereference, or an element of a slice, view or `str`. */
bool kp_derefs(KPlaces *k, TypeId t, const KirProj *pj)
{
    TypeKind tk = kp_ukind(k, t);
    return pj->kind == KP_DEREF || (pj->kind == KP_INDEX && (tk == TY_SLICE || tk == TY_VIEW || tk == TY_STR));
}

/* The canonical node of place p, or 0 for a module-level variable. */
uint32_t kp_canon(KPlaces *k, const KirPlace *p)
{
    if (p->base_kind != KB_LOCAL)
        return 0;
    LocalId l = p->base;
    kp_ensure(k, l);
    if (!p->nproj)
        return k->bplace[l];
    const KirProj *pj = kp_projs(k, p);
    uint32_t i = kp_derefs(k, k->pl.items[k->bplace[l]].type, pj);
    uint32_t n = i ? k->dplace[l] : k->bplace[l];
    for (; i < p->nproj; i++)
        n = kp_project(k, n, &pj[i]);
    return n;
}

/* Whether p is in the slot of its base local. */
bool kp_in_own_slot(KPlaces *k, const KirPlace *p)
{
    if (p->base_kind != KB_LOCAL)
        return false;
    TypeId t = k->b->locals.items[p->base].type;
    for (uint32_t i = 0; i < p->nproj; i++) {
        if (!t || kp_derefs(k, t, &kp_projs(k, p)[i]))
            return false;
        t = kp_proj_type(k, type_underlying(k->c, t), &kp_projs(k, p)[i]);
    }
    return true;
}

/* The place without its last field: the `List` whose buffer field a
 * buffer slice reads. */
uint32_t kp_strip_field(KPlaces *k, uint32_t n)
{
    const KPNode *p = &k->pl.items[n];
    return p->kind == PK_FIELD ? p->parent : n;
}

/* The place alias definition d reads. */
const KirPlace *kp_alias_src(KPlaces *k, const KirStmt *d)
{
    const KirRvalue *rv = &d->rv;
    if (kir_rvalue_has_place(rv) && rv->kind != KR_BUF && rv->kind != KR_MANAGED
        && !(rv->kind == KR_VIEW && rv->op != KV_OF_ARRAY))
        return &rv->place;
    return &k->b->operands.items[rv->first_op].place;
}

/* What the place an alias reads gives it, once that place's local is
 * known: *bp, the node its value stands for, and *dp, what it refers to. */
static void alias_places(KPlaces *k, LocalId l, uint32_t *bp, uint32_t *dp)
{
    const KirStmt *d = k->adef[l];
    uint32_t q = kp_canon(k, kp_alias_src(k, d));
    *bp = kp_root(k, l);
    switch (k->akind[l]) {
    case KPA_REF: case KPA_DYN:
        *dp = q;
        break;
    case KPA_BORROW:
        *bp = q;
        *dp = kp_child_deref(k, q);
        break;
    case KPA_COPY: case KPA_RETYPE: {
        /* A temporary's shallow copy of a value that is not plain is
         * that value: what it owns or refers to is the source's. A named
         * copy of a reference, slice, view or `dyn`, or any copy of a
         * `&T`, refers to what the source refers to, from a slot of its
         * own. */
        TypeId lt = k->b->locals.items[l].type;
        bool own = kp_ukind(k, lt) == TY_BORROW || (kp_refers(k, lt) && !kp_is_temp(k, l));
        if (k->akind[l] == KPA_COPY && !own && (type_class(k->c, lt) != TC_PLAIN || type_kind(k->c, lt) == TY_BUF))
            *bp = q;
        *dp = kp_child_deref(k, q);
        break;
    }
    case KPA_DATA: {
        uint32_t lst = d->rv.op == KB_SLICE ? kp_strip_field(k, q) : q;
        TypeId et = type_kind(k->c, d->rv.type) == TY_SLICE ? type_elem(k->c, d->rv.type) : TY_U8;
        *dp = kp_child(k, lst, PK_DATA, 0, 0, et);
        break;
    }
    case KPA_SLICE: {
        TypeKind tk = kp_ukind(k, k->pl.items[q].type);
        *dp = tk == TY_ARRAY ? kp_child(k, q, PK_ELEM, 0, 0, type_elem(k->c, type_underlying(k->c, k->pl.items[q].type)))
                             : kp_child_deref(k, q);
        break;
    }
    case KPA_VIEW:
        if (d->rv.op == KV_OF_ARRAY)
            *dp = kp_child(k, q, PK_ELEM, 0, 0, type_elem(k->c, d->rv.type));
        else
            *dp = kp_child_deref(k, q);
        break;
    default:
        *dp = kp_deref_by_type(k, *bp);
        break;
    }
}

/* Local l's places (bplace, dplace), computed once, iteratively: a chain
 * of n aliases costs O(n). */
void kp_ensure(KPlaces *k, LocalId l0)
{
    if (k->cst[l0] == 2)
        return;
    KPStack *st = &k->cst_stack;
    uint32_t base = st->len;
    vec_push(k->scratch, st, l0);
    while (st->len > base) {
        LocalId l = st->items[st->len - 1];
        if (k->cst[l] == 2) {
            st->len--;
            continue;
        }
        const KirStmt *d = k->adef[l];
        if (d) {
            const KirPlace *q = kp_alias_src(k, d);
            LocalId src = q->base;
            if (q->base_kind != KB_LOCAL || k->cst[src] == 1 || src == l) {
                k->adef[l] = NULL;
                k->akind[l] = KPA_NONE;
                continue;
            }
            if (k->cst[src] != 2) {
                k->cst[l] = 1;
                vec_push(k->scratch, st, src);
                continue;
            }
        }
        st->len--;
        if (k->adef[l]) {
            alias_places(k, l, &k->bplace[l], &k->dplace[l]);
        } else {
            k->bplace[l] = kp_root(k, l);
            k->dplace[l] = kp_is_ptr_param(k, l) || kp_is_env(k, l) ? k->bplace[l] : kp_deref_by_type(k, k->bplace[l]);
        }
        k->cst[l] = 2;
    }
}

/* The ancestor of node n at depth d, which is at most n's. */
uint32_t kp_anc_at(KPlaces *k, uint32_t n, uint32_t d)
{
    const KPNode *P = k->pl.items;
    while (P[n].depth > d)
        n = P[P[n].jump].depth >= d ? P[n].jump : P[n].parent;
    return n;
}

bool kp_is_view_op(uint8_t op)
{
    return op == KV_RESHAPE || op == KV_RESHAPE_COL || op == KV_STRIDED || op == KV_TRANSPOSE || op == KV_BLOCK
           || op == KV_LINE || op == KV_RECAST;
}

/* The locals that stand for another place (ensure): a temporary defined
 * once by a copy or move of a place, a reference to one, or a slice, view
 * or `dyn` of one; and a named local defined once by a reference or the
 * shallow copy that passes a value to a borrowed parameter (KRF_BORROW).
 * A named copy is no alias: a borrow through a `shared` it holds is a place
 * inside it, which ends with its scope (7.3). Nothing else may write or
 * mutably borrow the alias's own slot. */
static void alias_defs(KPlaces *k)
{
    Compiler *c = k->c;
    bool *bad = arena_alloc(k->scratch, k->nl);
    for (BlockId bb = 0; bb < k->b->blocks.len; bb++)
        for (uint32_t si = 0; si < k->b->blocks.items[bb].stmts.len; si++) {
            const KirStmt *s = &k->b->blocks.items[bb].stmts.items[si];
            if (s->kind != KS_ASSIGN || s->place.base_kind != KB_LOCAL)
                continue;
            const KirRvalue *rv = &s->rv;
            LocalId l = s->place.base;
            if (!s->place.nproj) {
                uint8_t kind = KPA_NONE;
                bool temp = kp_is_temp(k, l);
                const KirOperand *o0 = rv->nops ? &k->b->operands.items[rv->first_op] : NULL;
                bool o0l = o0 && (o0->kind == KO_COPY || o0->kind == KO_MOVE) && o0->place.base_kind == KB_LOCAL;
                bool pl = kir_rvalue_has_place(rv) && rv->place.base_kind == KB_LOCAL;
                switch (rv->kind) {
                case KR_USE:
                    if (rv->nops == 1 && o0l)
                        kind = (rv->flags & KRF_BORROW) ? KPA_BORROW
                               : temp || kp_refers(k, rv->type) ? KPA_COPY : KPA_NONE;
                    break;
                case KR_REF:
                    if (!(rv->flags & (KRF_ENV | KRF_CAPTURE)) && pl)
                        kind = KPA_REF;
                    break;
                case KR_BUF:
                    if (temp && (rv->op == KB_SLICE || rv->op == KB_STR_BYTES) && o0l)
                        kind = KPA_DATA;
                    break;
                case KR_SLICE:
                    if (temp && pl)
                        kind = KPA_SLICE;
                    break;
                case KR_VIEW:
                    if (temp && (rv->op == KV_OF_ARRAY ? pl : kp_is_view_op(rv->op) && o0l))
                        kind = KPA_VIEW;
                    break;
                case KR_DYN:
                    if (temp && pl)
                        kind = KPA_DYN;
                    break;
                case KR_MANAGED:
                    if (temp && rv->op == KM_RETYPE && o0l && o0->kind == KO_COPY && type_kind(c, rv->type) == TY_DYN)
                        kind = KPA_RETYPE;
                    break;
                default:
                    break;
                }
                if (k->adef[l] || !kind)
                    bad[l] = true;
                k->adef[l] = s;
                k->akind[l] = kind;
            } else if (kp_in_own_slot(k, &s->place)) {
                bad[l] = true;
            }
            /* A mutable borrow of a local's own slot may write it. */
            if (kir_rvalue_has_place(rv) && rv->place.base_kind == KB_LOCAL && kp_in_own_slot(k, &rv->place)
                && ((rv->kind == KR_REF && (rv->flags & KRF_MUT))
                    || ((rv->kind == KR_SLICE || rv->kind == KR_VIEW || rv->kind == KR_DYN)
                        && type_grants_mut(c, rv->type))))
                bad[rv->place.base] = true;
        }
    for (LocalId l = 0; l < k->nl; l++)
        if (bad[l] || k->b->locals.items[l].is_param) {
            k->adef[l] = NULL;
            k->akind[l] = KPA_NONE;
        }
}

/* ---- Objects -------------------------------------------------------------- */

void kp_init(KPlaces *k, Compiler *c, const KirBody *b, Arena *scratch)
{
    memset(k, 0, sizeof *k);
    k->c = c;
    k->b = b;
    k->scratch = scratch;
    k->nl = b->locals.len;
    k->root = arena_alloc(scratch, (size_t)k->nl * sizeof *k->root);
    k->bplace = arena_alloc(scratch, (size_t)k->nl * sizeof *k->bplace);
    k->dplace = arena_alloc(scratch, (size_t)k->nl * sizeof *k->dplace);
    k->adef = arena_alloc(scratch, (size_t)k->nl * sizeof *k->adef);
    k->akind = arena_alloc(scratch, k->nl);
    k->cst = arena_alloc(scratch, k->nl);
    vec_push_heap(&k->pl, ((KPNode){ 0 }));
    alias_defs(k);
}

void kp_release(KPlaces *k)
{
    vec_free_heap(&k->pl);
    free(k->ht.t);
    k->ht = (KPTab){ 0 };
}

/* ---- Effects -------------------------------------------------------------- */

typedef struct EffCx {
    Compiler *c;
    const KirBody *b;
    KPlaces *k;
    KEffFn f;
    void *ctx;
} EffCx;

static void eff_emit(EffCx *x, uint8_t eff, uint8_t fl, const KirPlace *at, KirPlace raw, uint32_t node)
{
    KEffect e = { eff, fl, node, raw, at };
    x->f(x->ctx, &e);
}

/* The effect on place p itself, its node canonical; a whole local read,
 * moved, assigned or copied is the local's own slot, also when the local
 * stands for another place (an alias), but a borrow of it is of that
 * place. */
static void eff_place(EffCx *x, uint8_t eff, uint8_t fl, const KirPlace *p)
{
    uint32_t n = 0;
    if (x->k && p->base_kind == KB_LOCAL)
        n = p->nproj || (eff >= KE_BORROW && !(fl & KEF_OP)) ? kp_canon(x->k, p) : kp_root(x->k, p->base);
    eff_emit(x, eff, fl, p, *p, n);
}

static bool eff_refers(Compiler *c, TypeId t)
{
    TypeKind tk = t ? type_kind(c, type_underlying(c, t)) : TY_ERROR;
    return tk == TY_BORROW || tk == TY_SLICE || tk == TY_VIEW || tk == TY_DYN;
}

/* The operands: read or moved; a copy that borrows its place (a
 * shallow copy for a borrowed parameter or a pattern binding, a
 * receiver's copy, a copy of a buffer) is a borrow of it. */
static void eff_operands(EffCx *x, const KirStmt *s, uint32_t first, uint32_t n)
{
    const KirRvalue *rv = s->kind == KS_ASSIGN ? &s->rv : NULL;
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &x->b->operands.items[first + i];
        if (o->kind != KO_COPY && o->kind != KO_MOVE)
            continue;
        uint8_t e = o->kind == KO_MOVE ? KE_MOVE : KE_READ;
        if (rv && rv->kind == KR_USE && o->kind == KO_COPY
            && ((rv->flags & (KRF_BORROW | KRF_RECV)) || type_kind(x->c, o->type) == TY_BUF))
            e = KE_BORROW;
        eff_place(x, e, KEF_OP, &o->place);
    }
}

/* What the rvalue of assignment s borrows: the place, the node, and how. */
static void eff_rvalue(EffCx *x, const KirStmt *s)
{
    Compiler *c = x->c;
    KPlaces *k = x->k;
    const KirRvalue *rv = &s->rv;
    const KirOperand *o0 = rv->nops ? &x->b->operands.items[rv->first_op] : NULL;
    bool o0p = o0 && (o0->kind == KO_COPY || o0->kind == KO_MOVE);
    bool o0l = o0p && o0->place.base_kind == KB_LOCAL;
    bool pl = kir_rvalue_has_place(rv) && rv->place.base_kind == KB_LOCAL;
    const KirLocal *dl = s->place.base_kind == KB_LOCAL ? &x->b->locals.items[s->place.base] : NULL;
    bool temp_dest = dl && !s->place.nproj && !dl->name && !dl->is_param && !dl->const_copy && s->place.base != 0;
    uint8_t mut = temp_dest ? KE_RESERVE : KE_BORROW_MUT;
    switch (rv->kind) {
    case KR_REF:
        if (rv->flags & KRF_NAME) {
            /* The hold is of the optional, the read of the payload. */
            uint32_t n = k && pl ? kp_canon(k, &rv->place) : 0;
            if (n && rv->place.nproj && x->b->projs.items[rv->place.first_proj + rv->place.nproj - 1].kind == KP_OPT_VALUE
                && k->pl.items[n].kind == PK_OPT)
                n = k->pl.items[n].parent;
            eff_emit(x, KE_HOLD, 0, &rv->place, rv->place, n);
        } else {
            eff_place(x, (rv->flags & KRF_MUT) ? mut : KE_BORROW, 0, &rv->place);
        }
        break;
    case KR_DYN:
        eff_place(x, type_grants_mut(c, rv->type) ? mut : KE_BORROW, 0, &rv->place);
        break;
    case KR_SLICE: case KR_VIEW: {
        uint8_t e = type_grants_mut(c, rv->type) ? mut : KE_BORROW;
        if (rv->kind == KR_VIEW && rv->op != KV_OF_ARRAY) {
            /* A view of what the operand views. */
            if (kp_is_view_op(rv->op) && o0p)
                eff_emit(x, e, KEF_DEREF, &o0->place, o0->place, k && o0l ? kp_child_deref(k, kp_canon(k, &o0->place)) : 0);
            break;
        }
        uint32_t n = 0;
        if (k && pl && (n = kp_canon(k, &rv->place))) {
            TypeId t = k->pl.items[n].type;
            if (rv->kind == KR_VIEW)
                n = kp_child(k, n, PK_ELEM, 0, 0, type_elem(c, rv->type));
            else if (kp_ukind(k, t) == TY_ARRAY)
                n = kp_child(k, n, PK_ELEM, 0, 0, type_elem(c, type_underlying(c, t)));
            else
                n = kp_child_deref(k, n);
        }
        eff_emit(x, e, 0, &rv->place, rv->place, n);
        break;
    }
    case KR_DISCRIMINANT:
        eff_place(x, KE_READ, 0, &rv->place);
        break;
    case KR_BUF: {
        if ((rv->op != KB_SLICE && rv->op != KB_STR_BYTES) || !o0p)
            break;
        /* The elements of the List or StringBuilder whose buffer this
         * is, or the bytes of a `str`. */
        KirPlace q = o0->place;
        uint32_t n = k && o0l ? kp_canon(k, &q) : 0;
        if (rv->op == KB_SLICE && q.nproj && x->b->projs.items[q.first_proj + q.nproj - 1].kind == KP_FIELD) {
            q.nproj--;
            if (n)
                n = kp_strip_field(k, n);
        }
        q.type = type_kind(c, rv->type) == TY_SLICE ? type_elem(c, rv->type) : TY_U8;
        if (n)
            n = kp_child(k, n, PK_DATA, 0, 0, q.type);
        eff_emit(x, type_grants_mut(c, rv->type) ? mut : KE_BORROW, KEF_DATA, &o0->place, q, n);
        break;
    }
    case KR_MANAGED:
        /* The `dyn I` held inline by a `shared dyn I` points into the
         * object. */
        if (rv->op == KM_RETYPE && o0 && o0->kind == KO_COPY && type_kind(c, rv->type) == TY_DYN)
            eff_emit(x, type_grants_mut(c, rv->type) ? mut : KE_BORROW, KEF_DEREF,
                     &o0->place, o0->place, k && o0l ? kp_child_deref(k, kp_canon(k, &o0->place)) : 0);
        break;
    default:
        break;
    }
    /* A copy of a value granting mutable access (a mutable view, or an
     * optional or tuple of one) that is kept or passed on lends what it
     * refers to again. */
    for (uint32_t i = 0; i < rv->nops; i++) {
        const KirOperand *o = &x->b->operands.items[rv->first_op + i];
        if (o->kind != KO_COPY || !o->type || !type_grants_mut(c, o->type) || (rv->flags & KRF_ALIAS))
            continue;
        bool kept = rv->kind == KR_USE || rv->kind == KR_AGGREGATE ? type_grants_mut(c, rv->type)
                    : (rv->kind == KR_CALL && i > 0) || rv->kind == KR_DYN_CALL;
        if (!kept)
            continue;
        bool r = eff_refers(c, o->type);
        uint32_t n = k && o->place.base_kind == KB_LOCAL ? kp_canon(k, &o->place) : 0;
        if (n && r)
            n = kp_child_deref(k, n);
        eff_emit(x, rv->kind == KR_CALL || rv->kind == KR_DYN_CALL ? KE_BORROW_MUT : mut,
                 KEF_LEND | (r ? KEF_DEREF : 0), &o->place, o->place, n);
    }
}

void kir_stmt_effects(Compiler *c, const KirBody *b, KPlaces *k, const KirStmt *s, KEffFn f, void *ctx)
{
    EffCx x = { c, b, k, f, ctx };
    switch (s->kind) {
    case KS_ASSIGN:
        eff_operands(&x, s, s->rv.first_op, s->rv.nops);
        eff_rvalue(&x, s);
        eff_place(&x, KE_WRITE, KEF_DEST, &s->place);
        break;
    case KS_DROP:
        eff_place(&x, KE_DROP, 0, &s->place);
        break;
    case KS_FORMAT: case KS_TRACE:
        /* A trace records into the error union it returns. */
        eff_place(&x, s->kind == KS_TRACE ? KE_WRITE : KE_READ, 0, &s->place);
        eff_operands(&x, s, s->first_op, s->nops);
        break;
    case KS_STORAGE_DEAD: case KS_ONCE:
        break;
    default:
        eff_operands(&x, s, s->first_op, s->nops);
        break;
    }
}

