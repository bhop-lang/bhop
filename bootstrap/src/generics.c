/* Generics (spec 8.2-8.5): instantiating generic types, substituting type
 * arguments, and conformance of types to constraints. The checker infers
 * type arguments (check.c, check_expr.c); this file answers what a type
 * argument makes of a type, and whether a type satisfies an interface.
 * See bootstrap/DESIGN.md section 4.9. */
#include "program.h"
#include "incr.h"
#include "lower.h"

#include <stdlib.h>

#include <string.h>

typedef Vec(uint32_t) U32Vec;

/* ---- Substitution -------------------------------------------------------------- */

typedef struct Subst {
    DeclId owner;
    const TypeId *args;
    uint32_t n;
} Subst;

static TypeId subst(Compiler *c, TypeId t, const Subst *s, int depth);

static TypeId subst_list(Compiler *c, TypeId t, const Subst *s, int depth)
{
    uint32_t n = type_list_len(c, t);
    TypeId buf[32];
    TypeId *out = n <= 32 ? buf : arena_alloc(&c->arena, n * sizeof *out);
    bool changed = false;
    for (uint32_t i = 0; i < n; i++) {
        TypeId e = type_list(c, t)[i];
        /* A function type's list holds parameter modes at even positions
         * after the result: they are not types. */
        out[i] = type_kind(c, t) == TY_FN && i > 0 && i % 2 == 0 ? e : subst(c, e, s, depth + 1);
        changed |= out[i] != e;
    }
    if (!changed)
        return t;
    const Type *ty = type_get(c, t);
    return type_rebuild(c, t, ty->a, ty->n, out, n);
}

static TypeId subst_nominal(Compiler *c, TypeId t, const Subst *s, int depth)
{
    DeclId d = type_decl(c, t);
    Decl *dp = decl_get(c, d);
    DeclId g = dp->generic;
    const TypeId *targs = dp->targs;
    if (!g) {
        if (!dp->ntparams)
            return t;
        g = d;                      /* the generic's own type */
        targs = NULL;
    }
    uint32_t n = decl_get(c, g)->ntparams;
    TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
    bool changed = false;
    for (uint32_t i = 0; i < n; i++) {
        TypeId a = targs ? targs[i] : type_param(c, g, i);
        args[i] = subst(c, a, s, depth + 1);
        changed |= args[i] != a;
    }
    return changed ? instantiate_type(c, g, args) : t;
}

static TypeId subst(Compiler *c, TypeId t, const Subst *s, int depth)
{
    if (depth > 200)
        return t;
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_PARAM:
        return ty->a == s->owner && ty->n < s->n ? s->args[ty->n] : t;
    case TY_ARRAY: {
        TypeId e = subst(c, ty->a, s, depth + 1);
        if (ty->flags & TYF_PLEN)
            return type_array_plen(c, e, subst(c, (TypeId)type_get(c, t)->n, s, depth + 1));
        return e == ty->a ? t : type_array(c, e, ty->n);
    }
    case TY_VECTOR:
        if (ty->flags & TYF_PLEN) {
            TypeId e = subst(c, ty->a, s, depth + 1);
            return type_vector_plen(c, e, subst(c, (TypeId)type_get(c, t)->n, s, depth + 1));
        }
        /* fall through */
    case TY_MATRIX:
        if (ty->kind == TY_MATRIX && (ty->flags & TYF_PLEN)) {
            TypeId e = subst(c, ty->a, s, depth + 1);
            TypeId dims = subst(c, (TypeId)type_get(c, t)->n, s, depth + 1);
            return type_matrix_plen(c, e, type_list(c, dims)[0], type_list(c, dims)[1]);
        }
        /* fall through */
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_PTR:
    case TY_TILE: case TY_COMPLEX: case TY_DYN: case TY_ONCE_FN: case TY_SHARED: {
        TypeId e = subst(c, ty->a, s, depth + 1);
        ty = type_get(c, t);
        return e == ty->a ? t : type_rebuild(c, t, e, ty->n, NULL, 0);
    }
    case TY_ERRUNION: {
        TypeId v = subst(c, ty->a, s, depth + 1);
        TypeId e = subst(c, (TypeId)type_get(c, t)->n, s, depth + 1);
        return type_errunion(c, v, e);
    }
    case TY_FN: case TY_TUPLE: case TY_TARGS: case TY_IFACE: case TY_CLOSARG:
        return subst_list(c, t, s, depth);
    case TY_CEXPR:
        return cexpr_fold(c, subst_list(c, t, s, depth));
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT:
        return subst_nominal(c, t, s, depth);
    case TY_PAYLOAD: {
        TypeId et = type_nominal(c, TY_ENUM, ty->a);
        uint32_t v = (uint32_t)ty->n;
        TypeId ne = subst_nominal(c, et, s, depth);
        return ne == et ? t : type_payload(c, type_decl(c, ne), v);
    }
    default:
        return t;
    }
}

TypeId type_subst(Compiler *c, TypeId t, DeclId owner, const TypeId *args, uint32_t n)
{
    if (!n)
        return t;
    Subst s = { owner, args, n };
    return subst(c, t, &s, 0);
}

static bool open_rec(Compiler *c, TypeId t, int depth);

/* open_rec, once per type: types are immutable, and shared parts would
 * otherwise be walked once per path to them. */
static bool open_memo(Compiler *c, TypeId t, int depth)
{
    TypeStore *ts = c->types;
    if (t < ts->open_memo.len && ts->open_memo.items[t])
        return ts->open_memo.items[t] == 2;
    bool r = open_rec(c, t, depth);
    if (depth > 200)
        return r;                   /* cut off, not known */
    while (ts->open_memo.len <= t)
        vec_push(&c->arena, &ts->open_memo, 0);
    ts->open_memo.items[t] = r ? 2 : 1;
    return r;
}

static bool open_rec(Compiler *c, TypeId t, int depth)
{
    if (depth > 200)
        return false;
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_PARAM: case TY_VAR:
        return true;
    case TY_ARRAY:
    case TY_VECTOR:
    case TY_MATRIX:
        return ((ty->flags & TYF_PLEN) && open_memo(c, (TypeId)ty->n, depth + 1)) || open_memo(c, ty->a, depth + 1);
    case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_RANGE: case TY_BUF: case TY_PTR:
    case TY_TILE: case TY_COMPLEX: case TY_DYN: case TY_ONCE_FN: case TY_SHARED:
        return open_memo(c, ty->a, depth + 1);
    case TY_ERRUNION:
        return open_memo(c, ty->a, depth + 1) || open_memo(c, (TypeId)ty->n, depth + 1);
    case TY_TUPLE: case TY_FN: case TY_TARGS: case TY_IFACE: case TY_CLOSARG: case TY_CEXPR:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (open_memo(c, type_list(c, t)[i], depth + 1))
                return true;
        return false;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_PAYLOAD: case TY_DISTINCT: {
        const Decl *d = decl_get(c, ty->a);
        if (!d->generic)
            return d->ntparams > 0;
        for (uint32_t i = 0; i < decl_get(c, d->generic)->ntparams; i++)
            if (open_memo(c, d->targs[i], depth + 1))
                return true;
        return false;
    }
    default:
        return false;
    }
}

bool type_is_open(Compiler *c, TypeId t)
{
    return open_memo(c, t, 0);
}

/* ---- The instance graph (8.4) ------------------------------------------------------ */

static uint32_t inode(Compiler *c, uint32_t key)
{
    InstGraph *g = &c->prog->igraph;
    uint32_t v;
    if (u32map_get(&g->node_of, key, &v))
        return v;
    v = g->bits.len;
    vec_push(&c->arena, &g->bits, 0);
    u32map_put(&c->arena, &g->node_of, key, v);
    return v;
}

uint32_t inst_fn_node(Compiler *c, uint32_t inst)
{
    return inode(c, (inst + 1) * 2);
}

uint32_t inst_type_node(Compiler *c, DeclId d)
{
    return inode(c, d * 2 + 1);
}

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

/* Adds key + 1 to an open-addressing set of n entries in *cap slots;
 * false if it was there. */
static bool u64set_add(Compiler *c, uint64_t **slots, uint32_t *cap, uint32_t n, uint64_t key)
{
    if ((n + 1) * 2 > *cap) {
        uint32_t nc = *cap ? *cap * 2 : 256;
        uint64_t *ns = arena_alloc(&c->arena, nc * sizeof *ns);
        for (uint32_t i = 0; i < *cap; i++) {
            uint64_t x = (*slots)[i];
            if (!x)
                continue;
            uint32_t h = (uint32_t)mix64(x - 1) & (nc - 1);
            while (ns[h])
                h = (h + 1) & (nc - 1);
            ns[h] = x;
        }
        *slots = ns;
        *cap = nc;
    }
    uint32_t h = (uint32_t)mix64(key) & (*cap - 1);
    while ((*slots)[h]) {
        if ((*slots)[h] == key + 1)
            return false;
        h = (h + 1) & (*cap - 1);
    }
    (*slots)[h] = key + 1;
    return true;
}

void inst_edge(Compiler *c, uint32_t from, uint32_t to)
{
    InstGraph *g = &c->prog->igraph;
    uint64_t key = (uint64_t)from << 32 | to;
    if (from != to && u64set_add(c, &g->eset, &g->eslots, g->edges.len, key))
        vec_push(&c->arena, &g->edges, key);
}

void inst_root(Compiler *c, uint32_t file, NodeId at, uint32_t node)
{
    InstGraph *g = &c->prog->igraph;
    /* Roots are few per position: the set holds (position, node) pairs
     * by hash, and a collision only keeps a duplicate, which the report
     * merges. */
    uint64_t key = mix64((uint64_t)file << 32 | at) ^ node;
    if (key == UINT64_MAX)
        key = 0;
    if (u64set_add(c, &g->rset, &g->rslots, g->roots.len, key))
        vec_push(&c->arena, &g->roots, ((InstRoot){ file, at, node }));
}

static void root_walk(Compiler *c, uint32_t file, NodeId at, TypeId t, int depth)
{
    if (!t || depth > TYPE_MAX_DEPTH)
        return;
    const Type *ty = type_get(c, t);
    switch ((TypeKind)ty->kind) {
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: case TY_PAYLOAD: {
        DeclId d = ty->a;
        const Decl *dp = decl_get(c, d);
        if (!dp->generic)
            return;
        if (!type_is_open(c, t))
            inst_root(c, file, at, inst_type_node(c, d));
        uint32_t n = decl_get(c, dp->generic)->ntparams;
        for (uint32_t i = 0; i < n; i++)
            root_walk(c, file, at, decl_get(c, d)->targs[i], depth + 1);
        return;
    }
    case TY_ARRAY: case TY_SLICE: case TY_VIEW: case TY_BORROW: case TY_OPTIONAL: case TY_BUF: case TY_PTR:
    case TY_RANGE: case TY_VECTOR: case TY_MATRIX: case TY_TILE: case TY_COMPLEX: case TY_ONCE_FN: case TY_SHARED: case TY_DYN:
        root_walk(c, file, at, ty->a, depth + 1);
        return;
    case TY_ERRUNION:
        root_walk(c, file, at, ty->a, depth + 1);
        root_walk(c, file, at, (TypeId)type_get(c, t)->n, depth + 1);
        return;
    case TY_FN: case TY_EXTFN: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t k = 0; k < n; k += k ? 2 : 1)
            root_walk(c, file, at, type_list(c, t)[k], depth + 1);
        return;
    }
    case TY_TUPLE: case TY_IFACE: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t k = 0; k < n; k++)
            root_walk(c, file, at, type_list(c, t)[k], depth + 1);
        return;
    }
    default:
        return;
    }
}

void inst_root_type(Compiler *c, uint32_t file, NodeId at, TypeId t)
{
    /* A type larger than the limit is an error where it is written; the
     * walk is bounded by the type's size. */
    if (t == TY_ERROR || type_parts(c, t) > TYPE_MAX_PARTS || type_depth(c, t) > TYPE_MAX_DEPTH)
        return;
    uint32_t roots = c->prog->igraph.roots.len;
    root_walk(c, file, at, t, 0);
    /* The build cache replays a unit's uses (incr.h): a generic type's
     * as a seed of the type. */
    if (c->cur_unit)
        for (uint32_t i = roots; i < c->prog->igraph.roots.len; i++) {
            InstRoot r = c->prog->igraph.roots.items[i];
            DeclId d = r.node < c->prog->igraph.node_decl.len ? c->prog->igraph.node_decl.items[r.node] : 0;
            if (d)
                incr_note_seed(c, decl_get(c, d)->generic, decl_get(c, d)->targs,
                               decl_get(c, decl_get(c, d)->generic)->ntparams, r.file, r.at);
        }
}

