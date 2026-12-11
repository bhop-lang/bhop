/* The places of one KIR body, canonical (DESIGN.md 5.8): an interned
 * trie of the places the body names, in which a local that only stands
 * for another place (an alias) is replaced by that place.
 *
 * A place is a local, then fields, tuple elements, payloads, the elements
 * of an inline array (one place), and three kinds of dereference: what a
 * `&T`, slice, view or `dyn` refers to (BDEREF, borrowed storage), the
 * object of a `shared` handle (ODEREF), and the data a `List`
 * or `str` owns (DATA). Every place has one canonical node (kp_canon).
 *
 * Cost. The nodes are at most the locals and the projections of the
 * distinct raw places, and the alias state is a few words per local. A
 * chain of n aliases is resolved once, in O(n). The nodes and their
 * table are malloc'd and grow in place; the per-local tables are in the
 * caller's scratch arena. kp_release frees what is malloc'd. */
#ifndef BHOPC_KPLACE_H
#define BHOPC_KPLACE_H

#include "kir.h"

enum {
    PK_ROOT, PK_FIELD, PK_TUPLE, PK_PAYLOAD, PK_VFIELD, PK_OPT, PK_ERRV, PK_ERRE, PK_LANE,
    PK_ELEM,                    /* the elements of an inline array, vector or matrix */
    PK_BDEREF,                  /* what a `&T`, slice, view or `dyn` refers to */
    PK_ODEREF,                  /* the object of a `shared` handle */
    PK_DATA,                    /* the elements a `List` or `str` owns */
};

typedef struct KPNode {
    uint32_t parent, a, b;
    TypeId type;
    LocalId root;
    uint8_t kind : 4;
    uint8_t fd : 4;             /* the kind of the first dereference on the path, or 0 */
    bool data : 1;              /* a DATA on the path to it, itself included */
    /* Paths through references have no depth bound (a chain of view
     * structs or `shared` objects is as deep as the code that walks it), so
     * the depth is a full word, which cannot wrap, and no rule walks a
     * path node by node: what a rule needs of the path is cached here,
     * and an ancestor is found by jumps (kp_anc_at) in O(log depth). */
    uint32_t depth;
    uint32_t top;               /* the ancestor just below the root, itself included;
                                   0 for a root */
    uint32_t jump;              /* a skew-binary jump pointer: an ancestor (kp_anc_at) */
    uint32_t lbd;               /* the last BDEREF on the path, itself included, or 0 */
    uint32_t lbo;               /* the last BDEREF or ODEREF on the path, likewise */
    uint32_t fdn;               /* the first dereference on the path (fd) */
} KPNode;

/* What an alias stands for (alias_kind): a reference to a place, a
 * shallow copy for a borrowed parameter (KRF_BORROW) or any other copy,
 * the data of a container, a slice, a view, a `dyn` or a retyped `dyn`
 * of a place. */
enum { KPA_NONE, KPA_REF, KPA_BORROW, KPA_COPY, KPA_DATA, KPA_SLICE, KPA_VIEW, KPA_DYN, KPA_RETYPE };

typedef Vec(uint32_t) KPStack;

/* An open-addressed table of node ids, each stored plus one. */
typedef struct KPTab {
    uint32_t *t, cap, n;
} KPTab;

typedef struct KPlaces {
    Compiler *c;
    const KirBody *b;
    Arena *scratch;
    uint32_t nl;
    Vec(KPNode) pl;             /* [0] unused */
    KPTab ht;                   /* the trie's nodes, interned */
    /* Per local: its root node, the node its value stands for, and the
     * node of what it refers to (kp_ensure); its alias definition, kind
     * and state. */
    uint32_t *root, *bplace, *dplace;
    const KirStmt **adef;
    uint8_t *akind, *cst;
    KPStack cst_stack;
} KPlaces;

/* The places of body b, with the per-local tables in scratch: finds the
 * aliases (their definitions); nodes are made on demand. */
void kp_init(KPlaces *k, Compiler *c, const KirBody *b, Arena *scratch);
/* Frees the nodes and their table (not the scratch arena). */
void kp_release(KPlaces *k);

/* The canonical node of raw place p, or 0 for a module-level variable. */
uint32_t kp_canon(KPlaces *k, const KirPlace *p);
/* The node of local l itself. A parameter passed by pointer, and a
 * literal's environment, stand for what they point at. */
