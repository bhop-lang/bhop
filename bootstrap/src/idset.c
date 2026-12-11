/* Persistent sets and maps of small integers: see idset.h. */
#include "idset.h"

#include <stdlib.h>

/* Bit counts without a library call on targets with no popcnt. */
static uint32_t popc64(uint64_t v)
{
    v -= (v >> 1) & 0x5555555555555555ull;
    v = (v & 0x3333333333333333ull) + ((v >> 2) & 0x3333333333333333ull);
    v = (v + (v >> 4)) & 0x0f0f0f0f0f0f0f0full;
    return (uint32_t)((v * 0x0101010101010101ull) >> 56);
}

static int popc(uint32_t m)
{
    m -= (m >> 1) & 0x5555;
    m = (m & 0x3333) + ((m >> 2) & 0x3333);
    m = (m + (m >> 4)) & 0x0f0f;
    return (int)((m + (m >> 8)) & 0x1f);
}

static bool is_last(const PFam *f, int lvl) { return lvl == f->levels - 1; }

static uint32_t index_at(const PFam *f, int lvl, uint32_t slot)
{
    return (slot >> (PT_BITS * (f->levels - 1 - lvl))) & (PT_FAN - 1);
}

static PNode *child(uint64_t e) { return (PNode *)(uintptr_t)e; }
static uint64_t ent(const PNode *n) { return (uint64_t)(uintptr_t)n; }

void pf_init(PFam *f, PPool *p, uint8_t kind, uint32_t universe, const PFam *vals)
{
    uint64_t slots = kind == PF_SET ? ((uint64_t)universe + 63) / 64 : universe;
    uint8_t lv = 1;
    while (lv < PT_MAXLEV && ((uint64_t)1 << (PT_BITS * lv)) < slots)
        lv++;
    f->pool = p;
    f->kind = kind;
    f->levels = lv;
    f->vals = vals;
}

/* ---- Nodes ---------------------------------------------------------------- */

static PNode *node_new(PPool *p, uint8_t cls)
{
    PNode *n = p->free[cls];
    if (n) {
        p->free[cls] = child(n->e[0]);
        n->n = 0;
        n->bm = 0;
    } else {
        n = arena_alloc(p->arena, sizeof(PNode) + (sizeof(uint64_t) << cls));
    }
    n->rc = 1;
    n->cls = cls;
    return n;
}

static void node_free(PPool *p, PNode *n)
{
    n->e[0] = ent(p->free[n->cls]);
    p->free[n->cls] = n;
}

static uint8_t cls_for(int k)
{
    uint8_t c = 0;
    while ((1 << c) < k)
        c++;
    return c;
}

static void release_at(const PFam *f, PNode *n, int lvl);

static void free_node(const PFam *f, PNode *n, int lvl)
{
    int k = popc(n->bm);
    if (!is_last(f, lvl)) {
        for (int i = 0; i < k; i++)
            release_at(f, child(n->e[i]), lvl + 1);
    } else if (f->kind == PF_SETMAP) {
        for (int i = 0; i < k; i++)
            pn_release(f->vals, child(n->e[i]));
    }
    node_free(f->pool, n);
}

static void release_at(const PFam *f, PNode *n, int lvl)
{
    if (n && --n->rc == 0)
        free_node(f, n, lvl);
}

void pn_release(const PFam *f, PNode *n) { release_at(f, n, 0); }

/* n, a reference the caller owns, as a node only it refers to. */
static PNode *uniq(const PFam *f, PNode *n, int lvl)
{
    if (n->rc == 1)
        return n;
    int k = popc(n->bm);
    PNode *m = node_new(f->pool, n->cls);
    m->n = n->n;
    m->bm = n->bm;
    memcpy(m->e, n->e, (size_t)k * sizeof *m->e);
    if (!is_last(f, lvl) || f->kind == PF_SETMAP)
        for (int i = 0; i < k; i++)
            child(m->e[i])->rc++;
    n->rc--;
    return m;
}