void inst_mark(Compiler *c, uint32_t node, uint8_t bits)
{
    c->prog->igraph.bits.items[node] |= bits;
    if (bits & IB_MANY)
        c->prog->igraph.many = true;
}

uint8_t inst_limit_bits(Compiler *c, const TypeId *args, uint32_t n)
{
    uint8_t b = 0;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t d = type_depth(c, args[i]);
        if (d > 32)
            b |= IB_TOO_LARGE;
        if (d > TYPE_MAX_DEPTH)
            b |= IB_DEEP;
        if (type_parts(c, args[i]) > TYPE_MAX_PARTS)
            b |= IB_COMPLEX;
    }
    return b;
}

/* ---- Instantiating generic types --------------------------------------------------- */

static TypeId instantiate(Compiler *c, DeclId g, const TypeId *args);

/* An instantiation of generic type g; once the outermost is made, with
 * its fields' indirection and cycles known (program_mark_instances). */
TypeId instantiate_type(Compiler *c, DeclId g, const TypeId *args)
{
    c->prog->inst_depth++;
    TypeId t = instantiate(c, g, args);
    if (!--c->prog->inst_depth)
        program_mark_instances(c);
    return t;
}

/* The most closed instances of generic types this compiler makes: beyond
 * them, `too-many-instances` (8.4). */
enum { INST_MAX_TYPES = 100000 };

/* The fields, variants or underlying type of instance id of generic g,
 * substituted, or of TY_ERROR when `errors`: an instance beyond a limit
 * (8.4), or one made while g's own fields are resolved, which is filled
 * again once they are (instantiate_pending). An instance's fields are
 * contiguous. */
static void inst_fill(Compiler *c, DeclId id, bool errors)
{
    Program *p = c->prog;
    DeclId g = decl_get(c, id)->generic;
    const TypeId *args = decl_get(c, id)->targs;
    uint32_t n = decl_get(c, g)->ntparams;
    InstGraph *ig = &p->igraph;
    bool open = false;
    for (uint32_t i = 0; i < n && !open; i++)
        open = type_is_open(c, args[i]);
    /* The instances its fields make are its own (8.4); an open instance
     * is in no walk. */
    uint32_t saved = ig->cur;
    uint32_t node = open ? 0 : inst_type_node(c, id);
    ig->cur = open ? 0 : node + 1;
    decl_get(c, id)->shallow = errors && !decl_get(c, id)->beyond;
    vec_push(&c->arena, &ig->filling, g);
    uint32_t deep = c->deep_types, complex = c->complex_types;
    const Decl *gp = decl_get(c, g);
    uint32_t nf = 0;
    if (gp->kind == DK_ENUM) {
        for (uint32_t v = 0; v < gp->count; v++)
            nf += decl_variant(c, g, v)->field_count;
    } else if (gp->kind != DK_DISTINCT) {
        nf = gp->count;
    }
    /* Substitute first: that may instantiate other types, which append
     * fields, and an instantiation's fields must be contiguous. */
    TypeId *ftypes = arena_alloc(&c->arena, (nf + 1) * sizeof *ftypes);
    uint32_t fi = 0;
    if (gp->kind == DK_DISTINCT) {
        /* A generic distinct type (3.3): its underlying type, substituted. */
        TypeId base = errors ? TY_ERROR : type_subst(c, gp->base, g, args, n);
        decl_get(c, id)->base = base;
    } else if (gp->kind == DK_ENUM) {
        for (uint32_t v = 0; v < decl_get(c, g)->count; v++) {
            Variant var = *decl_variant(c, g, v);
            for (uint32_t f = 0; f < var.field_count; f++)
                ftypes[fi++] = errors ? TY_ERROR
                                      : type_subst(c, p->fields.items[var.first_field + f].type, g, args, n);
        }
        uint32_t first = p->variants.len;
        fi = 0;
        for (uint32_t v = 0; v < decl_get(c, g)->count; v++) {
            Variant var = *decl_variant(c, g, v);
            uint32_t ff = p->fields.len;
            for (uint32_t f = 0; f < var.field_count; f++) {
                Field fd = p->fields.items[var.first_field + f];
                fd.origin = var.first_field + f + 1;
                fd.type = ftypes[fi++];
                vec_push(&c->arena, &p->fields, fd);
            }
            var.first_field = ff;
            vec_push(&c->arena, &p->variants, var);
        }
        decl_get(c, id)->first = first;
    } else {
        uint32_t gfirst = decl_get(c, g)->first;
        for (uint32_t f = 0; f < nf; f++)
            ftypes[f] = errors ? TY_ERROR : type_subst(c, p->fields.items[gfirst + f].type, g, args, n);
        uint32_t first = p->fields.len;
        for (uint32_t f = 0; f < nf; f++) {
            Field fd = p->fields.items[gfirst + f];
            fd.origin = gfirst + f + 1;
            fd.type = ftypes[f];
            vec_push(&c->arena, &p->fields, fd);
        }
        decl_get(c, id)->first = first;
    }
    /* A type deeper than 64 or larger than 4,096 that its fields need
     * (8.4). */
    if (!open && c->deep_types != deep)
        inst_mark(c, node, IB_DEEP);
    if (!open && c->complex_types != complex)
        inst_mark(c, node, IB_COMPLEX);
    ig->filling.len--;
    ig->cur = saved;
}

/* Makes the fields of instance id, made without them (instantiate). */
static void inst_expand(Compiler *c, DeclId id)
{
    Program *p = c->prog;
    p->inst_depth++;
    inst_fill(c, id, false);
    p->inst_depth--;
    /* Its fields' indirection and cycles, again (program_mark_instances). */
    if (p->cycles_done > id)
        p->cycles_done = id;
}

static TypeId instantiate(Compiler *c, DeclId g, const TypeId *args)
{
    Program *p = c->prog;
    program_resolve_generic(c, g);
    Decl *gp = decl_get(c, g);
    uint32_t n = gp->ntparams;
    bool own = true;
    for (uint32_t i = 0; i < n && own; i++)
        own = args[i] == type_param(c, g, i);
    if (own)
        return gp->type;
    for (uint32_t i = 0; i < n; i++)
        if (args[i] == TY_ERROR)
            return TY_ERROR;
    /* The build cache replays the instantiations a unit made (incr.h). */
    if (c->cur_unit)
        incr_note_tinst(c, g, args, n);
    InstGraph *ig = &p->igraph;
    bool open = false;
    for (uint32_t i = 0; i < n && !open; i++)
        open = type_is_open(c, args[i]);
    /* The key: the arguments after the generic's own type, interned. */
    TypeId *key = arena_alloc(&c->arena, (n + 1) * sizeof *key);
    key[0] = gp->type;
    memcpy(key + 1, args, n * sizeof *args);
    TypeId k = type_targs(c, key, n + 1);
    uint32_t found;
    if (u32map_get(&p->instances, k, &found)) {
        if (!open && ig->cur)
            inst_edge(c, ig->cur - 1, inst_type_node(c, found));
        /* An open instance made in the fields of an instance of its own
         * generic is made in full where a type names it. */
        if (decl_get(c, found)->shallow && !ig->filling.len && decl_get(c, g)->state == DS_RESOLVED)
            inst_expand(c, found);
        return decl_get(c, found)->type;
    }
    /* Beyond a limit (8.4): the type arguments deeper than 32, or a
     * type that it needs, itself included, deeper than 64 or larger than
     * 4,096. A closed instance is made without its fields, the end of the
     * walk on its path, and reported at the uses that lead to it; an open
     * one is made by no instance, and is not checked (inst_fill). */
    uint8_t bits = inst_limit_bits(c, args, n);
    uint32_t parts = 1, depth = 0;
    for (uint32_t i = 0; i < n; i++) {
        parts += type_parts(c, args[i]);
        if (type_depth(c, args[i]) > depth)
            depth = type_depth(c, args[i]);
    }
    if (parts > TYPE_MAX_PARTS)
        bits |= IB_COMPLEX;
    if (depth + 1 > TYPE_MAX_DEPTH)
        bits |= IB_DEEP;
    if (open && bits)
        return TY_ERROR;
    if (!open && !bits && ig->ntypes >= INST_MAX_TYPES)
        bits = IB_MANY;
    TypeId *copy = arena_alloc(&c->arena, (n + 1) * sizeof *copy);
    memcpy(copy, args, n * sizeof *args);
    /* Register the instance before its fields, so that a field that
     * names the same instantiation finds it. */
    Decl nd = *decl_get(c, g);
    nd.generic = g;
    nd.targs = copy;
    nd.tparams = NULL;
    nd.ntparams = 0;
    nd.nprefix = 0;
    nd.state = DS_RESOLVED;
    vec_push(&c->arena, &p->decls, nd);
    DeclId id = p->decls.len - 1;
    TypeKind tk = gp->kind == DK_ENUM ? TY_ENUM : gp->kind == DK_UNION ? TY_UNION
                  : gp->kind == DK_DISTINCT ? TY_DISTINCT : TY_STRUCT;
    decl_get(c, id)->type = type_nominal(c, tk, id);
    u32map_put(&c->arena, &p->instances, k, id);
    if (!open) {
        uint32_t node = inst_type_node(c, id);
        while (ig->node_decl.len <= node)
            vec_push(&c->arena, &ig->node_decl, 0);
        ig->node_decl.items[node] = id;
        ig->ntypes++;
        if (ig->cur)
            inst_edge(c, ig->cur - 1, node);
        if (bits) {
            inst_mark(c, node, bits);
            decl_get(c, id)->beyond = true;
        }
    }
    bool growing = false;
    for (uint32_t i = 0; open && i < ig->filling.len && !growing; i++)
        growing = ig->filling.items[i] == g;
    if (bits) {
        inst_fill(c, id, true);
    } else if (growing) {
        /* An open instance in the fields of an instance of its own
         * generic, as `Chain[(A, A)]` in those of `Chain[(A, A)]`:
         * generic code that names no more of them needs no more, and the
         * instances of a growing type would be without end (8.4). Made
         * in full where a type names it (inst_expand). */
        inst_fill(c, id, true);
    } else if (decl_get(c, g)->state != DS_RESOLVED) {
        /* Its fields are being resolved: a generic type that contains an
         * instantiation of itself, or of a type that contains one. */
        inst_fill(c, id, true);
        vec_push(&c->arena, &p->inst_pending, id);
    } else {
        inst_fill(c, id, false);
    }
    return decl_get(c, id)->type;
}

void instantiate_pending(Compiler *c)
{
    Program *p = c->prog;
    if (p->igraph.pending_busy)
        return;
    p->igraph.pending_busy = true;
    bool again = true;
    while (again) {
        again = false;
        for (uint32_t i = 0; i < p->inst_pending.len; i++) {
            DeclId id = p->inst_pending.items[i];
            if (decl_get(c, decl_get(c, id)->generic)->state != DS_RESOLVED)
                continue;
            p->inst_pending.items[i--] = p->inst_pending.items[--p->inst_pending.len];
            if (decl_get(c, id)->shallow)
                inst_expand(c, id);
            again = true;
        }
    }
    p->igraph.pending_busy = false;
    if (!p->inst_depth)
        program_mark_instances(c);
}

/* ---- Interfaces and conformance ------------------------------------------------------ */

static const char *const pred_names[PI_COUNT] = {
    "Eq", "Ord", "Hash", "Clone", "Format", "Encode", "Decode",
    "Storable", "Plain", "Send", "Number", "Integer", "Float",
    "Iterator", "Index", "IndexMut", "Cancel",
    "Len", "Contains", "SplitAt", "SplitAtMut",
};

const char *predeclared_interface_name(uint32_t pi)
{
    return pi < PI_COUNT ? pred_names[pi] : "?";
}

/* ---- Interface include sets (8.1) --------------------------------------------------- */

/* What bhopc knows of one interface type (generics.c): its direct
 * includes, with its arguments substituted, always; and, made on first
 * use, its include set (itself and every interface it includes, directly
 * or not), its own methods in declaration order, and which member first
 * declares each method name. Each is computed once per TypeId, so a
 * question about includes costs a lookup, however the includes are
 * shared (a diamond is walked once, not once per path). */