uint32_t kp_root(KPlaces *k, LocalId l);
uint32_t kp_child(KPlaces *k, uint32_t n, uint8_t kind, uint32_t a, uint32_t b, TypeId type);
/* What the value at node n refers to, by its type. */
uint32_t kp_deref_by_type(KPlaces *k, uint32_t n);
/* What node n refers to: of a local, what it stands for (kp_ensure). */
uint32_t kp_child_deref(KPlaces *k, uint32_t n);
/* Node n one projection pj further. */
uint32_t kp_project(KPlaces *k, uint32_t n, const KirProj *pj);
/* Local l's places (bplace, dplace), computed once. */
void kp_ensure(KPlaces *k, LocalId l);
/* The ancestor of node n at depth d, which is at most n's. */
uint32_t kp_anc_at(KPlaces *k, uint32_t n, uint32_t d);
/* The place alias definition d reads. */
const KirPlace *kp_alias_src(KPlaces *k, const KirStmt *d);
/* The place without its last field: the `List` whose buffer field a
 * buffer slice reads. */
uint32_t kp_strip_field(KPlaces *k, uint32_t n);
/* Whether raw place p is in the slot of its base local. */
bool kp_in_own_slot(KPlaces *k, const KirPlace *p);

/* Whether view op op makes a view of what its operand views. */
bool kp_is_view_op(uint8_t op);
/* Of the body's locals and types. */
const KirProj *kp_projs(KPlaces *k, const KirPlace *p);
bool kp_is_temp(KPlaces *k, LocalId l);
bool kp_is_env(KPlaces *k, LocalId l);
bool kp_is_ptr_param(KPlaces *k, LocalId l);
TypeKind kp_ukind(KPlaces *k, TypeId t);
/* Whether a value of type t refers to other storage: a `&T`, slice,
 * view or `dyn` (what it refers to is a BDEREF). */
bool kp_refers(KPlaces *k, TypeId t);
/* The type of the place one projection pj further than a place of
 * (underlying) type t, or 0. */
TypeId kp_proj_type(KPlaces *k, TypeId t, const KirProj *pj);
/* Whether projection pj of a value of type t goes through what the
 * value refers to: a dereference, or an element of a slice, view or
 * `str`. */
bool kp_derefs(KPlaces *k, TypeId t, const KirProj *pj);

/* ---- Effects ------------------------------------------------------------- */

/* What a statement does to a place (kir_stmt_effects). A write of a
 * place (WRITE), a move out of it (MOVE), its destruction (DROP); a
 * borrow of it (BORROW, BORROW_MUT, or RESERVE: a mutable borrow into a
 * temporary, two-phase, whose writing begins where the temporary is
 * used); HOLD: a name (KRF_NAME) of an optional's payload, which keeps
 * the whole optional in place. */
enum { KE_READ, KE_WRITE, KE_MOVE, KE_DROP, KE_BORROW, KE_BORROW_MUT, KE_RESERVE, KE_HOLD };

enum {
    KEF_OP = 1,                 /* an operand of the statement */
    KEF_DEST = 2,               /* the place the statement assigns */
    KEF_DATA = 4,               /* a borrow of the elements a container owns: raw
                                   is the container, raw.type the element type */
    KEF_LEND = 8,               /* a copy of a value granting mutable access that
                                   is kept or passed on: it lends what the value
                                   refers to again (3.1) */
    KEF_DEREF = 16,             /* the effect is on what the value at raw refers
                                   to, not on raw: a view of a view, the `dyn I`
                                   of a `shared dyn I`, a lent view */
};

typedef struct KEffect {
    uint8_t eff, fl;
    uint32_t node;              /* the canonical node, when asked for; 0 for a
                                   module-level variable */
    KirPlace raw;               /* the place as the statement names it */
    const KirPlace *at;         /* the statement's own place raw is from: the
                                   same, but for KEF_DATA the operand */
} KEffect;

static inline bool ke_writes(uint8_t eff)
{
    return eff == KE_WRITE || eff == KE_MOVE || eff == KE_DROP || eff == KE_BORROW_MUT || eff == KE_RESERVE;
}

typedef void (*KEffFn)(void *ctx, const KEffect *e);

/* Each place statement s of body b touches, and how: the one
 * classification code generation, the borrow checker and lowering use.
 * With k (the places of b), each effect carries its canonical node; with
 * none, node is 0. A borrow's mutability is its flag (KRF_MUT) for a
 * reference and its type for the others. O(operands + projections); no
 * allocation but the trie's nodes. */
void kir_stmt_effects(Compiler *c, const KirBody *b, KPlaces *k, const KirStmt *s, KEffFn f, void *ctx);

#endif