/* Inserts entry v at pos of the unique node n; the node, maybe moved. */
static PNode *ins(const PFam *f, PNode *n, int pos, uint16_t bit, uint64_t v)
{
    int k = popc(n->bm);
    if (k == 1 << n->cls) {
        PNode *m = node_new(f->pool, (uint8_t)(n->cls + 1));
        m->n = n->n;
        m->bm = n->bm;
        memcpy(m->e, n->e, (size_t)k * sizeof *m->e);
        node_free(f->pool, n);
        n = m;
    }
    memmove(&n->e[pos + 1], &n->e[pos], (size_t)(k - pos) * sizeof *n->e);
    n->e[pos] = v;
    n->bm |= bit;
    return n;
}

static void del(PNode *n, int pos, uint16_t bit)
{
    int k = popc(n->bm);
    memmove(&n->e[pos], &n->e[pos + 1], (size_t)(k - pos - 1) * sizeof *n->e);
    n->bm &= (uint16_t)~bit;
}

static uint32_t vcount(const PFam *f, uint64_t v)
{
    return f->kind == PF_SET ? popc64(v) : v != 0;
}

/* ---- Access ---------------------------------------------------------------- */

uint64_t pf_get(const PFam *f, const PNode *r, uint32_t slot)
{
    for (int lvl = 0; r; lvl++) {
        uint16_t bit = (uint16_t)(1u << index_at(f, lvl, slot));
        if (!(r->bm & bit))
            return 0;
        uint64_t e = r->e[popc(r->bm & (bit - 1u))];
        if (is_last(f, lvl))
            return e;
        r = child(e);
    }
    return 0;
}

static PNode *put_at(const PFam *f, PNode *n, int lvl, uint32_t slot, uint64_t v)
{
    uint16_t bit = (uint16_t)(1u << index_at(f, lvl, slot));
    if (!n)
        n = node_new(f->pool, 0);
    else
        n = uniq(f, n, lvl);
    int pos = popc(n->bm & (bit - 1u));
    bool has = (n->bm & bit) != 0;
    if (is_last(f, lvl)) {
        uint64_t old = has ? n->e[pos] : 0;
        n->n = n->n - vcount(f, old) + vcount(f, v);
        if (has && v)
            n->e[pos] = v;
        else if (has)
            del(n, pos, bit);
        else if (v)
            n = ins(f, n, pos, bit, v);
        if (f->kind == PF_SETMAP && old)
            pn_release(f->vals, child(old));
    } else {
        PNode *c = has ? child(n->e[pos]) : NULL;
        uint32_t before = c ? c->n : 0;
        PNode *c2 = put_at(f, c, lvl + 1, slot, v);
        n->n = n->n - before + (c2 ? c2->n : 0);
        if (has && c2)
            n->e[pos] = ent(c2);
        else if (has)
            del(n, pos, bit);
        else if (c2)
            n = ins(f, n, pos, bit, ent(c2));
    }
    if (!n->bm) {
        node_free(f->pool, n);
        return NULL;
    }
    return n;
}

bool ps_add(const PFam *f, PNode **r, uint32_t x)
{
    uint64_t w = pf_get(f, *r, x / 64), b = 1ull << (x % 64);
    if (w & b)
        return false;
    *r = put_at(f, *r, 0, x / 64, w | b);
    return true;
}

bool ps_del(const PFam *f, PNode **r, uint32_t x)
{
    uint64_t w = pf_get(f, *r, x / 64), b = 1ull << (x % 64);
    if (!(w & b))
        return false;
    *r = put_at(f, *r, 0, x / 64, w & ~b);
    return true;
}

/* ---- Combining --------------------------------------------------------------- */