typedef struct IfaceInfo {
    TypeId iface;
    uint32_t ndirect;
    TypeId *direct;
    uint32_t unit;          /* the build cache's unit that last read it, + 1 */
    bool closed;
    uint32_t n;             /* members, in DFS preorder; [0] is iface */
    TypeId *members;
    uint32_t *parent;       /* [i]: the member that includes members[i] on the DFS tree */
    uint32_t *inc_index;    /* [i]: its index among the parent's direct includes */
    uint32_t *post;         /* member indexes in postorder: includes first */
    U32Map index;           /* member TypeId -> index + 1 */
    uint32_t npred;
    uint32_t *preds;        /* indexes of the predeclared members, in preorder */
    bool own_done;
    uint32_t nown;
    Sym *own;               /* own methods, in declaration order */
    U32Map own_pos;         /* own method name -> its position + 1 */
    /* Which interface first declares a method name: the interface itself
     * or one of its includes, depth first in the order listed (declarer);
     * and why it cannot be a `dyn` type (dyn_incompatible). Under the
     * build cache, each unit recomputes them, reading what they rest on. */
    uint32_t names_unit;
    U32Map declarer;        /* name -> DECL_OWN, DECL_NONE or a direct include's index */
    U32Map declaring;       /* name -> the interface that declares it, when found */
    /* A property that holds when some interface of the include set has
     * it on its own (iface_any: WHY_DYN, why it cannot be a `dyn` type),
     * with the reason. */
    uint32_t why_unit[1];
    uint8_t why_state[1];   /* 0 unknown, 1 no, 2 yes (why) */
    const char *why[1];
} IfaceInfo;

enum { WHY_DYN };

static const uint32_t DECL_NONE = UINT32_MAX;
static const uint32_t DECL_OWN = UINT32_MAX - 1;

static IfaceInfo *iface_info(Compiler *c, TypeId iface)
{
    Program *p = c->prog;
    uint32_t ix;
    if (u32map_get(&p->iface_memo, iface, &ix))
        return p->iface_infos.items[ix - 1];
    IfaceInfo *in = arena_alloc(&c->arena, sizeof *in);
    in->iface = iface;
    const Type *t = type_get(c, iface);
    if (t->flags & TYF_PRED) {
        /* Ord includes Eq; Plain and Decode include Storable (8.8), and
         * Plain includes Clone, since every plain type has `clone` (8.5);
         * Number includes Plain and Eq; Integer and Float include Number and Ord (8.5);
         * IndexMut includes Index. */
        PredIface pi = (PredIface)t->n;
        PredIface inc[3];
        uint32_t ni = 0;
        if (pi == PI_ORD)
            inc[ni++] = PI_EQ;
        else if (pi == PI_PLAIN || pi == PI_DECODE || pi == PI_SEND) {
            inc[ni++] = PI_STORABLE;
            if (pi == PI_PLAIN) {
                inc[ni++] = PI_CLONE;
                inc[ni++] = PI_SEND;
            }
        }
        else if (pi == PI_NUMBER) {
            inc[ni++] = PI_PLAIN;
            inc[ni++] = PI_EQ;
        } else if (pi == PI_INTEGER || pi == PI_FLOAT) {
            inc[ni++] = PI_NUMBER;
            inc[ni++] = PI_ORD;
        } else if (pi == PI_INDEX_MUT)
            inc[ni++] = PI_INDEX;
        in->direct = arena_alloc(&c->arena, (ni + 1) * sizeof *in->direct);
        for (uint32_t i = 0; i < ni; i++)
            in->direct[i] = type_iface(c, 0, inc[i], type_list(c, iface),
                                       inc[i] == PI_INDEX ? type_list_len(c, iface) : 0);
        in->ndirect = ni;
    } else {
        program_resolve_decl(c, t->a);
        Decl *d = decl_get(c, t->a);
        /* An interface on an include cycle includes nothing more
         * (check_include_cycles reported it). */
        uint32_t ni = d->recursive ? 0 : d->nincludes;
        in->direct = arena_alloc(&c->arena, (ni + 1) * sizeof *in->direct);
        for (uint32_t i = 0; i < ni; i++) {
            d = decl_get(c, type_get(c, iface)->a);
            in->direct[i] = type_subst(c, d->includes[i], type_get(c, iface)->a, type_list(c, iface),
                                       type_list_len(c, iface));
        }
        in->ndirect = ni;
    }
    vec_push(&c->arena, &p->iface_infos, in);
    u32map_put(&c->arena, &p->iface_memo, iface, p->iface_infos.len);
    return in;
}

/* The include set of in (IfaceInfo), by a depth-first walk with an
 * explicit stack that visits each member once. A walk deeper than there
 * are declarations has met a cycle of generic interfaces whose arguments
 * grow, which check_include_cycles reports: it stops there. With the
 * build cache, a unit that reads a set made in another reads the
 * interfaces it rests on (incr_touch). */
static IfaceInfo *iface_closure(Compiler *c, TypeId iface)
{
    IfaceInfo *in = iface_info(c, iface);
    if (in->closed) {
        if (c->cur_unit && in->unit != c->cur_unit + 1) {
            for (uint32_t i = 0; i < in->n; i++)
                if (!(type_get(c, in->members[i])->flags & TYF_PRED))
                    decl_get(c, type_get(c, in->members[i])->a);
            in->unit = c->cur_unit + 1;
        }
        return in;
    }
    Vec(TypeId) members = { 0 };
    U32Vec parent = { 0 }, inc_index = { 0 }, post = { 0 }, preds = { 0 };
    Vec(uint8_t) open = { 0 };
    struct Frame { uint32_t m, k; };
    Vec(struct Frame) stack = { 0 };
    U32Map index = { 0 };
    uint32_t limit = c->prog->decls.len + 2;
    vec_push(&c->arena, &members, iface);
    vec_push(&c->arena, &parent, 0);
    vec_push(&c->arena, &inc_index, 0);
    vec_push(&c->arena, &open, 1);
    u32map_put(&c->arena, &index, iface, 1);
    vec_push(&c->arena, &stack, ((struct Frame){ 0, 0 }));
    while (stack.len) {
        struct Frame *f = &stack.items[stack.len - 1];
        IfaceInfo *mi = iface_info(c, members.items[f->m]);
        if (f->k < mi->ndirect && stack.len < limit) {
            uint32_t k = f->k++;
            TypeId t = mi->direct[k];
            uint32_t j;
            if (u32map_get(&index, t, &j))
                continue;
            uint32_t m = f->m;
            vec_push(&c->arena, &members, t);
            vec_push(&c->arena, &parent, m);
            vec_push(&c->arena, &inc_index, k);
            vec_push(&c->arena, &open, 1);
            u32map_put(&c->arena, &index, t, members.len);
            vec_push(&c->arena, &stack, ((struct Frame){ members.len - 1, 0 }));
            continue;
        }
        open.items[f->m] = 0;
        vec_push(&c->arena, &post, f->m);
        stack.len--;
    }
    for (uint32_t i = 0; i < members.len; i++) {
        if (type_get(c, members.items[i])->flags & TYF_PRED)
            vec_push(&c->arena, &preds, i);
        else if (c->cur_unit)
            decl_get(c, type_get(c, members.items[i])->a);
    }
    in = iface_info(c, iface);
    in->n = members.len;
    in->members = members.items;
    in->parent = parent.items;
    in->inc_index = inc_index.items;
    in->post = post.items;
    in->index = index;
    in->npred = preds.len;
    in->preds = preds.items;
    in->unit = c->cur_unit + 1;
    in->closed = true;
    return in;
}

/* The interfaces iface includes directly (8.1), with its arguments
 * substituted. */
static uint32_t includes_of(Compiler *c, TypeId iface, const TypeId **out)
{
    IfaceInfo *in = iface_info(c, iface);
    *out = in->direct;
    return in->ndirect;
}

uint32_t iface_direct_includes(Compiler *c, TypeId iface, const TypeId **out)
{
    return includes_of(c, iface, out);
}

/* Whether interface `have` is `want` or includes it. */
bool iface_includes(Compiler *c, TypeId have, TypeId want)
{
    if (have == want)
        return true;
    if (have == TY_ERROR || want == TY_ERROR)
        return false;
    uint32_t j;
    return u32map_get(&iface_closure(c, have)->index, want, &j);
}

uint32_t iface_members(Compiler *c, TypeId iface, const TypeId **out)
{
    const IfaceInfo *in = iface_closure(c, iface);
    *out = in->members;
    return in->n;
}

uint32_t iface_members_post(Compiler *c, TypeId iface, const TypeId **members, const uint32_t **post)
{
    const IfaceInfo *in = iface_closure(c, iface);
    *members = in->members;
    *post = in->post;
    return in->n;
}

/* ---- Type parameters named in a type -------------------------------------------------- */

static TypeId ordering_type(Compiler *c)
{
    return c->prog->ordering ? decl_get(c, c->prog->ordering)->type : TY_ERROR;
}

static int own_method(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out);

static bool pred_method_(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out);

/* The methods of the predeclared interfaces that bhopc knows (8.5). */
static bool pred_method(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out)
{
    if (!pred_method_(c, iface, self, name, out))
        return false;
    if (!out->decl)
        out->pred = (uint8_t)(1 + type_get(c, iface)->n);
    return true;
}

static bool pred_method_(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out)
{
    PredIface pi = (PredIface)type_get(c, iface)->n;
    const char *nm = sym_text(&c->names, name);
    TypeId ps[2] = { self, self };
    uint8_t ms[2] = { PM_BORROW, PM_BORROW };
    switch (pi) {
    case PI_EQ:
        if (strcmp(nm, "eq"))
            return false;
        *out = (IfaceMethod){ type_fn(c, TY_BOOL, ps, ms, 2), true, PUR_PURE, 0, NULL, 0 };
        return true;
    case PI_ORD:
        if (strcmp(nm, "cmp"))
            return false;
        *out = (IfaceMethod){ type_fn(c, ordering_type(c), ps, ms, 2), true, PUR_PURE, 0, NULL, 0 };
        return true;
    case PI_CLONE:
        if (strcmp(nm, "clone"))
            return false;
        /* `pure fn clone(self) Self` (8.5): a pure interface (14.1). */
        *out = (IfaceMethod){ type_fn(c, self, ps, ms, 1), true, PUR_PURE, 0, NULL, 0 };
        return true;
    case PI_FORMAT:
        if (strcmp(nm, "format"))
            return false;
        ps[1] = TY_FORMATTER;
        ms[1] = PM_MUT;
        *out = (IfaceMethod){ type_fn(c, TY_VOID, ps, ms, 2), true, PUR_NONE, 0, NULL, 0 };
        return true;
    case PI_HASH:
        /* `hermetic fn hash(self, h: mut Hasher)`, with std/hash's `Hasher`,
         * which a method can name only once std/hash is loaded. */
        if (strcmp(nm, "hash") || !c->prog->hasher_decl)
            return false;
        ps[1] = decl_get(c, c->prog->hasher_decl)->type;
        ms[1] = PM_MUT;
        *out = (IfaceMethod){ type_fn(c, TY_VOID, ps, ms, 2), true, PUR_HERMETIC, 0, NULL, 0 };
        return true;
    case PI_ENCODE: case PI_DECODE: {
        /* The source-owned requirements retain ordinary Self-prefix and
         * own-binder metadata. Generic alignment and constrained calls
         * must see the same declaration, not an erased function type. */
        bool enc = pi == PI_ENCODE;
        DeclId contract = enc ? c->prog->encode_contract_decl : c->prog->decode_contract_decl;
        if (!contract || strcmp(nm, enc ? "encode" : "decode"))
            return false;
        return own_method(c, type_iface(c, contract, 0, NULL, 0), self, name, out) > 0;
    }
    case PI_ITERATOR:
        if (strcmp(nm, "next") || type_list_len(c, iface) != 1)
            return false;
        ms[0] = PM_MUT;
        *out = (IfaceMethod){ type_fn(c, type_optional(c, type_list(c, iface)[0]), ps, ms, 1), true, PUR_NONE, 0, NULL, 0 };
        return true;
    case PI_INDEX: case PI_INDEX_MUT: {
        bool mut = pi == PI_INDEX_MUT;
        if (strcmp(nm, mut ? "at_mut" : "at") || type_list_len(c, iface) != 1)
            return false;
        ms[0] = mut ? PM_MUT : PM_BORROW;
        ps[1] = TY_USIZE;
        /* Index[T] is a pure interface and IndexMut[T] a hermetic one
         * (8.5, 14.1). */
        *out = (IfaceMethod){ type_fn(c, type_borrow(c, type_list(c, iface)[0], mut), ps, ms, 2), true,
                              mut ? PUR_HERMETIC : PUR_PURE, 0, NULL, 0 };
        return true;
    }
    case PI_CANCEL:
        /* `fn cancelled() Self` (8.5): an associated function. */
        if (strcmp(nm, "cancelled"))
            return false;
        *out = (IfaceMethod){ type_fn(c, self, NULL, NULL, 0), false, PUR_NONE, 0, NULL, 0 };
        return true;
    case PI_LEN:
        /* `pure fn len(self) usize` (8.5): a pure interface (14.1). */
        if (strcmp(nm, "len"))
            return false;
        *out = (IfaceMethod){ type_fn(c, TY_USIZE, ps, ms, 1), true, PUR_PURE, 0, NULL, 0 };
        return true;
    case PI_CONTAINS:
        /* `pure fn contains(self, x: T) bool` (8.5): a pure interface. */
        if (strcmp(nm, "contains") || type_list_len(c, iface) != 1)
            return false;
        ps[1] = type_list(c, iface)[0];
        *out = (IfaceMethod){ type_fn(c, TY_BOOL, ps, ms, 2), true, PUR_PURE, 0, NULL, 0 };
        return true;
    case PI_SPLIT_AT: case PI_SPLIT_AT_MUT: {
        /* `fn split_at(self, i: usize) ([]T, []T)`, with `[]mut T` parts
         * for SplitAtMut (8.5). */
        if (strcmp(nm, "split_at") || type_list_len(c, iface) != 1)
            return false;
        TypeId part = type_slice(c, type_list(c, iface)[0], pi == PI_SPLIT_AT_MUT);
        TypeId parts[2] = { part, part };
        ps[1] = TY_USIZE;
        *out = (IfaceMethod){ type_fn(c, type_tuple(c, parts, 2), ps, ms, 2), true, PUR_NONE, 0, NULL, 0 };
        return true;
    }
    default:
        return false;
    }
}

