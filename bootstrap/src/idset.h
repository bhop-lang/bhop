/* Persistent sets and maps of small integers for the dataflow analyses on
 * KIR (DESIGN.md 5.3, 5.8).
 *
 * A set or map is a radix trie of fixed depth over its integers, 16 ways
 * at each level, whose nodes are reference counted and never changed once
 * shared: changing one copies the nodes on the path to the change, and the
 * rest is shared with the original. So the states of an analysis at many
 * points of a body cost memory for what differs between them, and the
 * operations that combine or compare two of them skip what they share.
 *
 * The last level of a set holds 64-bit words of elements; that of a map
 * holds its values (nonzero; zero means absent). A map of sets (PF_SETMAP)
 * holds references to sets of another family. Nodes come from a PPool,
 * which recycles them within one arena, so an analysis needs memory only
 * for the states it keeps.
 *
 * Ownership: a function that returns a PNode * returns a new reference;
 * one that takes a PNode ** consumes and replaces the reference there;
 * the others borrow. */
#ifndef BHOPC_IDSET_H
#define BHOPC_IDSET_H

#include "base.h"

enum { PT_BITS = 4, PT_FAN = 16, PT_MAXLEV = 8 };

typedef struct PNode {
    uint32_t rc;
    uint32_t n;                 /* elements (a set) or entries (a map) below */
    uint16_t bm;                /* the children or slots present */
    uint8_t cls;                /* room for 1 << cls of them */
    uint64_t e[];               /* children (PNode *), or slot values */
} PNode;

typedef struct PPool {
    Arena *arena;
    PNode *free[5];             /* free nodes, by cls */
} PPool;

enum { PF_SET, PF_MAP, PF_SETMAP };

/* A family of tries with one shape: their integers are below the universe
 * given to pf_init. */
typedef struct PFam {
    PPool *pool;
    uint8_t kind;
    uint8_t levels;
    const struct PFam *vals;    /* PF_SETMAP: the family of the values */
} PFam;

void pf_init(PFam *f, PPool *p, uint8_t kind, uint32_t universe, const PFam *vals);

static inline void pn_retain(PNode *n)
{
    if (n)
        n->rc++;
}

void pn_release(const PFam *f, PNode *n);

/* The number of elements of a set, or of entries of a map. */
static inline uint32_t pf_size(const PNode *r) { return r ? r->n : 0; }

/* The value at slot (a map's key, or a set's word index), 0 if none. */
uint64_t pf_get(const PFam *f, const PNode *r, uint32_t slot);

static inline bool ps_has(const PFam *f, const PNode *r, uint32_t x)
{
    return (pf_get(f, r, x / 64) >> (x % 64)) & 1;
}

/* Whether that changed the set. */
bool ps_add(const PFam *f, PNode **r, uint32_t x);
bool ps_del(const PFam *f, PNode **r, uint32_t x);

/* a | b: the union of two sets; of two maps, with the values of keys in
 * both combined (their union for a PF_SETMAP, bitwise or for a PF_MAP).
 * It is a itself (or b) when that is the result. */
PNode *pf_union(const PFam *f, PNode *a, PNode *b);

bool pf_equal(const PFam *f, const PNode *a, const PNode *b);

/* Iteration in ascending order. The trie must not change meanwhile. */
typedef struct PIter {
    const PFam *f;
    const PNode *nd[PT_MAXLEV];
    uint32_t pre[PT_MAXLEV];
    uint16_t rest[PT_MAXLEV];
    int d;
    bool once;
    uint32_t wbase;
    uint64_t w;
} PIter;

PIter pi_start(const PFam *f, const PNode *r);
/* The next slot and its value. */
bool pi_slot(PIter *it, uint32_t *slot, uint64_t *v);

static inline bool pi_elem(PIter *it, uint32_t *x)
{
    while (!it->w) {
        uint32_t s;
        uint64_t v;
        if (!pi_slot(it, &s, &v))
            return false;
        it->w = v;
        it->wbase = s * 64;
    }
    *x = it->wbase + (uint32_t)__builtin_ctzll(it->w);
    it->w &= it->w - 1;
    return true;
}

/* for each element x of set r, ascending; break and continue work. */
#define PS_EACH(x, f, r)                                                              \
    for (PIter x##_it = pi_start((f), (r)); x##_it.once; x##_it.once = false)        \
        for (uint32_t x = 0; pi_elem(&x##_it, &x);)

#endif