static PNode *union_at(const PFam *f, PNode *a, PNode *b, int lvl)
{
    if (a == b || !b) {
        pn_retain(a);
        return a;
    }
    if (!a) {
        pn_retain(b);
        return b;
    }
    uint16_t bm = a->bm | b->bm;
    uint64_t t[PT_FAN];
    int k = 0, ia = 0, ib = 0;
    bool sa = bm == a->bm, sb = bm == b->bm, last = is_last(f, lvl);
    bool refs = !last || f->kind == PF_SETMAP;
    uint32_t n = 0;
    for (uint32_t m = bm; m; m &= m - 1) {
        uint16_t bit = (uint16_t)(m & -m);
        uint64_t ea = (a->bm & bit) ? a->e[ia++] : 0, eb = (b->bm & bit) ? b->e[ib++] : 0, r;
        if (last && f->kind == PF_SET) {
            r = ea | eb;
            n += popc64(r);
        } else if (last && f->kind == PF_MAP) {
            r = ea | eb;
            n++;
        } else if (last) {
            r = ent(union_at(f->vals, child(ea), child(eb), 0));
            n++;
        } else {
            r = ent(union_at(f, child(ea), child(eb), lvl + 1));
            n += child(r)->n;
        }
        sa = sa && r == ea;
        sb = sb && r == eb;
        t[k++] = r;
    }
    if (sa || sb) {
        if (refs)
            for (int i = 0; i < k; i++) {
                if (last)
                    pn_release(f->vals, child(t[i]));
                else
                    release_at(f, child(t[i]), lvl + 1);
            }
        PNode *res = sa ? a : b;
        pn_retain(res);
        return res;
    }
    PNode *res = node_new(f->pool, cls_for(k));
    res->bm = bm;
    res->n = n;
    memcpy(res->e, t, (size_t)k * sizeof *t);
    return res;
}

PNode *pf_union(const PFam *f, PNode *a, PNode *b) { return union_at(f, a, b, 0); }

static bool equal_at(const PFam *f, const PNode *a, const PNode *b, int lvl)
{
    if (a == b)
        return true;
    if (!a || !b || a->n != b->n || a->bm != b->bm)
        return false;
    int k = popc(a->bm);
    for (int i = 0; i < k; i++) {
        if (a->e[i] == b->e[i])
            continue;
        if (is_last(f, lvl)) {
            if (f->kind != PF_SETMAP || !equal_at(f->vals, child(a->e[i]), child(b->e[i]), 0))
                return false;
        } else if (!equal_at(f, child(a->e[i]), child(b->e[i]), lvl + 1)) {
            return false;
        }
    }
    return true;
}

bool pf_equal(const PFam *f, const PNode *a, const PNode *b) { return equal_at(f, a, b, 0); }

/* ---- Iteration ------------------------------------------------------------------- */

PIter pi_start(const PFam *f, const PNode *r)
{
    PIter it;
    it.f = f;
    it.d = r ? 0 : -1;
    it.nd[0] = r;
    it.pre[0] = 0;
    it.rest[0] = r ? r->bm : 0;
    it.once = true;
    it.wbase = 0;
    it.w = 0;
    return it;
}

bool pi_slot(PIter *it, uint32_t *slot, uint64_t *v)
{
    while (it->d >= 0) {
        int d = it->d;
        if (!it->rest[d]) {
            it->d--;
            continue;
        }
        const PNode *n = it->nd[d];
        uint32_t i = (uint32_t)__builtin_ctz(it->rest[d]);
        uint16_t bit = (uint16_t)(1u << i);
        it->rest[d] &= (uint16_t)~bit;
        uint64_t e = n->e[popc(n->bm & (bit - 1u))];
        uint32_t s = it->pre[d] << PT_BITS | i;
        if (is_last(it->f, d)) {
            *slot = s;
            *v = e;
            return true;
        }
        const PNode *c = child(e);
        it->nd[d + 1] = c;
        it->rest[d + 1] = c->bm;
        it->pre[d + 1] = s;
        it->d = d + 1;
    }
    return false;
}

/* ---- Collections ------------------------------------------------------------------ */