/* Method `name` of interface iface's own: 1 found, 0 not, -1 declared
 * with an erroneous type. */
static int own_method(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out)
{
    const Type *t = type_get(c, iface);
    if (t->flags & TYF_PRED)
        return pred_method(c, iface, self, name, out);
    DeclId id = t->a;
    program_resolve_decl(c, id);
    DeclId md = lookup_method(c, id, name);
    if (!md)
        return 0;
    program_resolve_decl(c, md);
    Decl *ip = decl_get(c, id);
    uint32_t n = ip->ntparams;
    TypeId *args = arena_alloc(&c->arena, (n + 2) * sizeof *args);
    for (uint32_t i = 0; i < n && i < type_list_len(c, iface); i++)
        args[i] = type_list(c, iface)[i];
    args[n] = self;
    Decl *mp = decl_get(c, md);
    if (mp->type == TY_ERROR)
        return -1;
    out->type = type_subst(c, mp->type, md, args, n + 1);
    out->prefix = args;
    out->has_self = mp->count > 0 && decl_param(c, md, 0)->is_self;
    out->purity = nf_purity(ast_node(file_ast(c, mp->file), mp->node)->flags);
    out->decl = md;
    out->pred = 0;
    return 1;
}

static U32Map *declarer_memo(Compiler *c, IfaceInfo *in)
{
    if (c->cur_unit && in->names_unit != c->cur_unit + 1) {
        in->declarer = (U32Map){ 0 };
        in->declaring = (U32Map){ 0 };
        in->names_unit = c->cur_unit + 1;
    }
    return &in->declarer;
}

static void declarer_note(Compiler *c, IfaceInfo *in, Sym name, uint32_t v, TypeId d)
{
    u32map_put(&c->arena, declarer_memo(c, in), name, v);
    if (v != DECL_NONE)
        u32map_put(&c->arena, &in->declaring, name, d);
}

static bool own_declares(Compiler *c, TypeId iface, Sym name)
{
    const Type *t = type_get(c, iface);
    if (t->flags & TYF_PRED) {
        IfaceMethod im;
        return pred_method(c, iface, TY_I8, name, &im);
    }
    program_resolve_decl(c, t->a);
    return lookup_method(c, t->a, name) != 0;
}

/* Where interface iface finds its method `name` (8.1): DECL_OWN when it
 * declares it, the index of the direct include through which the first
 * declaration is reached (depth first, includes in the order listed), or
 * DECL_NONE. Memoized per interface and name, with an explicit stack, so
 * a lookup through shared includes costs each interface once. */
static uint32_t declarer(Compiler *c, TypeId iface, Sym name, TypeId *declaring)
{
    IfaceInfo *root = iface_info(c, iface);
    uint32_t v;
    if (u32map_get(declarer_memo(c, root), name, &v)) {
        if (v != DECL_NONE)
            u32map_get(&root->declaring, name, declaring);
        return v;
    }
    struct DFrame { IfaceInfo *in; uint32_t k; };
    Vec(struct DFrame) st = { 0 };
    uint32_t limit = c->prog->decls.len + 2;
    uint32_t ret = DECL_NONE;
    TypeId found = 0;
    bool returning = false;
    vec_push(&c->arena, &st, ((struct DFrame){ root, UINT32_MAX }));
    while (st.len) {
        struct DFrame *f = &st.items[st.len - 1];
        IfaceInfo *in = f->in;
        if (returning) {
            returning = false;
            if (ret != DECL_NONE) {
                declarer_note(c, in, name, f->k, found);
                ret = f->k;
                returning = true;
                st.len--;
                continue;
            }
            f->k++;
        } else if (f->k == UINT32_MAX) {
            if (u32map_get(declarer_memo(c, in), name, &v)) {
                ret = v;
                if (v != DECL_NONE)
                    u32map_get(&in->declaring, name, &found);
                returning = true;
                st.len--;
                continue;
            }
            if (c->cur_unit && !(type_get(c, in->iface)->flags & TYF_PRED))
                decl_get(c, type_get(c, in->iface)->a);
            if (own_declares(c, in->iface, name)) {
                found = in->iface;
                declarer_note(c, in, name, DECL_OWN, found);
                ret = DECL_OWN;
                returning = true;
                st.len--;
                continue;
            }
            f->k = 0;
        }
        if (f->k < in->ndirect && st.len < limit) {
            TypeId next = in->direct[f->k];
            vec_push(&c->arena, &st, ((struct DFrame){ iface_info(c, next), UINT32_MAX }));
            continue;
        }
        declarer_note(c, in, name, DECL_NONE, 0);
        ret = DECL_NONE;
        returning = true;
        st.len--;
    }
    if (ret != DECL_NONE)
        *declaring = found;
    return ret;
}

/* The interface that declares the method `name` of iface; 0 if none. */
static TypeId declaring_iface(Compiler *c, TypeId iface, Sym name)
{
    TypeId d = 0;
    return declarer(c, iface, name, &d) == DECL_NONE ? 0 : d;
}

bool iface_method(Compiler *c, TypeId iface, TypeId self, Sym name, IfaceMethod *out)
{
    if (iface == TY_ERROR)
        return false;
    TypeId d = declaring_iface(c, iface, name);
    return d && own_method(c, d, self, name, out) > 0;
}

/* Whether the TY_PARAM t has a constraint that is or includes iface, or,
 * for the kinds, implies it (8.4). */
static bool param_provides(Compiler *c, TypeId t, TypeId iface)
{
    const Decl *d = decl_get(c, type_get(c, t)->a);
    uint32_t i = (uint32_t)type_get(c, t)->n;
    if (i >= d->ntparams)
        return false;           /* Self of an interface: checked by its methods */
    const TParam *tp = &d->tparams[i];
    if ((type_get(c, iface)->flags & TYF_PRED) && type_get(c, iface)->n == PI_STORABLE)
        return true;
    for (uint32_t b = 0; b < tp->nbounds; b++)
        if (iface_includes(c, tp->bounds[b], iface))
            return true;
    return false;
}

/* A method that std/prelude (`Str`, `Bytes`) or std/hash declares for
 * built-in type t (std 3, builtin_method_owner), as find_method gives it. */
static DeclId owned_builtin_method(Compiler *c, uint32_t file, TypeId t, Sym name, TypeId *sig)
{
    DeclId owner = builtin_method_owner(c, t, name);
    DeclId md = owner ? lookup_method(c, owner, name) : 0;
    if (!md)
        return 0;
    program_resolve_decl(c, md);
    const Decl *mp = decl_get(c, md);
    if ((!mp->pub && !private_method_visible(c, file, mp->module)) || mp->type == TY_ERROR || mp->ntparams)
        return 0;
    *sig = mp->type;
    return md;
}

/* A declared nominal method's signature at receiver type t. Visibility is
 * separate: direct calls retain this signature for `not-public`, while
 * conformance lookup still filters private methods before asking for it. */
TypeId method_signature(Compiler *c, uint32_t file, TypeId t, DeclId md)
{
    program_resolve_decl(c, md);
    Decl *mp = decl_get(c, md);
    if (mp->type == TY_ERROR)
        return TY_ERROR;
    uint32_t np = mp->nprefix;
    if (!np)
        return mp->type;
    Decl *dp = decl_get(c, type_decl(c, t));
    DeclId g = dp->generic ? dp->generic : type_decl(c, t);
    TypeId *targs = arena_alloc(&c->arena, (np + 1) * sizeof *targs);
    for (uint32_t i = 0; i < np; i++)
        targs[i] = dp->generic ? dp->targs[i] : type_param(c, g, i);
    /* A constrained method exists only where its arguments satisfy the
     * constraints (4.3). */
    for (uint32_t i = 0; i < np; i++) {
        const TParam *tp = &decl_get(c, md)->tparams[i];
        for (uint32_t b = 0; b < tp->nbounds; b++) {
            TypeId bound = type_subst(c, tp->bounds[b], md, targs, np);
            if (!satisfies(c, file, targs[i], bound))
                return TY_ERROR;
        }
    }
    return type_subst(c, decl_get(c, md)->type, md, targs, np);
}

DeclId find_method(Compiler *c, uint32_t file, TypeId t, Sym name, TypeId *sig)
{
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM && tk != TY_UNION && tk != TY_DISTINCT)
        return t == TY_STR || tk == TY_SLICE || type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR
               ? owned_builtin_method(c, file, t, name, sig) : 0;
    DeclId d = type_decl(c, t);
    Decl *dp = decl_get(c, d);
    DeclId g = dp->generic ? dp->generic : d;
    DeclId md = lookup_method(c, g, name);
    if (!md)
        return 0;
    program_resolve_decl(c, md);
    Decl *mp = decl_get(c, md);
    if (!mp->pub && !private_method_visible(c, file, mp->module))
        return 0;
    TypeId signature = method_signature(c, file, t, md);
    if (signature == TY_ERROR)
        return 0;
    *sig = signature;
    return md;
}

/* Whether nominal type t lists predeclared interface pi (8.3). */
static bool lists(Compiler *c, TypeId t, PredIface pi)
{
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_ENUM)
        return false;
    Decl *dp = decl_get(c, type_decl(c, t));
    const Ast *ast = file_ast(c, dp->file);
    if (!ast || ast_node(ast, dp->node)->kind == N_TYPE_DECL)
        return false;
    TypeRecord tr = ast_type_record(ast, dp->node);
    for (uint32_t i = 0; i < ast_list_len(ast, tr.conformance); i++)
        if (names_predeclared(c, dp->file, ast, ast_list(ast, tr.conformance)[i], pred_names[pi]))
            return true;
    return false;
}

/* Positional alpha-renaming is a signature operation, not instantiation
 * search. Receiver-prefix parameters are substituted independently of the
 * method's own rigid binders. The bound comparison is exact set equality. */
bool method_align(Compiler *c, TypeId self, const IfaceMethod *want,
                  const IfaceMethod *have, bool bounds, TypeId *signature)
{
    DeclId wd = want->decl, hd = have->decl;
    uint32_t wn = wd ? decl_get(c, wd)->ntparams - decl_get(c, wd)->nprefix : 0;
    uint32_t hn = hd ? decl_get(c, hd)->ntparams - decl_get(c, hd)->nprefix : 0;
    if (wn != hn || want->has_self != have->has_self || have->purity < want->purity)
        return false;
    *signature = have->type;
    if (!wn) return true;
    uint32_t wp = decl_get(c, wd)->nprefix, hp = decl_get(c, hd)->nprefix;
    uint32_t nt = decl_get(c, hd)->ntparams;
    TypeId *args = arena_alloc(&c->arena, (nt + 1) * sizeof *args);
    for (uint32_t i = 0; i < hp; i++) {
        if (have->prefix) args[i] = have->prefix[i];
        else {
            const Decl *sd = decl_get(c, type_decl(c, self));
            args[i] = sd->generic ? sd->targs[i] : type_param(c, type_decl(c, self), i);
        }
    }
    for (uint32_t i = 0; i < wn; i++)
        args[hp + i] = type_param(c, wd, wp + i);
    for (uint32_t i = 0; i < wn; i++) {
        const TParam *a = &decl_get(c, wd)->tparams[wp + i];
        const TParam *b = &decl_get(c, hd)->tparams[hp + i];
        if (a->const_type != b->const_type || a->scoped != b->scoped) return false;
        if (!bounds) continue;
        for (uint32_t direction = 0; direction < 2; direction++) {
            const TParam *from = direction ? b : a, *to = direction ? a : b;
            for (uint32_t j = 0; j < from->nbounds; j++) {
                TypeId fb = direction ? type_subst(c, from->bounds[j], hd, args, nt)
                                      : type_subst(c, from->bounds[j], wd, want->prefix, wp);
                bool found = false;
                for (uint32_t k = 0; k < to->nbounds && !found; k++) {
                    TypeId tb = direction ? type_subst(c, to->bounds[k], wd, want->prefix, wp)
                                          : type_subst(c, to->bounds[k], hd, args, nt);
                    found = fb == tb;
                }
                if (!found) return false;
            }
        }
    }
    *signature = type_subst(c, have->type, hd, args, nt);
    return true;
}

/* Whether t has a visible method that matches m (8.3). */
static bool method_matches(Compiler *c, uint32_t file, TypeId t, Sym name, const IfaceMethod *m)
{
    TypeId sig;
    DeclId md = find_method(c, file, t, name, &sig);
    if (!md)
        return false;
    Decl *mp = decl_get(c, md);
    IfaceMethod have = { sig, mp->count > 0 && decl_param(c, md, 0)->is_self,
                         nf_purity(ast_node(file_ast(c, mp->file), mp->node)->flags), md, NULL, 0 };
    /* A method with parameters of its own is aligned from its declared
     * type: method_align gives its prefix t's arguments and renames its own
     * parameters in one substitution. After find_method's, an argument of
     * t that names one of them, as Carrier[(Q, Q)] does inside
     * `fn Carrier[T].step[Q]`, would be renamed with them. */
    if (mp->ntparams > mp->nprefix)
        have.type = mp->type;
    return method_align(c, t, m, &have, true, &sig) && sig == m->type;
}

static bool pred_method_matches(Compiler *c, uint32_t file, TypeId t, PredIface pi, const char *name)
{
    IfaceMethod m;
    Sym s = intern(&c->names, name, strlen(name));
    TypeId iface = type_iface(c, 0, pi, NULL, 0);
    return pred_method(c, iface, t, s, &m) && method_matches(c, file, t, s, &m);
}

/* A `pub` type of another module with a private field conforms to `Plain`
 * and `Send` only if it lists them (3.1). */
static bool hides_fields(Compiler *c, uint32_t file, TypeId t, PredIface pi)
{
    TypeKind tk = type_kind(c, t);
    if (tk != TY_STRUCT && tk != TY_UNION)
        return false;
    DeclId d = type_decl(c, t);
    Decl *dp = decl_get(c, d);
    if (file_in_module(c, file, dp->module) || lists(c, t, pi))
        return false;
    for (uint32_t i = 0; i < dp->count; i++)
        if (!decl_field(c, d, i)->pub)
            return true;
    return false;
}

static bool sat(Compiler *c, uint32_t file, TypeId t, TypeId iface, int depth);

/* A method that type t has without a declaration of its own (8.3): one
 * of builtin.c's table, whose condition on the element type holds, one of
 * a predeclared interface that a built-in t conforms to (8.5), or the
 * `clone` of a type copied implicitly, which copies the value (8.5). The
 * methods declared for built-in types (std 3) are find_method's. */
/* Whether a closed type has the built-in `==` (5.4), which calls no code:
 * numbers, `bool`, `char`, `str`, vectors, raw pointers, unit-only enums,
 * distinct types over a number, `bool` or `char`, and optionals of these.
 * A type parameter has it under `Number`. */
static bool has_eq_operator(Compiler *c, uint32_t file, TypeId t, int depth)
{
    TypeId u = type_underlying(c, t);
    if (type_is_numeric(u) || u == TY_CHAR || u == TY_BOOL || t == TY_STR)
        return true;
    if (u != t)
        return false;
    switch (type_kind(c, u)) {
    case TY_VECTOR: case TY_MATRIX: case TY_TILE: case TY_COMPLEX: case TY_PTR: case TY_EXTFN: case TY_ERROR:
        return true;
    case TY_ENUM: {
        DeclId d = type_decl(c, u);
        for (uint32_t i = 0; i < decl_get(c, d)->count; i++)
            if (decl_variant(c, d, i)->payload)
                return false;
        return true;
    }
    case TY_OPTIONAL:
        return depth > 100 || has_eq_operator(c, file, type_elem(c, u), depth + 1);
    case TY_PARAM: case TY_VAR:
        return sat(c, file, u, type_iface(c, 0, PI_NUMBER, NULL, 0), depth + 1);
    default:
        return false;
    }
}

static bool builtin_sig(Compiler *c, uint32_t file, TypeId t, Sym name, IfaceMethod *out, int depth)
{
    TypeKind tk = type_kind(c, t);
    if (!strcmp(sym_text(&c->names, name), "clone") && tk != TY_PARAM && tk != TY_VAR && tk != TY_ERROR
        && tk != TY_DYN && (type_class(c, t) == TC_PLAIN || type_class(c, t) == TC_MANAGED)) {
        TypeId iface = type_iface(c, 0, PI_CLONE, NULL, 0);
        return pred_method(c, iface, t, name, out) && sat(c, file, t, iface, depth + 1);
    }
    switch (tk) {
    case TY_DISTINCT:
    case TY_ENUM: case TY_UNION: case TY_PAYLOAD:
    case TY_PARAM: case TY_VAR: case TY_DYN: case TY_SHARED: case TY_ERROR:
        return false;
    default:
        break;
    }
    BuiltinSig bs;
    if (builtin_call_sig(c, t, name, &bs)) {
        if (bs.needs_eq && !has_eq_operator(c, file, bs.needs_eq, depth))
            return false;
        *out = (IfaceMethod){ bs.sig, true, bs.pure ? PUR_PURE : PUR_NONE, 0, NULL, 0 };
        return true;
    }
    if (tk == TY_STRUCT)
        return false;
    const char *nm = sym_text(&c->names, name);
    static const struct { const char *name; PredIface pi; } preds[] = {
        { "eq", PI_EQ }, { "cmp", PI_ORD }, { "clone", PI_CLONE }, { "hash", PI_HASH }, { "format", PI_FORMAT },
        { "encode", PI_ENCODE },
    };
    for (uint32_t i = 0; i < sizeof preds / sizeof preds[0]; i++) {
        if (strcmp(nm, preds[i].name))
            continue;
        TypeId iface = type_iface(c, 0, preds[i].pi, NULL, 0);
        return pred_method(c, iface, t, name, out) && sat(c, file, t, iface, depth + 1);
    }
    return false;
}


/* SQ_AT of nominal type t: its `at`, and `at_mut`, declared on t, when
 * they make t an Index[T] and IndexMut[T]. */
static bool caps_at(Compiler *c, uint32_t file, TypeId t, SeqCaps *out)
{
    Sym at = intern(&c->names, "at", 2), at_mut = intern(&c->names, "at_mut", 6);
    TypeId ht = t, sig = TY_ERROR;
    DeclId md = find_method(c, file, ht, at, &sig);
    TypeId rt = md && type_kind(c, sig) == TY_FN ? type_fn_ret(c, sig) : TY_ERROR;
    if (rt == TY_ERROR || type_kind(c, rt) != TY_BORROW)
        return false;
    TypeId elem = type_elem(c, rt);
    if (!satisfies(c, file, t, type_iface(c, 0, PI_INDEX, &elem, 1)))
        return false;
    out->index = SQ_AT;
    out->as = ht;
    out->elem = elem;
    out->at = md;
    out->at_sig = sig;
    TypeId msig = TY_ERROR;
    DeclId mm = find_method(c, file, t, at_mut, &msig);
    if (mm && type_kind(c, msig) == TY_FN && type_fn_ret(c, msig) == type_borrow(c, elem, true)
        && satisfies(c, file, t, type_iface(c, 0, PI_INDEX_MUT, &elem, 1))) {
        out->index_mut = true;
        out->at_mut = mm;
        out->at_mut_sig = msig;
    }
    return true;
}

/* SQ_PARAM: through the constraints of type parameter t, `at` returning
 * `&T`, `at_mut` taking `mut self` and a `usize` and returning `&mut T`,
 * and `len` taking `self` and returning `usize`, each `pure`, as Index[T],
 * IndexMut[T] and Len require (8.5). Each instance answers for its own
 * type. */
static void caps_param(Compiler *c, TypeId t, SeqCaps *out)
{
    const Type *pt = type_get(c, t);
    const Decl *od = decl_get(c, pt->a);
    if (!od->tparams || pt->n >= od->ntparams)
        return;
    const TParam *tp = &od->tparams[pt->n];
    Sym at = intern(&c->names, "at", 2), at_mut = intern(&c->names, "at_mut", 6), len = intern(&c->names, "len", 3);
    for (uint32_t b = 0; b < tp->nbounds; b++) {
        IfaceMethod im;
        if (!out->elem && iface_method(c, tp->bounds[b], t, at, &im) && im.has_self && im.purity == PUR_PURE
            && type_kind(c, im.type) == TY_FN && type_kind(c, type_fn_ret(c, im.type)) == TY_BORROW)
            out->elem = type_elem(c, type_fn_ret(c, im.type));
        if (!out->len && iface_method(c, tp->bounds[b], t, len, &im) && im.has_self && im.purity == PUR_PURE
            && type_kind(c, im.type) == TY_FN && type_fn_param_count(c, im.type) == 1
            && type_fn_param_mode(c, im.type, 0) == PM_BORROW && type_fn_ret(c, im.type) == TY_USIZE)
            out->len = true;
    }
    if (!out->elem)
        return;
    out->index = SQ_PARAM;
    for (uint32_t b = 0; b < tp->nbounds && !out->index_mut; b++) {
        IfaceMethod im;
        if (iface_method(c, tp->bounds[b], t, at_mut, &im) && im.has_self && im.purity >= PUR_HERMETIC && type_kind(c, im.type) == TY_FN
            && type_fn_param_count(c, im.type) == 2 && type_fn_param_mode(c, im.type, 0) == PM_MUT
            && type_fn_param(c, im.type, 1) == TY_USIZE && type_fn_ret(c, im.type) == type_borrow(c, out->elem, true))
            out->index_mut = true;
    }
}

static void caps_of(Compiler *c, uint32_t file, TypeId t, SeqCaps *out, int depth)
{
    *out = (SeqCaps){ .as = t };
    TypeKind tk = type_kind(c, t);
    bool sb;
    TypeId se;
    switch (tk) {
    case TY_ARRAY: case TY_SLICE:
        out->index = tk == TY_ARRAY ? SQ_ARRAY : SQ_SLICE;
        out->elem = type_elem(c, t);
        out->index_mut = tk == TY_ARRAY || (type_get(c, t)->flags & TYF_MUT);
        out->len = out->slices = true;
        out->loop = SL_ELEMS;
        out->loop_mut = out->index_mut;
        return;
    case TY_STR:
        out->index = SQ_STR;
        out->elem = TY_CHAR;
        out->len = out->slices = true;
        return;
    case TY_RANGE:
        out->len = true;
        out->loop = SL_RANGE;
        return;
    case TY_PARAM:
        caps_param(c, t, out);
        out->loop = SL_PROTOCOL;
        out->loop_mut = out->index_mut && out->len;
        return;
    case TY_STRUCT:
        if ((se = std_seq_elem(c, t, &sb))) {
            /* A List or StringBuilder indexes, slices and loops as its
             * slice (5.7, 6.5 rule 2). */
            out->index = sb ? SQ_BUILDER : SQ_LIST;
            out->elem = se;
            out->index_mut = out->loop_mut = !sb;
            out->len = out->slices = true;
            out->loop = SL_ELEMS;
            return;
        }
        /* fall through */
    case TY_ENUM: case TY_UNION:
        caps_at(c, file, t, out);
        out->len = satisfies(c, file, t, type_iface(c, 0, PI_LEN, NULL, 0));
        out->loop = SL_PROTOCOL;
        out->loop_mut = out->index_mut && out->len;
        return;
    case TY_DISTINCT:
        /* Opaque (3.3): indexed, sliced and iterated only through `as`. */
        return;
    default:
        return;
    }
    /* A distinct type has its underlying type's indexing when that is
     * Index[T], slicing when it is an array or a slice, and its loop as a
     * range, an array or a slice; over any other type, rule 3, and rule 4
     * when it satisfies IndexMut[T] and Len. */
    TypeId base = decl_get(c, type_decl(c, t))->base;
    if (!base || depth > 64)
        return;
    caps_of(c, file, base, out, depth + 1);
    uint8_t bi = out->index;
    if (bi == SQ_STR || bi == SQ_BUILDER) {
        /* Indexed by the compiler, but not Index[u8] (5.7, 8.5). */
        out->index = SQ_NONE;
        out->elem = 0;
        out->index_mut = false;
    }
    if (bi == SQ_NONE || bi == SQ_STR || bi == SQ_BUILDER) {
        /* Not indexed as the type it is over: through an `at` of its own
         * (3.3), and a `len` of its own makes it a Len. */
        SeqCaps own = { .as = t };
        if (caps_at(c, file, t, &own)) {
            out->index = own.index;
            out->as = own.as;
            out->elem = own.elem;
            out->at = own.at;
            out->at_sig = own.at_sig;
            out->at_mut = own.at_mut;
            out->at_mut_sig = own.at_mut_sig;
            out->index_mut = own.index_mut;
        }
        if (!out->len)
            out->len = satisfies(c, file, t, type_iface(c, 0, PI_LEN, NULL, 0));
    }
    if (bi != SQ_ARRAY && bi != SQ_SLICE)
        out->slices = false;
    if (out->loop == SL_ELEMS && bi != SQ_ARRAY && bi != SQ_SLICE)
        out->loop = SL_PROTOCOL;    /* over a List: rules 3 and 4 */
    if (out->loop == SL_NONE)
        out->loop = SL_PROTOCOL;
    out->loop_mut = out->index_mut && (out->loop == SL_ELEMS || out->len);
}

void seq_caps(Compiler *c, uint32_t file, TypeId t, SeqCaps *out)
{
    caps_of(c, file, t, out, 0);
}

bool builtin_method_sig(Compiler *c, uint32_t file, TypeId t, Sym name, IfaceMethod *out)
{
    TypeKind tk = type_kind(c, t);
    TypeId sig;
    DeclId md = tk == TY_STRUCT ? 0 : find_method(c, file, t, name, &sig);
    if (md) {
        const Decl *mp = decl_get(c, md);
        *out = (IfaceMethod){ sig, mp->count > 0 && decl_param(c, md, 0)->is_self,
                              nf_purity(ast_node(file_ast(c, mp->file), mp->node)->flags), 0, NULL, 0 };
        return true;
    }
    return builtin_sig(c, file, t, name, out, 0);
}

DeclId builtin_method_fn(Compiler *c, TypeId t, Sym name, TypeId sig, const TypeId **targs, uint32_t *nt)
{
    Program *p = c->prog;
    const char *nm = sym_text(&c->names, name);
    char fn[48];
    bool hash = !strcmp(nm, "hash");
    uint32_t m = hash ? p->hash_mod : p->std_prelude;
    bool pred = hash || !strcmp(nm, "eq") || !strcmp(nm, "cmp") || !strcmp(nm, "clone");
    if (pred)
        snprintf(fn, sizeof fn, "dyn_builtin_%s", nm);
    else if (!builtin_wrapper_name(c, name, fn, sizeof fn))
        return 0;
    uint32_t d;
    if (!m || !u32map_get(&module_get(c, m - 1)->names, intern(&c->names, fn, strlen(fn)), &d))
        return 0;
    if (pred) {
        TypeId *one = arena_alloc(&c->arena, sizeof *one);
        *one = t;
        *targs = one;
        *nt = 1;
        return d;
    }
    /* T, the arguments' types after the receiver, the result type. */
    uint32_t np = type_fn_param_count(c, sig);
    TypeId *a = arena_alloc(&c->arena, (np + 1) * sizeof *a);
    a[0] = t;
    for (uint32_t i = 1; i < np; i++)
        a[i] = type_fn_param(c, sig, i);
    a[np] = type_fn_ret(c, sig);
    *targs = a;
    *nt = np + 1;
    return d;
}

static bool all_elems(Compiler *c, uint32_t file, TypeId t, TypeId iface, int depth)
{
    TypeKind tk = type_kind(c, t);
    if (tk == TY_ARRAY)
        return sat(c, file, type_elem(c, t), iface, depth + 1);
    for (uint32_t i = 0; i < type_list_len(c, t); i++)
        if (!sat(c, file, type_list(c, t)[i], iface, depth + 1))
            return false;
    return true;
}

static bool pred_sat(Compiler *c, uint32_t file, TypeId t, TypeId iface, int depth)
{
    PredIface pi = (PredIface)type_get(c, iface)->n;
    TypeKind tk = type_kind(c, t);
    bool num = type_is_numeric(t);
    bool tup = tk == TY_TUPLE || tk == TY_ARRAY;
    /* A type gets no method through its parts (8.5): a struct, an enum
     * and a distinct type conform only through the methods declared for
     * them, and tuples, arrays and optionals have none. */
    bool nominal = tk == TY_STRUCT || tk == TY_ENUM || tk == TY_UNION || tk == TY_DISTINCT;
    bool ordering = tk == TY_ENUM && type_decl(c, t) == c->prog->ordering && c->prog->ordering;
    bool unit_enum = false;
    if (tk == TY_ENUM) {
        DeclId d = type_decl(c, t);
        unit_enum = true;
        for (uint32_t i = 0; i < decl_get(c, d)->count; i++) {
            if (decl_variant(c, d, i)->payload) {
                unit_enum = false;
                break;
            }
        }
    }
    switch (pi) {
    case PI_PLAIN:
        return type_class(c, t) == TC_PLAIN && type_sendable(c, t) && !hides_fields(c, file, t, pi);
    case PI_SEND:
        /* Task-free storable data may cross worker boundaries (11.2). */
        return type_class(c, t) != TC_SECOND_CLASS && type_sendable(c, t);
    case PI_STORABLE:
        /* An erased box owns its dynamic payload; its argument is not a
         * stored borrowed dyn value (3.4). Send still needs I: Send. */
        if (box_dyn_repr(c, t))
            return true;
        /* Not parameter-only, nor containing such a type (3.1, 3.6). */
        if (type_class(c, t) == TC_SECOND_CLASS)
            return false;
        if (tup || tk == TY_OPTIONAL)
            return tk == TY_OPTIONAL ? sat(c, file, type_elem(c, t), iface, depth + 1)
                                     : all_elems(c, file, t, iface, depth);
        if (tk == TY_ERRUNION)
            return sat(c, file, type_elem(c, t), iface, depth + 1) && sat(c, file, type_err(c, t), iface, depth + 1);
        if ((tk == TY_STRUCT || tk == TY_ENUM || tk == TY_UNION) && decl_get(c, type_decl(c, t))->generic) {
            DeclId g = decl_get(c, type_decl(c, t))->generic;
            for (uint32_t i = 0; i < decl_get(c, g)->ntparams; i++)
                if (!decl_get(c, g)->tparams[i].const_type
                    && !sat(c, file, decl_get(c, type_decl(c, t))->targs[i], iface, depth + 1))
                    return false;
        }
        return true;
    case PI_NUMBER:
        /* Scalars only: not vectors or matrices, nor distinct types (8.5). */
        return num || tk == TY_COMPLEX;
    case PI_INTEGER:
        return type_is_integer(t);
    case PI_FLOAT:
        return type_is_float(t);
    case PI_EQ:
        if (num || t == TY_BOOL || t == TY_CHAR || t == TY_STR || tk == TY_VECTOR || tk == TY_COMPLEX
            || tk == TY_MATRIX || ordering || unit_enum)
            return true;
        return nominal && pred_method_matches(c, file, t, PI_EQ, "eq");
    case PI_ORD:
        if (num || t == TY_CHAR || t == TY_STR || ordering)
            return true;
        return nominal && sat(c, file, t, type_iface(c, 0, PI_EQ, NULL, 0), depth + 1)
               && pred_method_matches(c, file, t, PI_ORD, "cmp");
    case PI_HASH:
        if (type_is_integer(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR || ordering)
            return true;
        return nominal && pred_method_matches(c, file, t, PI_HASH, "hash");
    case PI_CLONE:
        /* Types copied implicitly, plain and counted, and types that
         * declare `clone` (8.5). */
        if ((type_class(c, t) == TC_PLAIN && !hides_fields(c, file, t, PI_PLAIN)) || type_class(c, t) == TC_MANAGED)
            return true;
        return nominal && pred_method_matches(c, file, t, PI_CLONE, "clone");
    case PI_FORMAT:
        /* `Error` has `format` (9.5). */
        if (num || t == TY_BOOL || t == TY_CHAR || t == TY_STR || t == TY_ANYERROR || tk == TY_VECTOR
            || tk == TY_MATRIX || tk == TY_COMPLEX || ordering)
            return true;
        return nominal && pred_method_matches(c, file, t, PI_FORMAT, "format");
    case PI_ITERATOR: {
        /* `Range[T]` is an `Iterator[T]` (5.13). */
        if (tk == TY_RANGE)
            return type_list_len(c, iface) == 1 && type_elem(c, t) == type_list(c, iface)[0];
        if (!nominal || type_list_len(c, iface) != 1)
            return false;
        IfaceMethod m;
        Sym s = intern(&c->names, "next", 4);
        return pred_method(c, iface, t, s, &m) && method_matches(c, file, t, s, &m);
    }
    case PI_INDEX: case PI_INDEX_MUT: {
        if (type_list_len(c, iface) != 1)
            return false;
        TypeId want = type_list(c, iface)[0];
        if (!nominal || std_seq_elem(c, t, NULL)) {
            /* Arrays and slices, mutable ones for IndexMut[T], and List[T]
             * (8.5, std.md 4), as seq_caps indexes them; not a `str` or a
             * StringBuilder. */
            SeqCaps sc;
            seq_caps(c, file, t, &sc);
            return (sc.index == SQ_ARRAY || sc.index == SQ_SLICE || sc.index == SQ_LIST) && sc.elem == want
                   && (pi == PI_INDEX || sc.index_mut);
        }
        IfaceMethod m;
        const char *nm = pi == PI_INDEX ? "at" : "at_mut";
        Sym s = intern(&c->names, nm, strlen(nm));
        if (!pred_method(c, iface, t, s, &m) || !method_matches(c, file, t, s, &m))
            return false;
        /* IndexMut[T] includes Index[T] (8.5). */
        if (pi == PI_INDEX_MUT) {
            TypeId ix = type_iface(c, 0, PI_INDEX, type_list(c, iface), 1);
            return sat(c, file, t, ix, depth + 1);
        }
        return true;
    }
    case PI_ENCODE: case PI_DECODE:
        /* Primitive types and `str` through std/encoding's methods; any
         * other type through its own (8.5, 8.8). */
        if (type_is_numeric(t) || t == TY_BOOL || t == TY_CHAR || t == TY_STR)
            return true;
        return nominal && pred_method_matches(c, file, t, pi, pi == PI_ENCODE ? "encode" : "decode");
    case PI_CANCEL:
        /* `Error` represents cancellation (11.5, 9.5). */
        if (t == TY_ANYERROR)
            return true;
        return nominal && pred_method_matches(c, file, t, PI_CANCEL, "cancelled");
    case PI_LEN: case PI_CONTAINS: case PI_SPLIT_AT: case PI_SPLIT_AT_MUT: {
        /* Structural (8.5): the built-in methods of arrays, slices, ranges
         * and `str`, or a declared method, such as a List's `len`. A
         * distinct type has its own only when it declares them. */
        if (pi != PI_LEN && type_list_len(c, iface) != 1)
            return false;
        const char *nm = pi == PI_LEN ? "len" : pi == PI_CONTAINS ? "contains" : "split_at";
        Sym s = intern(&c->names, nm, strlen(nm));
        IfaceMethod m, bm;
        if (!pred_method(c, iface, t, s, &m))
            return false;
        if (method_matches(c, file, t, s, &m))
            return true;
        return tk != TY_DISTINCT && builtin_sig(c, file, t, s, &bm, depth) && bm.type == m.type
               && bm.has_self == m.has_self && bm.purity >= m.purity;
    }
    default:
        return false;
    }
}

/* Whether `dyn I` (or `shared dyn I` for a handle t) has the structural
 * properties that iface's include set names. A `dyn I` is a borrow, so it
 * is never plain, storable or sendable, even where I includes such an
 * interface (8.6); a handle is storable and sendable. */
static bool dyn_structural_ok(Compiler *c, TypeId t, TypeId iface)
{
    const TypeId *mem;
    uint32_t n = iface_members(c, iface, &mem);
    bool handle = type_kind(c, t) == TY_SHARED;
    for (uint32_t j = 0; j < n; j++) {
        const Type *mt = type_get(c, mem[j]);
        if (!(mt->flags & TYF_PRED))
            continue;
        switch ((PredIface)mt->n) {
        case PI_PLAIN: case PI_NUMBER: case PI_INTEGER: case PI_FLOAT:
            return false;
        case PI_STORABLE: case PI_SEND:
            if (!handle)
                return false;
            break;
        default:
            break;
        }
    }
    return true;
}

/* Whether iface, or an interface it includes, has a method whose receiver
 * is `mut self` or `move self`, as it applies to `self`: those cannot be
 * called through a `shared T`, which therefore does not conform (3.5). */
static bool iface_changes_self(Compiler *c, TypeId iface, TypeId self)
{
    const TypeId *mem;
    uint32_t n = iface_members(c, iface, &mem);
    for (uint32_t j = 0; j < n; j++) {
        TypeId mi = mem[j];
        const Type *mt = type_get(c, mi);
        if (mt->flags & TYF_PRED) {
            PredIface pi = (PredIface)mt->n;
            if (pi == PI_ITERATOR || pi == PI_INDEX_MUT || pi == PI_SPLIT_AT_MUT)
                return true;
            continue;
        }
        DeclId id = mt->a;
        Decl *ip = decl_get(c, id);
        for (uint32_t i = 0; i < ip->methods.cap; i++) {
            if (!ip->methods.keys[i])
                continue;
            IfaceMethod m;
            if (own_method(c, mi, self, ip->methods.keys[i], &m) > 0 && m.has_self
                && type_fn_param_mode(c, m.type, 0) != PM_BORROW)
                return true;
            ip = decl_get(c, id);
        }
        n = iface_members(c, iface, &mem);
    }
    return false;
}

static bool sat_body(Compiler *c, uint32_t file, TypeId t, TypeId iface, int depth)
{
    if (depth > 64 || t == TY_ERROR || iface == TY_ERROR)
        return true;
    TypeKind tk = type_kind(c, t);
    if (tk == TY_VAR)
        return true;
    /* `dyn I` conforms to I and to what I includes (8.6). */
    if (tk == TY_DYN)
        return iface_includes(c, type_elem(c, t), iface) && dyn_structural_ok(c, t, iface);
    if (tk == TY_PARAM)
        return type_get(c, t)->a == c->prog->open_owner || param_provides(c, t, iface);
    const Type *it = type_get(c, iface);
    if (tk == TY_SHARED) {
        /* A handle is storable, sendable and clones by retaining (8.5,
         * 7.1); it is never plain (3.5). A `shared dyn I` conforms to I and
         * what I includes; a `shared T` and a `shared fn` to nothing else. */
        TypeId target = type_elem(c, t);
        TypeKind gk = type_kind(c, target);
        if (it->flags & TYF_PRED) {
            PredIface pi = (PredIface)it->n;
            if (pi == PI_PLAIN)
                return false;
            if (pi == PI_SEND)
                return type_sendable(c, t);
            if (pi == PI_STORABLE || pi == PI_CLONE)
                return true;
        }
        if (gk == TY_FN)
            return false;
        if (gk == TY_DYN)
            return iface_includes(c, type_elem(c, target), iface) && dyn_structural_ok(c, t, iface);
        /* A `shared T` conforms to no interface itself (3.5). */
        return false;
    }
    if (tk == TY_BORROW && !(it->flags & TYF_PRED)) {
        /* A reference conforms to the interfaces its target conforms to,
         * through the target's methods; a `&T`, through which only `self`
         * methods can be called, only to those without a `mut self` or
         * `move self` method (7.3). */
        TypeId target = type_elem(c, t);
        if (!(type_get(c, t)->flags & TYF_MUT) && iface_changes_self(c, iface, target))
            return false;
        return sat(c, file, target, iface, depth + 1);
    }
    if (it->flags & TYF_PRED)
        return pred_sat(c, file, t, iface, depth);
    /* A user interface: the methods of every user interface of its
     * include set, and the predeclared interfaces in it. */
    const TypeId *mem;
    uint32_t n = iface_members(c, iface, &mem);
    for (uint32_t j = 0; j < n; j++) {
        TypeId mi = mem[j];
        if (type_get(c, mi)->flags & TYF_PRED) {
            if (!sat(c, file, t, mi, depth + 1))
                return false;
            continue;
        }
        DeclId id = type_get(c, mi)->a;
        Decl *ip = decl_get(c, id);
        for (uint32_t i = 0; i < ip->methods.cap; i++) {
            if (!ip->methods.keys[i])
                continue;
            Sym name = ip->methods.keys[i];
            IfaceMethod m;
            if (own_method(c, mi, t, name, &m) <= 0)
                return false;
            IfaceMethod bm;
            if (!method_matches(c, file, t, name, &m)
                && !(builtin_sig(c, file, t, name, &bm, depth) && bm.type == m.type && bm.has_self == m.has_self
                     && bm.purity >= m.purity))
                return false;
            ip = decl_get(c, id);
        }
        n = iface_members(c, iface, &mem);
    }
    return true;
}

/* Conformance, memoized per (module, open generic, type, interface)
 * (DESIGN.md 4.9). A question that depends on itself, such as whether
 * `List[Tree[T]]` is `Clone` while deciding whether `Tree[T]` is, is
 * assumed true while it is decided (coinduction, 8.3). The questions that
 * depend on each other are found as by Tarjan's algorithm: they stay on
 * sat_stack, undecided, until the first of them is, and then take its
 * answer if it is true. A false answer rests on no assumption and is
 * kept at once; the answers that assumed it true are forgotten. Before
 * cycles_checked, declarations may still change what conforms, so what
 * one call learns is forgotten when it returns. Bound: each question is
 * decided once per memo lifetime, at the cost of its own rule, except
 * that one in a cycle with a question that turns out false is decided
 * again when asked again. */
enum { SAT_UNKNOWN, SAT_FALSE, SAT_TRUE, SAT_DECIDING };    /* DECIDING | position << 2 */

/* With the build cache, an answer is reused only within the unit that
 * decided it, so that each unit's check reads the declarations its
 * answers rest on (incr.h): the unit is kept with final answers. */
static uint32_t sat_tag(Compiler *c)
{
    return c->incr ? c->cur_unit : 0;
}

static void sat_note(Compiler *c, TypeId key, uint32_t v)
{
    Program *p = c->prog;
    if (v == SAT_TRUE || v == SAT_FALSE)
        v |= sat_tag(c) << 2;
    u32map_put(&c->arena, &p->sat_memo, key, v);
    if (!p->cycles_checked)
        vec_push(&c->arena, &p->sat_log, key);
}

static bool sat(Compiler *c, uint32_t file, TypeId t, TypeId iface, int depth)
{
    if (depth > 64 || t == TY_ERROR || iface == TY_ERROR)
        return true;
    if (type_is_transparent_refinement(c, t)) {
        const Type *it = type_get(c, iface);
        if ((it->flags & TYF_PRED) && it->n == PI_DECODE)
            return false;
        t = type_refinement_base(c, t);
    }
    Program *p = c->prog;
    uint32_t mod = file == FILE_ANY ? 0xFFFFFFFFu : file == FILE_NONE ? 0xFFFFFFFEu : p->files.items[file].module;
    TypeId kv[4] = { type_constarg(c, TY_U32, mod), type_constarg(c, TY_U32, p->open_owner), t, iface };
    TypeId key = type_targs(c, kv, 4);
    uint32_t st = SAT_UNKNOWN;
    u32map_get(&p->sat_memo, key, &st);
    if (((st & 3) == SAT_FALSE || (st & 3) == SAT_TRUE) && (st >> 2) == sat_tag(c))
        return (st & 3) == SAT_TRUE;
    if ((st & 3) == SAT_FALSE || (st & 3) == SAT_TRUE)
        st = SAT_UNKNOWN;
    if ((st & 3) == SAT_DECIDING) {
        if ((st >> 2) < p->sat_low)
            p->sat_low = st >> 2;
        return true;
    }
    bool top = p->sat_stack.len == 0;
    uint32_t me = p->sat_stack.len, saved = top ? UINT32_MAX : p->sat_low;
    vec_push(&c->arena, &p->sat_stack, key);
    u32map_put(&c->arena, &p->sat_memo, key, SAT_DECIDING | me << 2);
    p->sat_low = UINT32_MAX;
    bool r = sat_body(c, file, t, iface, depth);
    uint32_t mylow = p->sat_low;
    if (r && mylow < me) {
        /* Rests on a question further up: decided with it. */
        p->sat_low = saved < mylow ? saved : mylow;
        return true;
    }
    for (uint32_t i = me + 1; i < p->sat_stack.len; i++)
        sat_note(c, p->sat_stack.items[i], r ? SAT_TRUE : SAT_UNKNOWN);
    sat_note(c, key, r ? SAT_TRUE : SAT_FALSE);
    p->sat_stack.len = me;
    p->sat_low = saved;
    if (top && p->sat_log.len) {
        for (uint32_t i = 0; i < p->sat_log.len; i++)
            u32map_put(&c->arena, &p->sat_memo, p->sat_log.items[i], SAT_UNKNOWN);
        p->sat_log.len = 0;
    }
    return r;
}

/* Whether code in `file` treats type t as owned though its fields make it
 * plain or counted: a `pub` struct or union of another module with a
 * private field that does not list `Plain`, or a type that contains one
 * (3.1, Kinds across modules): an array, tuple, optional or error union
 * of it, a struct, union or enum with a field of it, a distinct type
 * over it. Not through a handle, whose target is no component. A plain
 * or counted type contains itself nowhere, so the walk ends. */
static bool hidden_kind_rec(Compiler *c, uint32_t file, TypeId t, int depth)
{
    if (depth > 64 || !t || t == TY_ERROR)
        return false;
    Program *p = c->prog;
    switch (type_kind(c, t)) {
    case TY_STRUCT: case TY_UNION: {
        /* The predeclared types have the kinds the spec gives them. */
        const Decl *d = decl_get(c, type_decl(c, t));
        if (d->module + 1 == p->std_prelude || d->module + 1 == p->prelude)
            return false;
        TypeClass k = type_class(c, t);
        if (k != TC_PLAIN && k != TC_MANAGED)
            return false;
        if (hides_fields(c, file, t, PI_PLAIN))
            return true;
        for (uint32_t i = 0; i < d->count; i++)
            if (hidden_kind_rec(c, file, p->fields.items[d->first + i].type, depth + 1))
                return true;
        return false;
    }
    case TY_ENUM: {
        const Decl *d = decl_get(c, type_decl(c, t));
        TypeClass k = type_class(c, t);
        if (d->base || (k != TC_PLAIN && k != TC_MANAGED) || d->module + 1 == p->std_prelude
            || d->module + 1 == p->prelude)
            return false;
        for (uint32_t v = 0; v < d->count; v++) {
            const Variant *var = &p->variants.items[d->first + v];
            for (uint32_t f = 0; f < var->field_count; f++)
                if (hidden_kind_rec(c, file, p->fields.items[var->first_field + f].type, depth + 1))
                    return true;
        }
        return false;
    }
    case TY_DISTINCT:
        return hidden_kind_rec(c, file, type_underlying(c, t), depth + 1);
    case TY_ARRAY: case TY_OPTIONAL:
        return hidden_kind_rec(c, file, type_elem(c, t), depth + 1);
    case TY_ERRUNION:
        return hidden_kind_rec(c, file, type_err(c, t), depth + 1)
               || hidden_kind_rec(c, file, type_elem(c, t), depth + 1);
    case TY_TUPLE:
        for (uint32_t i = 0; i < type_list_len(c, t); i++)
            if (hidden_kind_rec(c, file, type_list(c, t)[i], depth + 1))
                return true;
        return false;
    default:
        return false;
    }
}

bool type_hidden_kind(Compiler *c, uint32_t file, TypeId t)
{
    if (file == FILE_ANY || file == FILE_NONE)
        return false;
    return hidden_kind_rec(c, file, t, 0);
}

bool satisfies(Compiler *c, uint32_t file, TypeId t, TypeId iface)
{
    return sat(c, file, t, iface, 0);
}

bool type_clone_declared(Compiler *c, TypeId t)
{
    Sym clone = intern(&c->names, "clone", 5);
    U32Map seen = { 0 };
    Vec(TypeId) stack = { 0 };
    vec_push(&c->arena, &stack, t);
    while (stack.len) {
        TypeId u = stack.items[--stack.len];
        if (!u || u == TY_ERROR || !u32map_put(&c->arena, &seen, u, 1))
            continue;
        const Type *ty = type_get(c, u);
        switch ((TypeKind)ty->kind) {
        case TY_ARRAY: case TY_OPTIONAL:
            vec_push(&c->arena, &stack, ty->a);
            break;
        case TY_TUPLE:
            for (uint32_t i = 0; i < type_list_len(c, u); i++)
                vec_push(&c->arena, &stack, type_list(c, u)[i]);
            break;
        case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: {
            const Decl *d = decl_get(c, ty->a);
            /* A distinct type has only the methods declared for it, not
             * those of the type it is over (3.3, 8.5). */
            if (lookup_method(c, d->generic ? d->generic : ty->a, clone))
                return true;
            break;
        }
        default:
            break;
        }
    }
    return false;
}

/* ---- Names of the predeclared interfaces' functions ---------------------------------- */

/* The functions of predeclared interface pi that a user type may declare:
 * a constraint by it reaches the methods of these names. */
static const char *pred_fn_name(uint32_t pi)
{
    switch ((PredIface)pi) {
    case PI_EQ: return "eq";
    case PI_ORD: return "cmp";
    case PI_HASH: return "hash";
    case PI_CLONE: return "clone";
    case PI_FORMAT: return "format";
    case PI_ENCODE: return "encode";
    case PI_DECODE: return "decode";
    case PI_ITERATOR: return "next";
    case PI_INDEX: return "at";
    case PI_INDEX_MUT: return "at_mut";
    case PI_CANCEL: return "cancelled";
    case PI_LEN: return "len";
    case PI_CONTAINS: return "contains";
    case PI_SPLIT_AT: case PI_SPLIT_AT_MUT: return "split_at";
    default: return NULL;
    }
}


/* ---- Dynamic dispatch (8.6) --------------------------------------------------------- */

static int cmp_decl(const void *a, const void *b)
{
    DeclId x = *(const DeclId *)a, y = *(const DeclId *)b;
    return (x > y) - (x < y);
}

uint32_t iface_own_methods(Compiler *c, TypeId iface, const Sym **names)
{
    IfaceInfo *in = iface_info(c, iface);
    if (!in->own_done) {
        const Type *t = type_get(c, iface);
        if (t->flags & TYF_PRED) {
            const char *nm = t->n == PI_FORMAT ? "format" : t->n == PI_ITERATOR ? "next"
                             : t->n == PI_ENCODE && c->prog->encoder_decl ? "encode"
                             : t->n == PI_LEN ? "len" : t->n == PI_CONTAINS ? "contains"
                             : t->n == PI_SPLIT_AT || t->n == PI_SPLIT_AT_MUT ? "split_at" : NULL;
            in->own = arena_alloc(&c->arena, sizeof *in->own);
            if (nm) {
                in->own[0] = intern(&c->names, nm, strlen(nm));
                in->nown = 1;
            }
        } else {
            DeclId id = t->a;
            program_resolve_decl(c, id);
            Decl *ip = decl_get(c, id);
            DeclId *buf = arena_alloc(&c->arena, (ip->methods.count + 1) * sizeof *buf);
            uint32_t n = 0;
            for (uint32_t i = 0; i < ip->methods.cap; i++)
                if (ip->methods.keys[i])
                    buf[n++] = ip->methods.vals[i];
            /* Declaration order: the order in which they were collected. */
            qsort(buf, n, sizeof *buf, cmp_decl);
            in = iface_info(c, iface);
            in->own = arena_alloc(&c->arena, (n + 1) * sizeof *in->own);
            for (uint32_t i = 0; i < n; i++)
                in->own[i] = decl_get(c, buf[i])->name;
            in->nown = n;
        }
        in->own_done = true;
    } else if (c->cur_unit && !(type_get(c, iface)->flags & TYF_PRED)) {
        decl_get(c, type_get(c, iface)->a);
    }
    *names = in->own;
    return in->nown;
}

bool dyn_upcast_step(Compiler *c, TypeId from, TypeId to, TypeId *via, uint32_t *idx)
{
    if (from == to)
        return false;
    IfaceInfo *in = iface_closure(c, from);
    uint32_t j;
    if (!u32map_get(&in->index, to, &j) || j < 2)
        return false;
    *via = in->members[in->parent[j - 1]];
    *idx = in->inc_index[j - 1];
    return true;
}

/* The position of method `name` among iface's own (iface_own_methods),
 * or UINT32_MAX. */
static uint32_t own_position(Compiler *c, TypeId iface, Sym name)
{
    const Sym *own;
    uint32_t n = iface_own_methods(c, iface, &own);
    IfaceInfo *in = iface_info(c, iface);
    if (!in->own_pos.cap && n) {
        for (uint32_t i = 0; i < n; i++)
            u32map_put(&c->arena, &in->own_pos, own[i], i + 1);
    }
    uint32_t v;
    return u32map_get(&in->own_pos, name, &v) ? v - 1 : UINT32_MAX;
}

int dyn_call_step(Compiler *c, TypeId iface, Sym name, TypeId *next, uint32_t *idx, uint32_t *slot)
{
    TypeId d = 0;
    uint32_t v = declarer(c, iface, name, &d);
    IfaceInfo *in = iface_info(c, iface);
    if (v == DECL_OWN) {
        /* Only `format` and `next` of the predeclared interfaces have slots. */
        uint32_t pos = own_position(c, iface, name);
        if (pos == UINT32_MAX)
            return -1;
        *slot = in->ndirect + pos;
        return 1;
    }
    if (v == DECL_NONE || v >= in->ndirect)
        return -1;
    *next = in->direct[v];
    *idx = v;
    return 0;
}

static const char *dyn_incompatible_own(Compiler *c, TypeId iface)
{
    const Type *t = type_get(c, iface);
    if (t->flags & TYF_PRED) {
        switch ((PredIface)t->n) {
        case PI_EQ: return "`eq` takes `Self` as a parameter";
        case PI_ORD: return "`cmp` takes `Self` as a parameter";
        case PI_CLONE: return "`clone` returns `Self`";
        case PI_ENCODE: return "`encode` has its own generic encoder parameter";
        case PI_DECODE: return "`decode` has no receiver";
        default: return NULL;
        }
    }
    const Sym *names;
    uint32_t nm = iface_own_methods(c, iface, &names);
    for (uint32_t i = 0; i < nm; i++) {
        IfaceMethod a, b;
        if (own_method(c, iface, TY_I8, names[i], &a) <= 0 || own_method(c, iface, TY_U8, names[i], &b) <= 0)
            continue;
        if (a.decl && decl_get(c, a.decl)->ntparams > decl_get(c, a.decl)->nprefix)
            return "one of its methods has its own generic parameters";
        if (!a.has_self)
            return "one of its functions has no receiver";
        if (type_fn_param_mode(c, a.type, 0) == PM_MOVE)
            return "one of its methods takes `move self`";
        if (type_fn_ret(c, a.type) != type_fn_ret(c, b.type))
            return "one of its methods returns `Self`";
        for (uint32_t p = 1; p < type_fn_param_count(c, a.type); p++)
            if (type_fn_param(c, a.type, p) != type_fn_param(c, b.type, p))
                return "one of its methods takes `Self` as a parameter";
    }
    return NULL;
}

/* The reason of the first interface of iface's include set, depth first
 * (itself, then its includes as listed), whose own methods have property
 * `which` (own decides it for one interface), or NULL. Each interface is
 * decided once (explicit stack, memoized per interface). */
static const char *iface_any(Compiler *c, TypeId iface, int which, const char *(*own)(Compiler *, TypeId))
{
    struct DFrame { IfaceInfo *in; uint32_t k; };
    Vec(struct DFrame) st = { 0 };
    uint32_t limit = c->prog->decls.len + 2;
    const char *ret = NULL;
    bool returning = false;
    vec_push(&c->arena, &st, ((struct DFrame){ iface_info(c, iface), UINT32_MAX }));
    while (st.len) {
        struct DFrame *f = &st.items[st.len - 1];
        IfaceInfo *in = f->in;
        if (c->cur_unit && in->why_unit[which] != c->cur_unit + 1) {
            in->why_state[which] = 0;
            in->why_unit[which] = c->cur_unit + 1;
        }
        if (returning) {
            returning = false;
            if (ret) {
                in->why[which] = ret;
                in->why_state[which] = 2;
                st.len--;
                returning = true;
                continue;
            }
            f->k++;
        } else if (f->k == UINT32_MAX) {
            if (in->why_state[which]) {
                ret = in->why[which];
                returning = true;
                st.len--;
                continue;
            }
            const char *why = own(c, in->iface);
            if (why) {
                in->why[which] = ret = why;
                in->why_state[which] = 2;
                returning = true;
                st.len--;
                continue;
            }
            f->k = 0;
        }
        if (f->k < in->ndirect && st.len < limit) {
            TypeId next = in->direct[f->k];
            vec_push(&c->arena, &st, ((struct DFrame){ iface_info(c, next), UINT32_MAX }));
            continue;
        }
        in->why[which] = NULL;
        in->why_state[which] = 1;
        ret = NULL;
        returning = true;
        st.len--;
    }
    return ret;
}

const char *dyn_incompatible(Compiler *c, TypeId iface)
{
    return iface_any(c, iface, WHY_DYN, dyn_incompatible_own);
}

/* ---- Functions of one name (8.1) --------------------------------------------------- */

typedef struct NamedFn {
    Sym name;
    IfaceMethod m;
} NamedFn;

/* Whether two functions of one name are one function (8.1): the same
 * signature with the interfaces' arguments put in, markers and clauses
 * included, their own parameters compared by position. */
static bool same_function(Compiler *c, TypeId self, const IfaceMethod *a, const IfaceMethod *b)
{
    TypeId sig;
    return a->purity == b->purity && method_align(c, self, a, b, true, &sig) && sig == a->type;
}

/* The name of a function that the n interfaces, with those they include,
 * declare twice with signatures that differ, or 0. */
static Sym functions_differ(Compiler *c, const TypeId *ifaces, uint32_t n, TypeId self)
{
    Vec(NamedFn) fns = { 0 };
    U32Map seen = { 0 };
    for (uint32_t i = 0; i < n; i++) {
        if (type_kind(c, ifaces[i]) != TY_IFACE)
            continue;
        const TypeId *mem;
        uint32_t nm = iface_members(c, ifaces[i], &mem);
        for (uint32_t j = 0; j < nm; j++) {
            TypeId mi = mem[j];
            if (!u32map_put(&c->arena, &seen, mi, 1))
                continue;
            const Type *mt = type_get(c, mi);
            Vec(Sym) names = { 0 };
            if (mt->flags & TYF_PRED) {
                const char *nmx = pred_fn_name((uint32_t)mt->n);
                if (nmx)
                    vec_push(&c->arena, &names, intern(&c->names, nmx, strlen(nmx)));
            } else {
                const Decl *ip = decl_get(c, mt->a);
                for (uint32_t k = 0; k < ip->methods.cap; k++)
                    if (ip->methods.keys[k])
                        vec_push(&c->arena, &names, ip->methods.keys[k]);
            }
            for (uint32_t k = 0; k < names.len; k++) {
                NamedFn f = { names.items[k], { 0 } };
                if (own_method(c, mi, self, f.name, &f.m) <= 0)
                    continue;
                for (uint32_t q = 0; q < fns.len; q++)
                    if (fns.items[q].name == f.name && !same_function(c, self, &fns.items[q].m, &f.m))
                        return f.name;
                vec_push(&c->arena, &fns, f);
            }
            nm = iface_members(c, ifaces[i], &mem);
        }
    }
    return 0;
}

void check_same_name_functions(Compiler *c)
{
    Program *p = c->prog;
    for (DeclId d = 1; d < p->decls.len; d++) {
        const Decl *dp = decl_get(c, d);
        if (dp->generic || dp->recursive || !file_ast(c, dp->file) || c->files.items[dp->file]->generated)
            continue;
        if (dp->kind == DK_INTERFACE) {
            TypeId *args = arena_alloc(&c->arena, (dp->ntparams + 1) * sizeof *args);
            for (uint32_t i = 0; i < dp->ntparams; i++)
                args[i] = type_param(c, d, i);
            TypeId it = type_iface(c, d, 0, args, dp->ntparams);
            Sym nm = functions_differ(c, &it, 1, type_param(c, d, dp->ntparams));
            dp = decl_get(c, d);
            if (nm)
                diag_at(c, file_ast(c, dp->file), dp->node, "duplicate-declaration",
                        "interface `%s` has two functions `%s` whose signatures differ: no type could conform "
                        "to it", sym_text(&c->names, dp->name), sym_text(&c->names, nm));
        }
        for (uint32_t i = 0; i < decl_get(c, d)->ntparams; i++) {
            dp = decl_get(c, d);
            TParam tp = dp->tparams[i];
            if (tp.const_type || tp.nbounds < 2 || !tp.node)
                continue;
            if (dp->kind == DK_FN && dp->owner && i < dp->nprefix) {
                /* A method's prefix under the constraints of its type
                 * alone is reported at the type; an interface's is its
                 * own and Self. */
                const Decl *op = decl_get(c, dp->owner);
                if (op->kind == DK_INTERFACE || (i < op->ntparams && op->tparams[i].nbounds == tp.nbounds))
                    continue;
            }
            Sym nm = functions_differ(c, tp.bounds, tp.nbounds, type_param(c, d, i));
            dp = decl_get(c, d);
            if (nm)
                diag_at(c, file_ast(c, dp->file), tp.node, "duplicate-declaration",
                        "the constraints of `%s` name two functions `%s` whose signatures differ: no type "
                        "could conform to both", sym_text(&c->names, tp.name), sym_text(&c->names, nm));
        }
    }
}
