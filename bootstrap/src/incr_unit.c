/* The cache of declaration checks (incr.h; DESIGN.md 9.5).
 *
 * A *unit* is what the build log names in a `check` event: a module-level
 * declaration, with the methods the compiler derived for a type
 * (derive.c) in the type's unit. Each unit this run could check has a key
 * (unit_key): its source, the check interfaces of its own declarations,
 * and the names its files can see. Under the key the cache holds records
 * of earlier checks, each with the declarations the check read and their
 * check interfaces then (its *dependencies*), and what the check produced:
 * its diagnostics, the instantiations it used, and what lowering found in
 * it. A record holds when every dependency still names a declaration
 * with the same check interface; the unit is then not checked again, and
 * the record is replayed.
 *
 * Every read of a declaration while a unit is checked or lowered goes
 * through decl_get, which reports it here (incr_touch). A declaration's
 * *check interface* (ci_shallow) is everything a check of another
 * declaration can read from it, and its deep interface also covers the
 * declarations that one names (deep_cis), so that answers memoized by
 * one unit's check (type layouts, conformance) and reused by another's are
 * covered as well. */
#define _POSIX_C_SOURCE 200809L

#include "incr_internal.h"

#include <stdio.h>
#include <stdlib.h>

#include "check_internal.h"
#include "cname.h"
#include "types.h"

/* ---- Small helpers ---------------------------------------------------------------- */

void *incr_xcalloc(size_t n, size_t size)
{
    void *p = calloc(n ? n : 1, size);
    if (!p)
        fatal("out of memory");
    return p;
}

Hash incr_id_hash(const char *m, size_t ml, const char *k, size_t kl)
{
    Hasher h;
    hasher_init(&h, 41);
    hasher_str(&h, m, ml);
    hasher_str(&h, k, kl);
    return hasher_done(&h);
}

void incr_hmap_put(HMap *m, Hash k, uint32_t v)
{
    if (hash_zero(k))
        k.lo = 1;
    if ((m->len + 1) * 2 > m->cap) {
        uint32_t cap = m->cap ? m->cap * 2 : 256;
        Hash *keys = incr_xcalloc(cap, sizeof *keys);
        uint32_t *vals = incr_xcalloc(cap, sizeof *vals);
        for (uint32_t i = 0; i < m->cap; i++) {
            if (hash_zero(m->keys[i]))
                continue;
            uint32_t j = (uint32_t)m->keys[i].lo & (cap - 1);
            while (!hash_zero(keys[j]))
                j = (j + 1) & (cap - 1);
            keys[j] = m->keys[i];
            vals[j] = m->vals[i];
        }
        free(m->keys);
        free(m->vals);
        m->keys = keys;
        m->vals = vals;
        m->cap = cap;
    }
    uint32_t j = (uint32_t)k.lo & (m->cap - 1);
    while (!hash_zero(m->keys[j])) {
        if (hash_eq(m->keys[j], k)) {
            if (m->vals[j] != v)
                m->vals[j] = HMAP_AMBIGUOUS;
            return;
        }
        j = (j + 1) & (m->cap - 1);
    }
    m->keys[j] = k;
    m->vals[j] = v;
    m->len++;
}

/* The value, 0 if absent. */
uint32_t incr_hmap_get(const HMap *m, Hash k)
{
    if (hash_zero(k))
        k.lo = 1;
    if (!m->cap)
        return 0;
    uint32_t j = (uint32_t)k.lo & (m->cap - 1);
    while (!hash_zero(m->keys[j])) {
        if (hash_eq(m->keys[j], k))
            return m->vals[j];
        j = (j + 1) & (m->cap - 1);
    }
    return 0;
}

void incr_hmap_free(HMap *m)
{
    free(m->keys);
    free(m->vals);
    *m = (HMap){ 0 };
}

static bool is_prelude_module(Compiler *c, ModuleId m)
{
    return m + 1 == c->prog->prelude || m + 1 == c->prog->std_prelude;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static int cmp_hash(const void *a, const void *b)
{
    const Hash *x = a, *y = b;
    if (x->hi != y->hi)
        return x->hi < y->hi ? -1 : 1;
    if (x->lo != y->lo)
        return x->lo < y->lo ? -1 : 1;
    return 0;
}

/* The tokens of an item, by byte range: [first, end) indexes. */
static void token_range(Compiler *c, uint32_t file, uint32_t start, uint32_t end, uint32_t *first,
                        uint32_t *last)
{
    struct Incr *in = c->incr;
    *first = *last = 0;
    if (file >= in->ntoks || !in->toks[file].items)
        return;
    const TokenList *tl = &in->toks[file];
    uint32_t lo = 0, hi = tl->len;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (tl->items[mid].start < start)
            lo = mid + 1;
        else
            hi = mid;
    }
    uint32_t e = lo;
    while (e < tl->len && tl->items[e].start < end && tl->items[e].kind != T_EOF)
        e++;
    *first = lo;
    *last = e;
}

/* Hashes the tokens of [start, end) of a file, leaving out [skip0, skip1),
 * with or without their positions. */
static void hash_tokens2(Compiler *c, Hasher *h, uint32_t file, uint32_t start, uint32_t end, uint32_t skip0,
                         uint32_t skip1, uint32_t skip2, uint32_t skip3, bool positions)
{
    uint32_t a, b;
    token_range(c, file, start, end, &a, &b);
    if (a == b) {
        hasher_u32(h, 0);
        return;
    }
    const TokenList *tl = &c->incr->toks[file];
    const SourceFile *f = c->files.items[file];
    uint32_t n = 0;
    for (uint32_t i = a; i < b; i++) {
        const Token *t = &tl->items[i];
        if ((t->start >= skip0 && t->start < skip1) || (t->start >= skip2 && t->start < skip3))
            continue;
        uint32_t head[4] = { t->kind | (uint32_t)t->flags << 8, t->len, positions ? t->line : 0,
                             positions ? t->col : 0 };
        hasher_bytes(h, head, sizeof head);
        hasher_bytes(h, f->text + t->start, t->len);
        n++;
    }
    hasher_u32(h, n);
    /* The doc comments in the range: a declaration's source, but no part
     * of a check interface (spec 10.3), which hashes no positions. */
    for (uint32_t i = 0; i < tl->ndocs && positions; i++) {
        const DocLine *d = &tl->docs[i];
        if (d->next_tok < a || d->next_tok >= b)
            continue;
        hasher_u32(h, positions ? d->line : 0);
        hasher_str(h, (const char *)f->text + d->start, d->len);
    }
}

static void hash_tokens(Compiler *c, Hasher *h, uint32_t file, uint32_t start, uint32_t end, uint32_t skip0,
                        uint32_t skip1, bool positions)
{
    hash_tokens2(c, h, file, start, end, skip0, skip1, 0, 0, positions);
}

static Span item_span(Compiler *c, DeclId d)
{
    Decl *dp = &c->prog->decls.items[d];
    const Ast *ast = file_ast(c, dp->file);
    return ast_span(ast, dp->item);
}

/* ---- Type hashes and edges ------------------------------------------------------- */

/* How a constructed type's fields are read: a and n are a type, a
 * declaration or a raw number; the list holds types, except the modes
 * of a FN. */
enum { F_RAW, F_TYPE, F_DECL };

static int a_mode(uint8_t kind)
{
    switch ((TypeKind)kind) {
    case TY_TUPLE: case TY_TARGS: case TY_CEXPR:
        return F_RAW;
    case TY_STRUCT: case TY_ENUM: case TY_UNION: case TY_DISTINCT: case TY_PAYLOAD: case TY_PARAM:
    case TY_IFACE: case TY_CLOSARG:
        return F_DECL;
    case TY_VAR:
        return F_RAW;
    default:
        return F_TYPE;
    }
}

static int n_mode(uint8_t kind, uint8_t flags)
{
    if (kind == TY_ERRUNION)
        return F_TYPE;
    if ((kind == TY_ARRAY || kind == TY_VECTOR || kind == TY_MATRIX) && (flags & TYF_PLEN))
        return F_TYPE;
    return F_RAW;
}

static bool list_is_type(uint8_t kind, uint32_t i)
{
    return kind != TY_FN || i == 0 || (i & 1);
}

static Hash decl_ident(Compiler *c, UnitState *s, DeclId d);

static void th_reserve(Compiler *c, UnitState *s)
{
    uint32_t need = c->types->types.len;
    if (need <= s->th_cap)
        return;
    uint32_t cap = s->th_cap ? s->th_cap : 1024;
    while (cap < need)
        cap *= 2;
    Hash *th = incr_xcalloc(cap, sizeof *th);
    uint8_t *ok = incr_xcalloc(cap, 1);
    if (s->th_cap) {
        memcpy(th, s->th, s->th_cap * sizeof *th);
        memcpy(ok, s->th_ok, s->th_cap);
    }
    free(s->th);
    free(s->th_ok);
    s->th = th;
    s->th_ok = ok;
    s->th_cap = cap;
}

/* A type's hash: its structure, with declarations by identity. */
static Hash type_ci(Compiler *c, UnitState *s, TypeId t)
{
    th_reserve(c, s);
    if (s->th_ok[t])
        return s->th[t];
    Hasher h;
    hasher_init(&h, 43);
    const Type ty = *type_get(c, t);
    hasher_u32(&h, ty.kind);
    if (ty.kind >= TY_FIRST_CONSTRUCTED) {
        hasher_u32(&h, ty.flags);
        switch (a_mode(ty.kind)) {
        case F_TYPE: hasher_hash(&h, type_ci(c, s, ty.a)); break;
        case F_DECL: hasher_hash(&h, ty.a ? decl_ident(c, s, ty.a) : (Hash){ 0, 0 }); break;
        default: hasher_u32(&h, ty.a); break;
        }
        if (n_mode(ty.kind, ty.flags) == F_TYPE)
            hasher_hash(&h, type_ci(c, s, (TypeId)ty.n));
        else
            hasher_u64(&h, ty.n);
        uint32_t len = type_list_len(c, t);
        hasher_u32(&h, len);
        for (uint32_t i = 0; i < len; i++) {
            uint32_t x = type_list(c, t)[i];
            if (list_is_type(ty.kind, i))
                hasher_hash(&h, type_ci(c, s, x));
            else
                hasher_u32(&h, x);
        }
    }
    Hash r = hasher_done(&h);
    th_reserve(c, s);
    s->th[t] = r;
    s->th_ok[t] = 1;
    return r;
}

/* A declaration's identity: its module and key, or for an instantiation
 * of a generic type, the generic's and the arguments. */
static Hash decl_ident(Compiler *c, UnitState *s, DeclId d)
{
    Decl *dp = &c->prog->decls.items[d];
    if (dp->generic) {
        Hasher h;
        hasher_init(&h, 47);
        hasher_hash(&h, decl_ident(c, s, dp->generic));
        uint32_t n = c->prog->decls.items[dp->generic].ntparams;
        for (uint32_t i = 0; i < n; i++)
            hasher_hash(&h, type_ci(c, s, dp->targs[i]));
        return hasher_done(&h);
    }
    if (d < s->ndecl)
        return s->idh[d];
    Hash z = { d, 0x5eed };
    return z;
}

static void add_edge(Compiler *c, UnitState *s, DeclId from, DeclId to)
{
    while (to && c->prog->decls.items[to].generic)
        to = c->prog->decls.items[to].generic;
    if (s->ext || !to || to >= s->ndecl || to == from || s->dstamp[to] == from)
        return;
    s->dstamp[to] = from;
    vec_push(&c->arena, &s->efrom, from);
    vec_push(&c->arena, &s->eto, to);
}

/* Adds an edge from d to every declaration type t names. */
static void type_edges(Compiler *c, UnitState *s, DeclId d, TypeId t)
{
    if (t < TY_FIRST_CONSTRUCTED || s->ext)
        return;
    if (t >= s->type_stamp_cap) {
        uint32_t cap = s->type_stamp_cap ? s->type_stamp_cap : 1024;
        while (cap <= t || cap < c->types->types.len)
            cap *= 2;
        uint32_t *st = incr_xcalloc(cap, sizeof *st);
        if (s->type_stamp_cap)
            memcpy(st, s->type_stamp, s->type_stamp_cap * sizeof *st);
        free(s->type_stamp);
        s->type_stamp = st;
        s->type_stamp_cap = cap;
    }
    if (s->type_stamp[t] == d)
        return;
    s->type_stamp[t] = d;
    const Type ty = *type_get(c, t);
    switch (a_mode(ty.kind)) {
    case F_TYPE:
        type_edges(c, s, d, ty.a);
        break;
    case F_DECL:
        if (ty.a) {
            add_edge(c, s, d, ty.a);
            const Decl *tp = &c->prog->decls.items[ty.a];
            if (tp->generic)
                for (uint32_t i = 0; i < c->prog->decls.items[tp->generic].ntparams; i++)
                    type_edges(c, s, d, tp->targs[i]);
        }
        break;
    default:
        break;
    }
    if (n_mode(ty.kind, ty.flags) == F_TYPE)
        type_edges(c, s, d, (TypeId)ty.n);
    uint32_t len = type_list_len(c, t);
    for (uint32_t i = 0; i < len; i++)
        if (list_is_type(ty.kind, i))
            type_edges(c, s, d, type_list(c, t)[i]);
}

static void ci_type(Compiler *c, UnitState *s, Hasher *h, DeclId d, TypeId t)
{
    hasher_hash(h, type_ci(c, s, t));
    type_edges(c, s, d, t);
}

static void ci_decl_ref(Compiler *c, UnitState *s, Hasher *h, DeclId from, DeclId d)
{
    if (!d) {
        hasher_u32(h, 0);
        return;
    }
    hasher_hash(h, decl_ident(c, s, d));
    add_edge(c, s, from, d);
}

/* ---- Check interfaces -------------------------------------------------------------- */

static void hash_big(Hasher *h, Big b)
{
    hasher_u32(h, b.neg);
    hasher_u32(h, b.n);
    hasher_bytes(h, b.d, b.n * sizeof *b.d);
}

static void hash_value(Compiler *c, Hasher *h, const ConstValue *v)
{
    hasher_u32(h, v->kind | (uint32_t)v->neg << 8);
    hasher_bytes(h, &v->mag, sizeof v->mag);
    uint64_t fb;
    memcpy(&fb, &v->f, sizeof fb);
    hasher_u64(h, fb);
    if (v->str)
        incr_hash_cstr(h, sym_text(&c->names, v->str));
    else
        hasher_u32(h, 0);
    hasher_u32(h, v->nelems);
    for (uint32_t i = 0; i < v->nelems; i++)
        hash_value(c, h, &v->elems[i]);
}

static void ci_field(Compiler *c, UnitState *s, Hasher *h, DeclId d, uint32_t fi)
{
    Program *p = c->prog;
    const Field *f = &p->fields.items[fi];
    incr_hash_cstr(h, f->name ? sym_text(&c->names, f->name) : "");
    hasher_u32(h, f->pub | (uint32_t)(f->default_value != 0) << 1 | (uint32_t)f->deprecated << 2);
    hasher_u32(h, f->align);
    ci_type(c, s, h, d, f->type);
    CheckResult *r = c->check ? c->check->result : NULL;
    if (r && fi < r->nfields && r->field_default) {
        hash_value(c, h, &r->field_default[fi]);
        hasher_u32(h, r->field_call && r->field_call[fi] != NULL);
    }
}

/* A private field as another module sees it (spec 10.3): a marker, its
 * default, and for a scalar its kind only, since the size it gives its
 * struct is in the struct's layout. The kind is what a format
 * specification applies to. */
static void ci_private_field(Compiler *c, UnitState *s, Hasher *h, DeclId d, uint32_t fi)
{
    Program *p = c->prog;
    const Field *f = &p->fields.items[fi];
    hasher_u32(h, 0x9e1u | (uint32_t)(f->default_value != 0) << 16);
    hasher_u32(h, f->align);
    TypeId t = f->type;
    uint32_t cat = type_is_integer(t) ? 1 : type_is_float(t) ? 2 : t == TY_BOOL ? 3 : t == TY_CHAR ? 4
                 : t == TY_STR ? 5 : 0;
    hasher_u32(h, cat);
    if (!cat)
        ci_type(c, s, h, d, t);
    CheckResult *r = c->check ? c->check->result : NULL;
    if (r && fi < r->nfields && r->field_default) {
        hash_value(c, h, &r->field_default[fi]);
        hasher_u32(h, r->field_call && r->field_call[fi] != NULL);
    }
}

typedef struct NamedDecl {
    const char *name;
    DeclId d;
} NamedDecl;

static int cmp_named(const void *a, const void *b)
{
    return strcmp(((const NamedDecl *)a)->name, ((const NamedDecl *)b)->name);
}

/* What a check of another declaration can read from declaration d: its
 * kind, signature or definition, values, attributes and tokens, with the
 * declarations those name as edges. A function's body is left out. */
/* Which interface ci_shallow hashes: what its module reads, what other
 * modules read (spec 10.3), or what the unit's own key covers. */
enum { CI_FULL, CI_EXT, CI_SELF };

/* The body a function was written with, under the wrappers that its
 * decorators made (decorate.c wrap): a block holding one call whose last
 * argument is a literal, all at the decorator's span. */
static NodeId written_body(const Ast *ast, NodeId b)
{
    for (;;) {
        const Node *bn = ast_node(ast, b);
        if (bn->kind != N_BLOCK || ast_list_len(ast, bn->a) != 1)
            return b;
        const Node *st = ast_node(ast, ast_list(ast, bn->a)[0]);
        if ((st->kind != N_RETURN && st->kind != N_EXPR_STMT) || !st->a)
            return b;
        const Node *call = ast_node(ast, st->a);
        uint32_t na = call->kind == N_CALL ? ast_list_len(ast, call->b) : 0;
        if (!na)
            return b;
        NodeId lit = ast_list(ast, call->b)[na - 1];
        Span ls = ast_span(ast, lit), bs = ast_span(ast, b);
        if (ast_node(ast, lit)->kind != N_FN_LIT || ls.start != bs.start || ls.end != bs.end
            || ls.file != bs.file || !ast_node(ast, lit)->c)
            return b;
        b = ast_node(ast, lit)->c;
    }
}

static Hash ci_shallow(Compiler *c, UnitState *s, DeclId d, int mode)
{
    bool ext = mode == CI_EXT;
    Program *p = c->prog;
    Decl *dp = &p->decls.items[d];
    struct CheckState *cs = c->check;
    Hasher h;
    bool hides = false;
    hasher_init(&h, 53);
    hasher_hash(&h, s->idh[d]);
    hasher_u32(&h, dp->kind | (uint32_t)dp->attrs << 8 | (uint32_t)dp->pub << 24
                       | (uint32_t)dp->recursive << 25);
    ci_decl_ref(c, s, &h, d, dp->owner);
    hasher_u32(&h, dp->ntparams);
    hasher_u32(&h, dp->nprefix);
    for (uint32_t i = 0; i < dp->ntparams && dp->tparams; i++) {
        const TParam *tp = &dp->tparams[i];
        incr_hash_cstr(&h, tp->name ? sym_text(&c->names, tp->name) : "");
        ci_type(c, s, &h, d, tp->const_type);
        hasher_u32(&h, tp->nbounds | ((uint32_t)tp->scoped << 31));
        for (uint32_t b = 0; b < tp->nbounds; b++)
            ci_type(c, s, &h, d, tp->bounds[b]);
    }
    ci_type(c, s, &h, d, dp->type);
    ci_type(c, s, &h, d, dp->base);
    hasher_u32(&h, dp->count);
    switch ((DeclKind)dp->kind) {
    case DK_FN:
        hasher_u32(&h, dp->specializations.count);
        for (DeclId e = dp->same_name_next; e; e = decl_get(c, e)->same_name_next) {
            const Decl *body = decl_get(c, e);
            if (!body->specialization_name)
                continue;
            ci_decl_ref(c, s, &h, d, e);
            ci_type(c, s, &h, d, body->specialization_key);
        }
        for (uint32_t i = 0; i < dp->count; i++) {
            const Param *pa = &p->params.items[dp->first + i];
            hasher_u32(&h, pa->mode | (uint32_t)pa->is_self << 4 | (uint32_t)pa->pack << 5);
            ci_type(c, s, &h, d, pa->type);
        }
        break;
    case DK_STRUCT: case DK_UNION:
        hasher_u32(&h, dp->align);
        hasher_u32(&h, dp->wg_max_threads);
        hasher_u32(&h, dp->wg_min_blocks);
        for (uint32_t i = 0; i < dp->count; i++) {
            if (ext && !p->fields.items[dp->first + i].pub) {
                ci_private_field(c, s, &h, d, dp->first + i);
                hides = true;
            } else {
                ci_field(c, s, &h, d, dp->first + i);
            }
        }
        if (ext && !dp->ntparams) {
            /* The rest of the type summary. */
            uint64_t size = 0, align = 0;
            bool laid = type_layout(c, dp->type, &size, &align);
            hasher_u64(&h, laid ? size : UINT64_MAX);
            hasher_u64(&h, laid ? align : UINT64_MAX);
            hasher_u32(&h, type_class(c, dp->type) | (uint32_t)type_sendable(c, dp->type) << 4
                               | (uint32_t)type_needs_drop(c, dp->type) << 5);
        }
        break;
    case DK_ENUM:
        for (uint32_t v = 0; v < dp->count; v++) {
            const Variant *var = &p->variants.items[dp->first + v];
            incr_hash_cstr(&h, sym_text(&c->names, var->name));
            hasher_u32(&h, var->payload | (uint32_t)var->deprecated << 2 | (uint32_t)var->valued << 3);
            hasher_bytes(&h, &var->value, sizeof var->value);
            hasher_u32(&h, var->field_count);
            for (uint32_t f = 0; f < var->field_count; f++)
                ci_field(c, s, &h, d, var->first_field + f);
        }
        break;
    case DK_INTERFACE:
        hasher_u32(&h, dp->nincludes);
        for (uint32_t i = 0; i < dp->nincludes; i++)
            ci_type(c, s, &h, d, dp->includes[i]);
        break;
    case DK_CONST: case DK_LET: case DK_VAR: case DK_ONCE_LET: case DK_TASK_LOCAL:
        hasher_u32(&h, cs && d < cs->ndecls && cs->decl_input && cs->decl_input[d]);
        if (cs && d < cs->ndecls) {
            if (cs->result && cs->result->decl_const)
                hash_value(c, &h, &cs->result->decl_const[d]);
            if (cs->decl_bad)
                hasher_u32(&h, cs->decl_bad[d]);
            if (cs->decl_exact && type_is_untyped(dp->type)) {
                const Exact *e = &cs->decl_exact[d];
                hasher_u32(&h, e->is_float | (uint32_t)e->negz << 1);
                hash_big(&h, e->num);
                hash_big(&h, e->den);
            }
        }
        ci_decl_ref(c, s, &h, d, dp->whole);
        hasher_u32(&h, dp->path_len);
        if (dp->path_len)
            hasher_bytes(&h, dp->path, dp->path_len * sizeof *dp->path);
        break;
    default:
        break;
    }
    if (mode != CI_FULL) {
        hasher_u32(&h, dp->drop != 0);
    } else {
        uint32_t ne = s->efrom.len;
        ci_decl_ref(c, s, &h, d, dp->drop);
        if (s->efrom.len > ne)
            vec_push(&c->arena, &s->drop_edges, ne);
    }
    /* The methods, by name; to another module, only its `pub` ones
     * (find_method). */
    bool iface = dp->kind == DK_INTERFACE;
    uint32_t nm = 0;
    for (uint32_t i = 0; i < dp->methods.cap && (iface || mode != CI_SELF); i++)
        nm += dp->methods.keys[i] != 0 && (iface || !ext || p->decls.items[dp->methods.vals[i]].pub);
    hasher_u32(&h, nm);
    if (nm) {
        NamedDecl *ms = incr_xcalloc(nm, sizeof *ms);
        uint32_t k = 0;
        for (uint32_t i = 0; i < dp->methods.cap; i++)
            if (dp->methods.keys[i] && (iface || !ext || p->decls.items[dp->methods.vals[i]].pub))
                ms[k++] = (NamedDecl){ sym_text(&c->names, dp->methods.keys[i]), dp->methods.vals[i] };
        qsort(ms, nm, sizeof *ms, cmp_named);
        /* A method has an entry of its own (spec 10.3): a type's entry
         * names its methods, an interface's holds them. Conformance that
         * one unit memoizes and another reuses is decided again in each
         * unit (generics.c, sat), so that it reads the methods itself. */
        for (uint32_t i = 0; i < nm; i++) {
            incr_hash_cstr(&h, ms[i].name);
            if (dp->kind == DK_INTERFACE)
                ci_decl_ref(c, s, &h, d, ms[i].d);
            else
                hasher_hash(&h, ms[i].d ? decl_ident(c, s, ms[i].d) : (Hash){ 0, 0 });
        }
        free(ms);
    }
    /* The tokens, without positions, and without a function's body;
     * to another module, without a type's private fields: its header
     * up to the first field, and each `pub` field. */
    if (hides && dp->item && file_ast(c, dp->file)) {
        const Ast *ast = file_ast(c, dp->file);
        Span sp = ast_span(ast, dp->item);
        const Field *fs = &p->fields.items[dp->first];
        uint32_t end = fs[0].item ? ast_span(ast, fs[0].item).start : sp.end;
        hash_tokens2(c, &h, dp->file, sp.start, end, 0, 0, 0, 0, false);
        for (uint32_t i = 0; i < dp->count; i++)
            if (fs[i].pub && fs[i].item) {
                Span fsp = ast_span(ast, fs[i].item);
                hash_tokens2(c, &h, dp->file, fsp.start, fsp.end, 0, 0, 0, 0, false);
            }
    } else if (dp->item && file_ast(c, dp->file)) {
        const Ast *ast = file_ast(c, dp->file);
        Span sp = ast_span(ast, dp->item);
        uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        if (dp->kind == DK_FN && dp->node) {
            const Node *fn = ast_node(ast, dp->node);
            /* Nor its parameters' names: their modes and types are
             * hashed above. */
            FnRecord pr = ast_fn_record(ast, dp->node);
            uint32_t np = ast_list_len(ast, pr.params);
            if (np) {
                s2 = ast_span(ast, ast_list(ast, pr.params)[0]).start;
                s3 = ast_span(ast, ast_list(ast, pr.params)[np - 1]).end;
            }
            if ((fn->flags & NF_HAS_BODY) && fn->b) {
                Span bs = ast_span(ast, written_body(ast, fn->b));
                s0 = bs.start;
                s1 = bs.end;
            }
        }
        if ((dp->kind == DK_CONST || dp->kind == DK_LET || dp->kind == DK_ONCE_LET) && dp->node
            && ast_node(ast, dp->node)->kind == N_BINDING && ast_node(ast, dp->node)->c) {
            /* Nor a constant's initializer, whose value is hashed above,
             * nor a `once let`'s, whose purity is (spec 10.3). */
            Span is = ast_span(ast, ast_node(ast, dp->node)->c);
            s0 = is.start;
            s1 = is.end;
        }
        hash_tokens2(c, &h, dp->file, sp.start, sp.end, s0, s1, s2, s3, false);
    }
    return hasher_done(&h);
}

/* The deep interfaces: Tarjan's components over the edges, each finished
 * after those it reaches, its hash over its members' and its
 * successors'. */
static void deep_cis(uint32_t n, const uint32_t *efrom, const uint32_t *eto, uint32_t ne, const Hash *shallow,
                     Hash *deep)
{
    uint32_t *start = incr_xcalloc(n + 1, sizeof *start);
    uint32_t *adj = incr_xcalloc(ne + 1, sizeof *adj);
    for (uint32_t e = 0; e < ne; e++)
        start[efrom[e] + 1]++;
    for (uint32_t v = 0; v < n; v++)
        start[v + 1] += start[v];
    uint32_t *fill = incr_xcalloc(n + 1, sizeof *fill);
    memcpy(fill, start, (n + 1) * sizeof *fill);
    for (uint32_t e = 0; e < ne; e++)
        adj[fill[efrom[e]]++] = eto[e];
    free(fill);
    uint32_t *index = incr_xcalloc(n, sizeof *index), *low = incr_xcalloc(n, sizeof *low);
    uint32_t *comp = incr_xcalloc(n, sizeof *comp);
    bool *on = incr_xcalloc(n, sizeof *on);
    uint32_t *stack = incr_xcalloc(n, sizeof *stack), *cstack = incr_xcalloc(n, sizeof *cstack);
    uint32_t *epos = incr_xcalloc(n, sizeof *epos);
    Hash *comp_hash = incr_xcalloc(n + 1, sizeof *comp_hash);
    Hash *scratch = incr_xcalloc(n + ne + 1, sizeof *scratch);
    uint32_t next = 1, sp = 0, csp = 0, ncomp = 0;
    for (uint32_t root = 1; root < n; root++) {
        if (index[root])
            continue;
        cstack[csp++] = root;
        index[root] = low[root] = next++;
        stack[sp++] = root;
        on[root] = true;
        epos[root] = start[root];
        while (csp) {
            uint32_t v = cstack[csp - 1];
            if (epos[v] < start[v + 1]) {
                uint32_t w = adj[epos[v]++];
                if (!index[w]) {
                    index[w] = low[w] = next++;
                    stack[sp++] = w;
                    on[w] = true;
                    epos[w] = start[w];
                    cstack[csp++] = w;
                } else if (on[w] && index[w] < low[v]) {
                    low[v] = index[w];
                }
                continue;
            }
            csp--;
            if (csp) {
                uint32_t u = cstack[csp - 1];
                if (low[v] < low[u])
                    low[u] = low[v];
            }
            if (low[v] != index[v])
                continue;
            /* A component: v and everything above it on the stack. */
            uint32_t id = ++ncomp, first = sp;
            do {
                first--;
                on[stack[first]] = false;
                comp[stack[first]] = id;
            } while (stack[first] != v);
            uint32_t k = 0;
            for (uint32_t i = first; i < sp; i++)
                scratch[k++] = shallow[stack[i]];
            qsort(scratch, k, sizeof *scratch, cmp_hash);
            Hasher h;
            hasher_init(&h, 59);
            hasher_u32(&h, k);
            for (uint32_t i = 0; i < k; i++)
                hasher_hash(&h, scratch[i]);
            k = 0;
            for (uint32_t i = first; i < sp; i++)
                for (uint32_t e = start[stack[i]]; e < start[stack[i] + 1]; e++)
                    if (comp[adj[e]] != id)
                        scratch[k++] = comp_hash[comp[adj[e]]];
            qsort(scratch, k, sizeof *scratch, cmp_hash);
            uint32_t distinct = 0;
            for (uint32_t i = 0; i < k; i++)
                if (!i || !hash_eq(scratch[i], scratch[i - 1]))
                    scratch[distinct++] = scratch[i];
            hasher_u32(&h, distinct);
            for (uint32_t i = 0; i < distinct; i++)
                hasher_hash(&h, scratch[i]);
            comp_hash[id] = hasher_done(&h);
            for (uint32_t i = first; i < sp; i++) {
                Hasher m;
                hasher_init(&m, 61);
                hasher_hash(&m, comp_hash[id]);
                hasher_hash(&m, shallow[stack[i]]);
                deep[stack[i]] = hasher_done(&m);
            }
            sp = first;
        }
    }
    free(start);
    free(adj);
    free(index);
    free(low);
    free(comp);
    free(on);
    free(stack);
    free(cstack);
    free(epos);
    free(comp_hash);
    free(scratch);
}

/* Edges from each declaration to the declarations of other modules its
 * source names as `m.Name` outside a function body: an interface holds
 * an alias it names, and a constant, only resolved, so without the edge
 * a change of one would not reach what another module keeps of it
 * (incr_ghost.c). */
static void name_edges(Compiler *c, UnitState *s)
{
    struct Incr *in = c->incr;
    Program *p = c->prog;
    U32Map *imap = NULL;
    uint32_t imap_file = UINT32_MAX;
    U32Map cur = { 0 };
    for (DeclId d = 1; d < s->ndecl; d++) {
        const Decl *dp = &p->decls.items[d];
        if (!dp->item || dp->generic || dp->file >= in->ntoks || dp->file >= p->files.len)
            continue;
        const Ast *ast = file_ast(c, dp->file);
        const FileInfo *fi = &p->files.items[dp->file];
        if (!ast || !fi->imports.len)
            continue;
        if (imap_file != dp->file) {
            cur = (U32Map){ 0 };
            for (uint32_t i = 0; i < fi->imports.len; i++)
                if (fi->imports.items[i].valid && fi->imports.items[i].name)
                    u32map_put(&c->arena, &cur, fi->imports.items[i].name, fi->imports.items[i].target + 1);
            imap = &cur;
            imap_file = dp->file;
        }
        Span sp = ast_span(ast, dp->item);
        uint32_t end = sp.end;
        if (dp->kind == DK_FN && dp->node) {
            const Node *fn = ast_node(ast, dp->node);
            if ((fn->flags & NF_HAS_BODY) && fn->b)
                end = ast_span(ast, fn->b).start;
        }
        uint32_t a, b;
        token_range(c, dp->file, sp.start, end, &a, &b);
        const TokenList *tl = &in->toks[dp->file];
        const SourceFile *f = c->files.items[dp->file];
        for (uint32_t i = a; i + 2 < b; i++) {
            const Token *t = &tl->items[i];
            if (t->kind != T_IDENT || tl->items[i + 1].kind != T_DOT || tl->items[i + 2].kind != T_IDENT)
                continue;
            Sym x = intern(&c->names, (const char *)f->text + t->start, t->len);
            uint32_t m;
            if (!u32map_get(imap, x, &m))
                continue;
            const Token *y = &tl->items[i + 2];
            Sym ys = intern(&c->names, (const char *)f->text + y->start, y->len);
            uint32_t td;
            if (m - 1 < p->modules.len && u32map_get(&module_get(c, m - 1)->names, ys, &td))
                add_edge(c, s, d, td);
        }
    }
}

/* ---- Namespaces --------------------------------------------------------------------- */

/* The names a module declares, each with its kind and `pub`. */
static Hash module_ns(Compiler *c, ModuleId m)
{
    Module *mod = module_get(c, m);
    uint32_t n = 0;
    for (uint32_t i = 0; i < mod->names.cap; i++)
        n += mod->names.keys[i] != 0;
    NamedDecl *ns = incr_xcalloc(n, sizeof *ns);
    uint32_t k = 0;
    for (uint32_t i = 0; i < mod->names.cap; i++)
        if (mod->names.keys[i])
            ns[k++] = (NamedDecl){ sym_text(&c->names, mod->names.keys[i]), mod->names.vals[i] };
    if (n)
        qsort(ns, n, sizeof *ns, cmp_named);
    Hasher h;
    hasher_init(&h, 67);
    hasher_u32(&h, n);
    for (uint32_t i = 0; i < n; i++) {
        incr_hash_cstr(&h, ns[i].name);
        const Decl *dp = &c->prog->decls.items[ns[i].d];
        hasher_u32(&h, ns[i].d ? (uint32_t)dp->kind | (uint32_t)dp->pub << 8 : 0);
    }
    free(ns);
    return hasher_done(&h);
}

/* ---- Planning ------------------------------------------------------------------------ */

static const char *decl_key(Compiler *c, DeclId d)
{
    Decl *dp = &c->prog->decls.items[d];
    if (dp->generic || dp->kind == DK_NONE)
        return NULL;
    Sym name = dp->specialization_name ? dp->specialization_name : dp->name;
    if (dp->kind == DK_FN && dp->owner) {
        DeclId o = dp->owner;
        while (c->prog->decls.items[o].generic)
            o = c->prog->decls.items[o].generic;
        const Decl *op = &c->prog->decls.items[o];
        if (!op->name || !name)
            return NULL;
        const char *on = sym_text(&c->names, op->name), *mn = sym_text(&c->names, name);
        size_t n = strlen(on) + strlen(mn) + 2;
        char *k = arena_alloc(&c->arena, n);
        snprintf(k, n, "%s%c%s", on, c->files.items[dp->file]->generated ? '#' : '.', mn);
        return k;
    }
    if (!name)
        return NULL;
    return sym_text(&c->names, name);
}

static Unit *unit_of(UnitState *s, DeclId d)
{
    return d < s->ndecl && s->unit_of[d] ? &s->units[s->unit_of[d] - 1] : NULL;
}

/* Whether the item of fn d has a decorator (decorate.c rewrites it). */
static bool decorated(Compiler *c, DeclId d)
{
    Decl *dp = &c->prog->decls.items[d];
    if (dp->kind != DK_FN || !dp->item || (dp->attrs & DA_EXTERN))
        return false;
    const Ast *ast = file_ast(c, dp->file);
    /* An interface's method has no ITEM of its own: its `item` is its
     * FN_DECL node, which has no attributes. */
    if (!ast || ast_node(ast, dp->item)->kind != N_ITEM)
        return false;
    ListId attrs = ast_node(ast, dp->item)->a;
    if (!attrs)
        return false;
    for (uint32_t i = 0; i < ast_list_len(ast, attrs); i++)
        if (!is_attribute(c, ast, ast_list(ast, attrs)[i]))
            return true;
    return false;
}

/* The environment of every unit key: the compiler, the predeclared
 * declarations' files, and whether the program has a `main`. */
static Hash unit_env(Compiler *c)
{
    Program *p = c->prog;
    Hasher h;
    hasher_init(&h, 71);
    hasher_u32(&h, CACHE_FORMAT);
    hasher_hash(&h, c->incr->self);
    hasher_u32(&h, p->is_program);
    for (ModuleId m = 0; m < p->modules.len; m++) {
        if (!is_prelude_module(c, m))
            continue;
        Module *mod = module_get(c, m);
        for (uint32_t i = 0; i < mod->files.len; i++) {
            const SourceFile *f = c->files.items[mod->files.items[i]];
            incr_hash_cstr(&h, f->path);
            hasher_hash(&h, hash_of(f->text, f->len));
        }
    }
    return hasher_done(&h);
}

/* What a file sees (DESIGN.md 9.5): its module's names, and its imports
 * with their modules' names. */
static Hash file_view(Compiler *c, uint32_t file, const Hash *ns)
{
    Program *p = c->prog;
    Hasher h;
    hasher_init(&h, 79);
    if (file < p->files.len) {
        const FileInfo *fi = &p->files.items[file];
        if (ns)
            hasher_hash(&h, ns[fi->module]);
        hasher_u32(&h, fi->imports.len);
        for (uint32_t k = 0; k < fi->imports.len; k++) {
            const Import *im = &fi->imports.items[k];
            incr_hash_cstr(&h, im->name ? sym_text(&c->names, im->name) : "");
            hasher_u32(&h, im->valid);
            if (im->valid && im->target < p->modules.len) {
                incr_hash_cstr(&h, incr_module_name(c, im->target));
                if (ns)
                    hasher_hash(&h, ns[im->target]);
            }
        }
    }
    return hasher_done(&h);
}

/* The key of unit u (DESIGN.md 9.5). */
static Hash unit_key(Compiler *c, UnitState *s, Unit *u, Hash env, const Hash *view)
{
    Program *p = c->prog;
    Hasher h;
    hasher_init(&h, 73);
    hasher_hash(&h, env);
    incr_hash_cstr(&h, u->module);
    incr_hash_cstr(&h, u->name);
    hasher_u32(&h, u->members.len);
    for (uint32_t i = 0; i < u->members.len; i++) {
        DeclId d = u->members.items[i];
        Decl *dp = &p->decls.items[d];
        incr_hash_cstr(&h, s->dkey[d]);
        hasher_hash(&h, s->deep_self[d]);
        const SourceFile *f = c->files.items[dp->file];
        incr_hash_cstr(&h, f->path);
        if (dp->item && file_ast(c, dp->file)) {
            Span sp = item_span(c, d);
            hash_tokens(c, &h, dp->file, sp.start, sp.end, 0, 0, true);
            /* An interface's method has no ITEM of its own: its item is
             * its FN_DECL, whose c is no documentation. */
            const Node *it = ast_node(file_ast(c, dp->file), dp->item);
            Sym doc = it->kind == N_ITEM ? it->c : 0;
            incr_hash_cstr(&h, doc ? sym_text(&c->names, doc) : "");
        }
        hasher_hash(&h, view[dp->file]);
    }
    return hasher_done(&h);
}

/* ---- Records: types ------------------------------------------------------------------- */



/* A reference to a type: a leaf's own id, or TY_FIRST_CONSTRUCTED plus
 * the index of its entry. */


/* Writes a declaration: 0, 1 and its identity, or 2 and the identity of
 * the generic it instantiates with references to the arguments. */
void incr_enc_decl(Enc *e, Buf *out, DeclId d)
{
    Compiler *c = e->c;
    UnitState *s = e->s;
    if (!d) {
        buf_u8(out, 0);
        return;
    }
    Decl *dp = &c->prog->decls.items[d];
    if (dp->generic) {
        DeclId g = dp->generic;
        uint32_t n = c->prog->decls.items[g].ntparams;
        uint32_t *refs = incr_xcalloc(n, sizeof *refs);
        for (uint32_t i = 0; i < n; i++)
            refs[i] = incr_enc_type(e, dp->targs[i]);
        buf_u8(out, 2);
        if (g >= s->ndecl || !s->dkey[g])
            e->bad = true;
        buf_cstr(out, g < s->ndecl ? s->dmod[g] : "");
        buf_cstr(out, g < s->ndecl && s->dkey[g] ? s->dkey[g] : "");
        buf_u32(out, n);
        for (uint32_t i = 0; i < n; i++)
            buf_u32(out, refs[i]);
        free(refs);
        return;
    }
    if (d >= s->ndecl || !s->dkey[d] || s->dclass[d] == DC_NOID)
        e->bad = true;
    buf_u8(out, 1);
    buf_cstr(out, d < s->ndecl ? s->dmod[d] : "");
    buf_cstr(out, d < s->ndecl && s->dkey[d] ? s->dkey[d] : "");
}

uint32_t incr_enc_type(Enc *e, TypeId t)
{
    Compiler *c = e->c;
    if (t < TY_FIRST_CONSTRUCTED)
        return t;
    uint32_t v;
    if (u32map_get(&e->memo, t, &v))
        return v;
    const Type ty = *type_get(c, t);
    if (ty.kind == TY_VAR) {
        e->bad = true;
        return TY_ERROR;
    }
    Buf entry = { 0 };
    buf_u8(&entry, ty.kind);
    buf_u8(&entry, ty.flags);
    switch (a_mode(ty.kind)) {
    case F_TYPE: {
        uint32_t r = incr_enc_type(e, ty.a);
        buf_u32(&entry, r);
        break;
    }
    case F_DECL:
        incr_enc_decl(e, &entry, ty.a);
        break;
    default:
        buf_u32(&entry, ty.a);
        break;
    }
    if (n_mode(ty.kind, ty.flags) == F_TYPE)
        buf_u32(&entry, incr_enc_type(e, (TypeId)ty.n));
    else
        buf_u64(&entry, ty.n);
    uint32_t len = type_list_len(c, t);
    buf_u32(&entry, len);
    for (uint32_t i = 0; i < len; i++) {
        uint32_t x = type_list(c, t)[i];
        buf_u32(&entry, list_is_type(ty.kind, i) ? incr_enc_type(e, x) : x);
    }
    buf_bytes(&e->b, entry.p, entry.len);
    buf_free(&entry);
    v = TY_FIRST_CONSTRUCTED + e->n++;
    u32map_put(&c->arena, &e->memo, t, v);
    return v;
}



TypeId incr_dec_ref(Dec *d, uint32_t r)
{
    if (r < TY_FIRST_CONSTRUCTED)
        return r;
    r -= TY_FIRST_CONSTRUCTED;
    if (r >= d->n) {
        d->bad = true;
        return TY_ERROR;
    }
    return d->tab[r];
}

/* A declaration by its identity in this program, or 0. */
DeclId incr_find_decl(UnitState *s, const char *m, uint32_t ml, const char *k, uint32_t kl)
{
    uint32_t d = incr_hmap_get(&s->ids, incr_id_hash(m, ml, k, kl));
    return d == HMAP_AMBIGUOUS ? 0 : d;
}

DeclId incr_dec_decl(Dec *d, Rd *r)
{
    uint8_t tag = rd_u8(r);
    if (tag == 0)
        return 0;
    uint32_t ml, kl;
    const char *m = rd_str(r, &ml), *k = rd_str(r, &kl);
    DeclId g = incr_find_decl(d->s, m, ml, k, kl);
    if (!g) {
        d->bad = true;
        return 0;
    }
    if (tag == 1)
        return g;
    uint32_t n = rd_u32(r);
    if (r->bad || tag != 2 || n != decl_get(d->c, g)->ntparams || n > 4096) {
        d->bad = true;
        return 0;
    }
    TypeId *args = arena_alloc(&d->c->arena, (n + 1) * sizeof *args);
    for (uint32_t i = 0; i < n; i++)
        args[i] = incr_dec_ref(d, rd_u32(r));
    if (d->bad || r->bad)
        return 0;
    TypeId t = instantiate_type(d->c, g, args);
    TypeKind k2 = type_kind(d->c, t);
    if (k2 != TY_STRUCT && k2 != TY_ENUM && k2 != TY_UNION) {
        d->bad = true;
        return 0;
    }
    return type_decl(d->c, t);
}

/* Reads the type table of a record. */
bool incr_dec_types(Dec *d, Rd *r)
{
    Compiler *c = d->c;
    uint32_t n = rd_u32(r);
    if (r->bad || n > (r->len - r->pos))
        return false;
    d->tab = arena_alloc(&c->arena, (n + 1) * sizeof *d->tab);
    d->n = 0;
    uint32_t deep = c->deep_types;
    for (uint32_t i = 0; i < n && !r->bad && !d->bad; i++) {
        uint8_t kind = rd_u8(r), flags = rd_u8(r);
        if (kind < TY_FIRST_CONSTRUCTED || kind >= TY_KIND_COUNT || kind == TY_VAR) {
            d->bad = true;
            break;
        }
        uint32_t a = 0;
        uint64_t nn = 0;
        switch (a_mode(kind)) {
        case F_TYPE: a = incr_dec_ref(d, rd_u32(r)); break;
        case F_DECL: a = incr_dec_decl(d, r); break;
        default: a = rd_u32(r); break;
        }
        if (n_mode(kind, flags) == F_TYPE)
            nn = incr_dec_ref(d, rd_u32(r));
        else
            nn = rd_u64(r);
        uint32_t len = rd_u32(r);
        if (r->bad || len > r->len - r->pos) {
            d->bad = true;
            break;
        }
        uint32_t *list = arena_alloc(&c->arena, (len + 1) * sizeof *list);
        for (uint32_t j = 0; j < len; j++) {
            uint32_t x = rd_u32(r);
            list[j] = list_is_type(kind, j) ? incr_dec_ref(d, x) : x;
        }
        if (d->bad || r->bad)
            break;
        d->tab[d->n++] = type_make(c, kind, flags, a, nn, list, len);
    }
    c->deep_types = deep;
    return !d->bad && !r->bad;
}

/* ---- Planning ------------------------------------------------------------------------ */

/* Whether a record's dependencies hold: each names one declaration, with
 * the deep interface it had. Consumes them. */
Hash incr_dep_hash(UnitState *s, DeclId d, const char *module)
{
    return module && strcmp(s->dmod[d], module) ? s->deep_ext[d] : s->deep[d];
}

static bool deps_hold(UnitState *s, Rd *r, const char *module)
{
    uint32_t n = rd_u32(r);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ml, kl;
        const char *m = rd_str(r, &ml), *k = rd_str(r, &kl);
        Hash want = rd_hash(r);
        if (r->bad)
            return false;
        if (ml == 0) {
            /* The names the unit's files see (a record with errors). */
            if (!hash_eq(s->cur_view, want))
                return false;
            continue;
        }
        if (hash_zero(want)) {
            /* A predeclared name the unit used, which its module does
             * not declare. */
            Hash id = incr_id_hash(m, ml, k, kl);
            if (incr_hmap_get(&s->ids, id) || incr_hmap_get(&s->gids, id))
                return false;
            continue;
        }
        DeclId d = incr_find_decl(s, m, ml, k, kl);
        if (d) {
            if (!hash_eq(incr_dep_hash(s, d, module), want))
                return false;
            continue;
        }
        /* A declaration of a module that is not loaded (incr_ghost.c). */
        uint32_t g = incr_hmap_get(&s->gids, incr_id_hash(m, ml, k, kl));
        if (!g || g == HMAP_AMBIGUOUS)
            return false;
        bool same = module && ml == strlen(module) && !memcmp(m, module, ml);
        if (!hash_eq(same ? s->gdecls[g - 1].deep : s->gdecls[g - 1].deep_ext, want))
            return false;
    }
    return !r->bad;
}

static DeclId member_by_key(Compiler *c, UnitState *s, Unit *u, const char *k, uint32_t kl)
{
    (void)c;
    for (uint32_t i = 0; i < u->members.len; i++) {
        const char *mk = s->dkey[u->members.items[i]];
        if (strlen(mk) == kl && !memcmp(mk, k, kl))
            return u->members.items[i];
    }
    return 0;
}

/* Reads the rest of the chosen record of a cached unit: its types, the
 * instantiations it made and used, the trials that failed and its
 * diagnostics. False if any no longer fits this program. */
static bool decode_record(Compiler *c, UnitState *s, Unit *u)
{
    Rd r = rd_init(u->entry + u->vpos, u->vlen);
    rd_hash(&r);
    rd_u8(&r);
    uint32_t nd = rd_u32(&r);
    for (uint32_t i = 0; i < nd && !r.bad; i++) {
        uint32_t l;
        rd_str(&r, &l);
        rd_str(&r, &l);
        rd_hash(&r);
    }
    Dec d = { .c = c, .s = s };
    if (!incr_dec_types(&d, &r))
        return false;
    uint32_t nt = rd_u32(&r);
    for (uint32_t i = 0; i < nt && !r.bad && !d.bad; i++) {
        uint32_t ml, kl;
        const char *m = rd_str(&r, &ml), *k = rd_str(&r, &kl);
        DeclId g = incr_find_decl(s, m, ml, k, kl);
        uint32_t n = rd_u32(&r);
        if (!g || r.bad || n != decl_get(c, g)->ntparams || n > 4096)
            return false;
        TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
        for (uint32_t j = 0; j < n; j++)
            args[j] = incr_dec_ref(&d, rd_u32(&r));
        if (d.bad || r.bad || instantiate_type(c, g, args) == TY_ERROR)
            return false;
        vec_push(&c->arena, &u->rtinsts, ((TInst){ g, args, n }));
    }
    uint32_t ns = rd_u32(&r);
    for (uint32_t i = 0; i < ns && !r.bad && !d.bad; i++) {
        uint32_t ml, kl, xl;
        const char *m = rd_str(&r, &ml), *k = rd_str(&r, &kl);
        DeclId fn = incr_find_decl(s, m, ml, k, kl);
        uint32_t n = rd_u32(&r);
        /* A use of a generic function, or of a generic type written
         * in the body (8.4, inst_root_type). */
        if (!fn || r.bad || n > 4096
            || (decl_get(c, fn)->kind != DK_FN && (!decl_get(c, fn)->ntparams || n != decl_get(c, fn)->ntparams)))
            return false;
        TypeId *args = arena_alloc(&c->arena, (n + 1) * sizeof *args);
        for (uint32_t j = 0; j < n; j++)
            args[j] = incr_dec_ref(&d, rd_u32(&r));
        const char *x = rd_str(&r, &xl);
        uint32_t rel = rd_u32(&r), kind = rd_u32(&r);
        DeclId mem = member_by_key(c, s, u, x, xl);
        if (!mem || r.bad || d.bad)
            return false;
        Decl *mp = decl_get(c, mem);
        const Ast *ast = file_ast(c, mp->file);
        if (!ast || rel > mp->item || ast_node(ast, mp->item - rel)->kind != kind) {
            /* A stub has no body for the position, and its uses are
             * not replayed: its record is read for its kernel edges
             * (12.2). */
            if (u->ghost)
                continue;
            return false;
        }
        vec_push(&c->arena, &u->rseeds, ((Seed){ fn, args, n, mp->file, mp->item - rel }));
    }
    uint32_t nf = rd_u32(&r);
    for (uint32_t i = 0; i < nf && !r.bad; i++) {
        uint32_t xl;
        const char *x = rd_str(&r, &xl);
        DeclId mem = member_by_key(c, s, u, x, xl);
        if (!mem)
            return false;
        vec_push(&c->arena, &u->rfailed, mem);
    }
    uint32_t nk = rd_u32(&r);
    for (uint32_t i = 0; i < nk && !r.bad; i++) {
        DeclId ends[2];
        for (int k = 0; k < 2; k++) {
            uint32_t ml, kl;
            const char *m = rd_str(&r, &ml), *kk = rd_str(&r, &kl);
            ends[k] = r.bad ? 0 : incr_find_decl(s, m, ml, kk, kl);
            if (!ends[k])
                return false;
        }
        uint32_t xl;
        const char *x = rd_str(&r, &xl);
        uint32_t rel = rd_u32(&r), kind = rd_u32(&r);
        uint8_t fl = rd_u8(&r);
        /* The closures a call passes (12.2): kernel functions by key. */
        uint32_t na = rd_u32(&r), a0 = c->prog->kernel_cargs.len;
        for (uint32_t k = 0; k < na && !r.bad; k++) {
            KernelCArg a = { rd_u8(&r), 0, 0 };
            if (a.kind == KA_FN) {
                uint32_t ml, kl;
                const char *m = rd_str(&r, &ml), *kk = rd_str(&r, &kl);
                a.v = r.bad ? 0 : incr_find_decl(s, m, ml, kk, kl);
                if (!a.v)
                    return false;
            } else if (a.kind == KA_PAR || a.kind == KA_LIT) {
                a.v = rd_u32(&r);
                a.dep = rd_u8(&r);
            } else if (a.kind != KA_UNK) {
                return false;
            }
            vec_push(&c->arena, &c->prog->kernel_cargs, a);
        }
        DeclId mem = r.bad ? 0 : member_by_key(c, s, u, x, xl);
        if (!mem)
            return false;
        Decl *mp = decl_get(c, mem);
        const Ast *ast = file_ast(c, mp->file);
        if (!ast || rel > mp->item || ast_node(ast, mp->item - rel)->kind != kind)
            return false;
        vec_push(&c->arena, &u->rkedges,
                 ((KernelEdge){ .from = ends[0], .to = ends[1], .file = mp->file, .at = mp->item - rel, .flags = fl,
                                .args = a0, .nargs = na }));
    }
    uint32_t ng = rd_u32(&r);
    for (uint32_t i = 0; i < ng && !r.bad; i++) {
        RDiag g;
        g.sev = rd_u8(&r);
        g.phase = rd_u8(&r);
        g.slug = rd_strdup(&r, &c->arena);
        uint32_t xl;
        const char *x = rd_str(&r, &xl);
        g.member = member_by_key(c, s, u, x, xl);
        g.rel = rd_u32(&r);
        g.line = rd_u32(&r);
        g.col = rd_u32(&r);
        g.len = rd_u32(&r);
        g.message = rd_strdup(&r, &c->arena);
        if (!g.member || g.sev > SEV_WARNING || g.phase > 1)
            return false;
        Span sp = item_span(c, g.member);
        if (g.rel > sp.end - sp.start)
            return false;
        vec_push(&c->arena, &u->rdiags, g);
    }
    return !r.bad && !d.bad && rd_end(&r);
}

/* Finds the first record of u's key whose dependencies hold. */
static bool find_record(Compiler *c, UnitState *s, Unit *u)
{
    struct Incr *in = c->incr;
    size_t len;
    s->cur_view = u->fullview;
    uint8_t *e = cache_read(&in->cache, "unit", u->key, &len);
    if (!e)
        return false;
    Rd r = rd_init(e, len);
    if (rd_u32(&r) != CACHE_FORMAT) {
        free(e);
        return false;
    }
    uint32_t nv = rd_u32(&r);
    for (uint32_t i = 0; i < nv && !r.bad; i++) {
        uint32_t vl;
        const char *v = rd_str(&r, &vl);
        if (r.bad)
            break;
        Rd vr = rd_init(v, vl);
        rd_hash(&vr);
        uint8_t flags = rd_u8(&vr);
        if (deps_hold(s, &vr, u->module)) {
            u->entry = e;
            u->vpos = (size_t)((const uint8_t *)v - e);
            u->vlen = vl;
            u->r_lowered = flags & 1;
            u->r_errors = (flags & 2) != 0;
            return true;
        }
    }
    free(e);
    return false;
}

/* Whether the record of unit u of a module that is not checked is read
 * for its edges of the kernel call graph (12.2), which is of the whole
 * program. */
static bool ghost_generic(Compiler *c, Unit *u)
{
    (void)c;
    return u->members.len != 0;
}

bool incr_ghost_record(Compiler *c, Unit *u)
{
    UnitState *s = c->incr->us;
    if (u->entry)
        return true;
    if (!find_record(c, s, u))
        return false;
    if (!decode_record(c, s, u)) {
        free(u->entry);
        u->entry = NULL;
        return false;
    }
    return true;
}

static void drop_record(Unit *u)
{
    free(u->entry);
    u->entry = NULL;
    free(u->code_entry);
    u->code_entry = NULL;
    free(u->kir_entry);
    u->kir_entry = NULL;
    u->rdiags.len = u->rseeds.len = u->rtinsts.len = u->rfailed.len = u->rkedges.len = 0;
}

static void log_fresh(Compiler *c, Unit *u)
{
    for (uint32_t i = 0; i < u->members.len; i++)
        incr_note_checked(c, u->members.items[i]);
}

void incr_plan(Compiler *c)
{
    struct Incr *in = c->incr;
    Program *p = c->prog;
    bool on = in->has_cache && in->o.memo_ok;
    if (!on && in->ghosts) {
        /* The modules left unchecked need the cache of units. */
        incr_restart_full(c);
        return;
    }
    if (!on) {
        /* Every declaration is checked. */
        if (in->log.path)
            for (DeclId d = 1; d < p->decls.len; d++)
                incr_note_checked(c, d);
        return;
    }
    UnitState *s = incr_xcalloc(1, sizeof *s);
    in->us = s;
    uint32_t n = p->decls.len;
    s->ndecl = n;
    s->lower_seq = UINT32_MAX;
    s->dclass = incr_xcalloc(n, 1);
    s->dkey = incr_xcalloc(n, sizeof *s->dkey);
    s->dmod = incr_xcalloc(n, sizeof *s->dmod);
    s->idh = incr_xcalloc(n, sizeof *s->idh);
    s->shallow = incr_xcalloc(n, sizeof *s->shallow);
    s->deep = incr_xcalloc(n, sizeof *s->deep);
    s->shallow_ext = incr_xcalloc(n, sizeof *s->shallow_ext);
    s->deep_ext = incr_xcalloc(n, sizeof *s->deep_ext);
    s->unit_of = incr_xcalloc(n, sizeof *s->unit_of);
    s->tstamp = incr_xcalloc(n, sizeof *s->tstamp);
    s->dstamp = incr_xcalloc(n, sizeof *s->dstamp);
    /* Identities. The hidden whole of a tuple `let` is named after its
     * first name. */
    for (DeclId d = 1; d < n; d++) {
        Decl *dp = &p->decls.items[d];
        s->dmod[d] = incr_module_name(c, dp->module);
        s->dkey[d] = decl_key(c, d);
    }
    for (DeclId d = 1; d < n; d++) {
        Decl *dp = &p->decls.items[d];
        if (dp->whole && dp->name && dp->whole < n && !s->dkey[dp->whole]) {
            const char *nm = sym_text(&c->names, dp->name);
            size_t len = strlen(nm) + 3;
            char *k = arena_alloc(&c->arena, len);
            snprintf(k, len, "(%s)", nm);
            s->dkey[dp->whole] = k;
        }
    }
    for (DeclId d = 1; d < n; d++) {
        Decl *dp = &p->decls.items[d];
        if (!s->dkey[d])
            s->dclass[d] = DC_NOID;
        else if (is_prelude_module(c, dp->module))
            s->dclass[d] = DC_PRELUDE;
        else
            s->dclass[d] = DC_USER;
        if (s->dkey[d]) {
            s->idh[d] = incr_id_hash(s->dmod[d], strlen(s->dmod[d]), s->dkey[d], strlen(s->dkey[d]));
            incr_hmap_put(&s->ids, s->idh[d], d);
        } else {
            s->idh[d] = (Hash){ d, 0x51de };
        }
    }
    /* Units: a declaration, with the methods derived for a type in the
     * type's. */
    HMap umap = { 0 };
    uint32_t cap = 0;
    for (DeclId d = 1; d < n; d++) {
        Decl *dp = &p->decls.items[d];
        if (!s->dkey[d] || dp->generic || (dp->whole == 0 && !dp->name))
            continue;
        if (dp->kind != DK_FN && dp->kind != DK_STRUCT && dp->kind != DK_ENUM && dp->kind != DK_UNION
            && dp->kind != DK_INTERFACE && dp->kind != DK_ALIAS && dp->kind != DK_DISTINCT
            && dp->kind != DK_CONST && dp->kind != DK_LET && dp->kind != DK_VAR && dp->kind != DK_ONCE_LET
            && dp->kind != DK_TASK_LOCAL)
            continue;
        ModuleId lm;
        DeclId named;
        const char *uname = incr_decl_log_name(c, d, &lm, &named);
        if (!uname)
            continue;
        Hash uid = incr_id_hash(s->dmod[d], strlen(s->dmod[d]), uname, strlen(uname));
        uint32_t ui = incr_hmap_get(&umap, uid);
        if (!ui) {
            if (s->nunits == cap) {
                cap = cap ? cap * 2 : 256;
                Unit *nu = realloc(s->units, cap * sizeof *nu);
                if (!nu)
                    fatal("out of memory");
                s->units = nu;
            }
            s->units[s->nunits] = (Unit){ .module = s->dmod[d], .name = uname };
            ui = ++s->nunits;
            incr_hmap_put(&umap, uid, ui);
        }
        Unit *u = &s->units[ui - 1];
        /* Two declarations of one name (an error) share an identity. */
        if (u->members.len >= 64)
            u->uncacheable = true;  /* bounds the search below */
        for (uint32_t i = 0; i < u->members.len && !u->uncacheable; i++)
            if (!strcmp(s->dkey[u->members.items[i]], s->dkey[d]))
                u->uncacheable = true;
        if (decorated(c, d))
            u->uncacheable = true;
        vec_push(&c->arena, &u->members, d);
        s->unit_of[d] = ui;
    }
    incr_hmap_free(&umap);
    /* Modules left unchecked (incr_ghost.c). The declarations of those
     * loaded from stubs have their interfaces computed like any other:
     * a stub keeps everything an interface reads. */
    bool ghosts = incr_ghost_begin(c, s);
    if (in->restart)
        return;
    /* Check interfaces, then the deep ones. */
    for (DeclId d = 1; d < n; d++)
        s->shallow[d] = ci_shallow(c, s, d, CI_FULL);
    /* An interface's methods are edges of it as well. */
    for (DeclId d = 1; d < n; d++) {
        Decl *dp = &p->decls.items[d];
        if (dp->kind == DK_FN && dp->owner && p->decls.items[dp->owner].kind == DK_INTERFACE)
            add_edge(c, s, dp->owner, d);
    }
    /* And the declarations of other modules a declaration names, which
     * its interface may hold only resolved: an alias, a constant. */
    name_edges(c, s);
    /* The interfaces another module reads: they differ only for types,
     * and have the same edges but those to a `drop`. */
    Hash *self = incr_xcalloc(n, sizeof *self);
    s->ext = true;
    for (DeclId d = 1; d < n; d++) {
        uint8_t k = p->decls.items[d].kind;
        bool ty = k == DK_STRUCT || k == DK_UNION || k == DK_ENUM || k == DK_DISTINCT
                  || (k == DK_FN && p->decls.items[d].owner);
        s->shallow_ext[d] = ty ? ci_shallow(c, s, d, CI_EXT) : s->shallow[d];
        self[d] = ty ? ci_shallow(c, s, d, CI_SELF) : s->shallow[d];
    }
    s->ext = false;
    {
        /* One graph of three: node d is d's interface within its module,
         * node n + d the one other modules read, node 2n + d the one its
         * own unit's key covers, without its type's methods, which are
         * units of their own (a unit that reads one depends on it). An
         * edge to another module reaches the second. */
        uint32_t ne = s->efrom.len;
        uint8_t *skip = incr_xcalloc(ne + 1, 1);
        for (uint32_t i = 0; i < s->drop_edges.len; i++)
            skip[s->drop_edges.items[i]] = 1;
        uint32_t *ef = incr_xcalloc(3 * ne + 1, sizeof *ef), *et = incr_xcalloc(3 * ne + 1, sizeof *et);
        uint32_t k = 0;
        for (uint32_t e = 0; e < ne; e++) {
            uint32_t f = s->efrom.items[e], t = s->eto.items[e];
            bool same = s->dmod[f] && s->dmod[t] && !strcmp(s->dmod[f], s->dmod[t]);
            ef[k] = f;
            et[k++] = same ? t : n + t;
            if (!skip[e]) {
                ef[k] = n + f;
                et[k++] = n + t;
                ef[k] = 2 * n + f;
                et[k++] = same ? 2 * n + t : n + t;
            }
        }
        Hash *sh = incr_xcalloc(3 * n, sizeof *sh), *dp2 = incr_xcalloc(3 * n, sizeof *dp2);
        memcpy(sh, s->shallow, n * sizeof *sh);
        memcpy(sh + n, s->shallow_ext, n * sizeof *sh);
        memcpy(sh + 2 * n, self, n * sizeof *sh);
        deep_cis(3 * n, ef, et, k, sh, dp2);
        memcpy(s->deep, dp2, n * sizeof *dp2);
        memcpy(s->deep_ext, dp2 + n, n * sizeof *dp2);
        memcpy(self, dp2 + 2 * n, n * sizeof *dp2);
        if (in->ghosts)
            incr_log_ifaces(c, s);
        free(skip);
        free(ef);
        free(et);
        free(sh);
        free(dp2);
    }
    /* With modules left unchecked: a summary variant of each, whose
     * dependencies hold, and whose interfaces are those just computed
     * for a module loaded from stubs. Otherwise the module is checked in
     * the next attempt. */
    if (ghosts && !incr_ghost_choose(c, s)) {
        free(self);
        incr_ghost_promote_bad(c);
        return;
    }
    s->deep_self = self;
    /* Keys. */
    Hash env = unit_env(c);
    Hash *ns = incr_xcalloc(p->modules.len + 1, sizeof *ns);
    for (ModuleId m = 0; m < p->modules.len; m++)
        ns[m] = module_ns(c, m);
    /* A key covers what a member's file imports, not the names its
     * modules declare: the names a unit resolves are its dependencies,
     * and the predeclared names it uses that its module could hide too
     * (enc_deps). A record with errors also holds the names of every
     * module its members' files see, since a name that resolved to
     * nothing may resolve now (fullview). */
    Hash *view = incr_xcalloc(c->files.len + 1, sizeof *view);
    Hash *full = incr_xcalloc(c->files.len + 1, sizeof *full);
    for (uint32_t f = 0; f < c->files.len; f++) {
        view[f] = file_view(c, f, NULL);
        full[f] = file_view(c, f, ns);
    }
    if (ghosts && !incr_ghost_units(c, s)) {
        free(full);
        free(view);
        free(ns);
        return;
    }
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (u->ghost)
            continue;
        u->key = unit_key(c, s, u, env, view);
        Hasher fh;
        hasher_init(&fh, 89);
        for (uint32_t k = 0; k < u->members.len; k++)
            hasher_hash(&fh, full[p->decls.items[u->members.items[k]].file]);
        u->fullview = hasher_done(&fh);
    }
    free(full);
    free(view);
    free(ns);
    /* Which records hold. */
    bool *valid = incr_xcalloc(s->nunits, sizeof *valid);
    bool errors = false;
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (u->ghost) {
            /* Clean, as its module's summary says. The kernel call
             * graph needs the edges of its bodies (12.2). */
            valid[i] = true;
            if (ghost_generic(c, u) && !incr_ghost_record(c, u)) {
                incr_promote(c, u->module);
                free(valid);
                return;
            }
            for (uint32_t k = 0; k < u->rkedges.len; k++)
                vec_push(&c->arena, &c->prog->kernel_edges, u->rkedges.items[k]);
            continue;
        }
        valid[i] = !u->uncacheable && find_record(c, s, u);
        errors |= valid[i] && u->r_errors;
    }
    /* A record without lowering serves only a run that will not lower:
     * one whose program has errors, which a record holding them shows. A
     * build without such errors generates code for every unit with code,
     * and checks again one whose code record does not hold (incr_code.c),
     * so that its code is made from this run's KIR. */
    for (int pass = 0; pass < 2; pass++) {
        bool need_code = in->o.build && !errors;
        bool still = false;
        for (uint32_t i = 0; i < s->nunits; i++) {
            Unit *u = &s->units[i];
            if (!valid[i] || u->ghost)
                continue;
            if ((!errors && !u->r_lowered) || (need_code && !incr_code_find(c, u))) {
                valid[i] = false;
                drop_record(u);
                continue;
            }
            if (pass == 0 && !decode_record(c, s, u)) {
                valid[i] = false;
                drop_record(u);
                continue;
            }
            still |= u->r_errors;
        }
        if (still == errors)
            break;
        errors = still;
    }
    for (uint32_t i = 0; i < s->nunits; i++)
        s->units[i].fresh = !valid[i];
    free(valid);
    /* The instances unchecked modules use that are checked again, which
     * may need more modules loaded first. */
    if (ghosts || in->ndseeds)
        incr_ghost_seeds(c, s);
    if (in->restart)
        return;
    for (uint32_t i = 0; i < s->nunits; i++)
        if (s->units[i].fresh)
            log_fresh(c, &s->units[i]);
}

/* ---- Checking and replaying ----------------------------------------------------------- */

static void replay_diags(Compiler *c, Unit *u, uint8_t phase)
{
    for (uint32_t i = 0; i < u->rdiags.len; i++) {
        const RDiag *g = &u->rdiags.items[i];
        if (g->phase != phase)
            continue;
        Decl *dp = decl_get(c, g->member);
        Span sp = item_span(c, g->member);
        Diagnostic d = {
            .severity = (Severity)g->sev, .slug = g->slug, .file = dp->file, .offset = sp.start + g->rel,
            .line = g->line, .col = g->col, .end = g->len ? sp.start + g->rel + g->len : 0,
            .message = g->message, .seq = c->diags.len, .unit = 0,
        };
        vec_push(&c->arena, &c->diags, d);
        if (d.severity == SEV_ERROR)
            c->error_count++;
    }
}

uint32_t incr_body_begin(Compiler *c, DeclId d)
{
    UnitState *s = c->incr->us;
    if (!s)
        return 0;
    Unit *u = unit_of(s, d);
    if (!u)
        return 0;
    if (u->ghost)
        return UINT32_MAX;     /* clean; its instances are its summary's */
    if (!u->fresh) {
        if (!u->replayed) {
            u->replayed = true;
            replay_diags(c, u, 0);
            for (uint32_t i = 0; i < u->rseeds.len; i++) {
                const Seed *sd = &u->rseeds.items[i];
                check_enqueue_use(c, sd->fn, sd->args, sd->n, sd->file, sd->at);
            }
            for (uint32_t i = 0; i < u->rkedges.len; i++)
                vec_push(&c->arena, &c->prog->kernel_edges, u->rkedges.items[i]);
        }
        return UINT32_MAX;
    }
    s->kedges0 = c->prog->kernel_edges.len;
    s->cunimpl0 = c->unimplemented;
    c->cur_unit = s->unit_of[d];
    return c->cur_unit;
}

/* Whether an end of an edge of the kernel call graph can be named in
 * another run: a declaration with an identity. */
static bool kedge_end_ok(UnitState *s, DeclId d)
{
    return d && d < s->ndecl && s->dkey[d] && s->dclass[d] != DC_NOID;
}

void incr_body_end(Compiler *c)
{
    UnitState *s = c->incr->us;
    Unit *u = &s->units[c->cur_unit - 1];
    /* A unit with a construct not implemented is always checked. */
    if (c->unimplemented != s->cunimpl0)
        u->uncacheable = true;
    /* Edges of the kernel call graph, which kernel_graph_check reads
     * (12.2): kept when both ends have identities. */
    for (uint32_t i = s->kedges0; i < c->prog->kernel_edges.len && !u->uncacheable; i++) {
        const KernelEdge *e = &c->prog->kernel_edges.items[i];
        bool ok = kedge_end_ok(s, e->from) && kedge_end_ok(s, e->to);
        for (uint32_t k = 0; k < e->nargs && ok; k++) {
            const KernelCArg *a = &c->prog->kernel_cargs.items[e->args + k];
            ok = a->kind != KA_FN || kedge_end_ok(s, a->v);
        }
        if (!ok)
            u->uncacheable = true;
        else
            vec_push(&c->arena, &u->kedges, *e);
    }
    c->cur_unit = 0;
}

void incr_note_universe(Compiler *c, Sym name)
{
    UnitState *s = c->incr->us;
    if (!s || !c->cur_unit || c->cur_unit > s->nunits)
        return;
    Unit *u = &s->units[c->cur_unit - 1];
    /* Repeats are dropped when the record is written; the last one here
     * keeps a run of uses of one name to one entry. */
    if (u->universe.len && u->universe.items[u->universe.len - 1] == name)
        return;
    vec_push(&c->arena, &u->universe, name);
}

void incr_touch(Compiler *c, DeclId d)
{
    UnitState *s = c->incr->us;
    Program *p = c->prog;
    uint32_t cur = c->cur_unit;
    while (d && d < p->decls.len && p->decls.items[d].generic)
        d = p->decls.items[d].generic;
    if (!d)
        return;
    if (d >= s->ndecl) {
        s->units[cur - 1].uncacheable = true;
        return;
    }
    if (s->unit_of[d] == cur || s->tstamp[d] == cur)
        return;
    s->tstamp[d] = cur;
    vec_push(&c->arena, &s->units[cur - 1].touched, d);
}

void incr_note_seed(Compiler *c, DeclId fn, const TypeId *args, uint32_t n, uint32_t file, NodeId at)
{
    UnitState *s = c->incr ? c->incr->us : NULL;
    if (!s)
        return;
    TypeId *copy = arena_alloc(&c->arena, (n + 1) * sizeof *copy);
    if (n)
        memcpy(copy, args, n * sizeof *args);
    vec_push(&c->arena, &s->units[c->cur_unit - 1].seeds, ((Seed){ fn, copy, n, file, at }));
}

void incr_note_tinst(Compiler *c, DeclId g, const TypeId *args, uint32_t n)
{
    UnitState *s = c->incr ? c->incr->us : NULL;
    if (!s)
        return;
    TypeId *copy = arena_alloc(&c->arena, (n + 1) * sizeof *copy);
    if (n)
        memcpy(copy, args, n * sizeof *args);
    vec_push(&c->arena, &s->units[c->cur_unit - 1].tinsts, ((TInst){ g, copy, n }));
}

void incr_note_instance(Compiler *c, DeclId fn, const TypeId *args, uint32_t n)
{
    if (!c->incr->log.path)
        return;
    ModuleId m;
    DeclId named;
    const char *name = incr_decl_log_name(c, fn, &m, &named);
    if (!name)
        return;
    const char **a = arena_alloc(&c->arena, (n + 1) * sizeof *a);
    for (uint32_t i = 0; i < n; i++)
        a[i] = incr_canon_type(c, args[i]);
    incr_log_unit(c, "x-instance", incr_module_name(c, m), name, NULL, a, n, true);
}

void incr_lower_begin(Compiler *c)
{
    UnitState *s = c->incr->us;
    if (!s)
        return;
    s->lowering_ran = true;
    s->lower_seq = c->diags.len;
}

uint32_t incr_lower_unit(Compiler *c, DeclId d)
{
    UnitState *s = c->incr->us;
    if (!s)
        return 0;
    Unit *u = unit_of(s, d);
    if (!u || !u->fresh || decl_get(c, d)->kind != DK_FN)
        return 0;
    return s->unit_of[d];
}

void incr_note_trial_failed(Compiler *c, DeclId fn)
{
    UnitState *s = c->incr->us;
    vec_push(&c->arena, &s->units[c->cur_unit - 1].failed, fn);
}

void incr_replay_lowering(Compiler *c, bool *failed)
{
    UnitState *s = c->incr->us;
    if (!s)
        return;
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (u->fresh || u->ghost)
            continue;
        replay_diags(c, u, 1);
        for (uint32_t k = 0; k < u->rfailed.len; k++)
            failed[u->rfailed.items[k]] = true;
    }
}

/* ---- Storing ------------------------------------------------------------------------- */

/* Finds the member whose item holds (file, offset). */
static DeclId member_at(Compiler *c, Unit *u, uint32_t file, uint32_t offset)
{
    for (uint32_t i = 0; i < u->members.len; i++) {
        DeclId d = u->members.items[i];
        Decl *dp = &c->prog->decls.items[d];
        if (dp->file != file || !dp->item || c->files.items[file]->generated)
            continue;
        Span sp = item_span(c, d);
        if (offset >= sp.start && offset < sp.end)
            return d;
    }
    return 0;
}

/* The member whose item holds node `at` of `file`. */
static DeclId member_of_node(Compiler *c, Unit *u, uint32_t file, NodeId at)
{
    const Ast *ast = file_ast(c, file);
    if (!ast || at >= ast->nodes.len)
        return 0;
    Span ns = ast_span(ast, at);
    DeclId m = member_at(c, u, file, ns.start);
    if (!m || at > c->prog->decls.items[m].item)
        return 0;
    return m;
}

/* The dependencies of unit ui checked in this run: each declaration it
 * read outside itself, sorted and without repeats, with its deep
 * interface. False when one cannot be named in another run. */
static int cmp_cstrp(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool enc_deps(Compiler *c, UnitState *s, Unit *u, uint32_t ui, Buf *deps, uint32_t *ndeps)
{
    uint32_t nt = u->touched.len;
    uint32_t *t = incr_xcalloc(nt, sizeof *t);
    if (nt) {
        memcpy(t, u->touched.items, nt * sizeof *t);
        qsort(t, nt, sizeof *t, cmp_u32);
    }
    bool ok = true;
    for (uint32_t i = 0; i < nt; i++) {
        DeclId d = t[i];
        if (i && t[i - 1] == d)
            continue;
        if (s->unit_of[d] == ui + 1)
            continue;
        if (s->dclass[d] == DC_PRELUDE) {
            /* A module may hide a predeclared name (spec 10.2): the
             * unit's module must still not declare it. */
            const Decl *dp = &c->prog->decls.items[d];
            if (!dp->owner && dp->name && !dp->generic && strcmp(s->dmod[d], u->module)) {
                buf_cstr(deps, u->module);
                buf_cstr(deps, sym_text(&c->names, dp->name));
                buf_hash(deps, (Hash){ 0, 0 });
                (*ndeps)++;
            }
            continue;
        }
        /* A declaration imported from C is named like any other: its
         * header is read in every run (DESIGN.md 9.13). */
        if (s->dclass[d] != DC_USER) {
            ok = false;
            break;
        }
        buf_cstr(deps, s->dmod[d]);
        buf_cstr(deps, s->dkey[d]);
        buf_hash(deps, incr_dep_hash(s, d, u->module));
        (*ndeps)++;
    }
    free(t);
    /* The predeclared names it resolved, which its module must still not
     * declare (spec 10.2). */
    uint32_t nu = u->universe.len;
    const char **un = incr_xcalloc(nu + 1, sizeof *un);
    for (uint32_t i = 0; i < nu; i++)
        un[i] = sym_text(&c->names, u->universe.items[i]);
    if (nu)
        qsort(un, nu, sizeof *un, cmp_cstrp);
    for (uint32_t i = 0; ok && i < nu; i++) {
        if (i && !strcmp(un[i - 1], un[i]))
            continue;
        buf_cstr(deps, u->module);
        buf_cstr(deps, un[i]);
        buf_hash(deps, (Hash){ 0, 0 });
        (*ndeps)++;
    }
    free(un);
    return ok;
}

bool incr_unit_deps(Compiler *c, uint32_t ui, Buf *deps, uint32_t *ndeps)
{
    UnitState *s = c->incr->us;
    Unit *u = &s->units[ui];
    if (u->fresh)
        return !u->uncacheable && enc_deps(c, s, u, ui, deps, ndeps);
    if (u->ghost && !incr_ghost_record(c, u))
        return false;
    /* The record's: its signature, flags, then the dependencies. */
    Rd r = rd_init(u->entry + u->vpos, u->vlen);
    rd_hash(&r);
    rd_u8(&r);
    uint32_t n = rd_u32(&r);
    size_t start = r.pos;
    for (uint32_t i = 0; i < n && !r.bad; i++) {
        uint32_t l;
        rd_str(&r, &l);
        rd_str(&r, &l);
        rd_hash(&r);
    }
    if (r.bad)
        return false;
    buf_bytes(deps, u->entry + u->vpos + start, r.pos - start);
    *ndeps += n;
    return true;
}

uint8_t *incr_find_variant(Compiler *c, const char *kind, Hash key, const char *module, size_t *pos, size_t *len)
{
    struct Incr *in = c->incr;
    size_t elen;
    uint8_t *e = cache_read(&in->cache, kind, key, &elen);
    if (!e)
        return NULL;
    Rd r = rd_init(e, elen);
    if (rd_u32(&r) != CACHE_FORMAT) {
        free(e);
        return NULL;
    }
    uint32_t nv = rd_u32(&r);
    for (uint32_t i = 0; i < nv && !r.bad; i++) {
        uint32_t vl;
        const char *v = rd_str(&r, &vl);
        if (r.bad)
            break;
        Rd vr = rd_init(v, vl);
        rd_hash(&vr);
        if (deps_hold(in->us, &vr, module)) {
            *pos = (size_t)((const uint8_t *)v - e) + vr.pos;
            *len = vl - vr.pos;
            return e;
        }
    }
    free(e);
    return NULL;
}

/* The record of a unit checked in this run, or false if it cannot be
 * kept. */
static bool encode_record(Compiler *c, UnitState *s, Unit *u, uint32_t ui, const uint32_t *dg, uint32_t ndg,
                          Buf *out)
{
    Program *p = c->prog;
    Buf deps = { 0 };
    uint32_t ndeps = 0;
    Buf body = { 0 };
    bool ok = enc_deps(c, s, u, ui, &deps, &ndeps);
    /* Diagnostics. */
    bool errors = false;
    Buf diags = { 0 };
    uint32_t ndiags = 0;
    for (uint32_t i = 0; i < ndg && ok; i++) {
        const Diagnostic *g = &c->diags.items[dg[i]];
        DeclId m = member_at(c, u, g->file, g->offset);
        if (!m) {
            ok = false;
            break;
        }
        uint8_t phase = g->seq >= s->lower_seq;
        errors |= g->severity == SEV_ERROR && phase == 0;
        Span sp = item_span(c, m);
        buf_u8(&diags, (uint8_t)g->severity);
        buf_u8(&diags, phase);
        buf_cstr(&diags, g->slug);
        buf_cstr(&diags, s->dkey[m]);
        buf_u32(&diags, g->offset - sp.start);
        buf_u32(&diags, g->line);
        buf_u32(&diags, g->col);
        buf_u32(&diags, g->end > g->offset ? g->end - g->offset : 0);
        buf_cstr(&diags, g->message);
        ndiags++;
    }
    /* Types, instantiations and seeds. */
    Enc e = { .c = c, .s = s };
    Buf insts = { 0 };
    uint32_t ninsts = 0;
    for (uint32_t i = 0; i < u->tinsts.len && ok; i++) {
        const TInst *ti = &u->tinsts.items[i];
        /* One made while an argument was still being inferred
         * (`List.from(b[..n])`) is made again once it is known (zonk),
         * and is that one's: a replay needs only the latter. */
        bool open = false;
        for (uint32_t k = 0; k < ti->n && !open; k++)
            open = type_mentions_var(c, ti->args[k]);
        if (open)
            continue;
        ninsts++;
        if (ti->g >= s->ndecl || !s->dkey[ti->g]) {
            ok = false;
            break;
        }
        buf_cstr(&insts, s->dmod[ti->g]);
        buf_cstr(&insts, s->dkey[ti->g]);
        buf_u32(&insts, ti->n);
        for (uint32_t k = 0; k < ti->n; k++)
            buf_u32(&insts, incr_enc_type(&e, ti->args[k]));
    }
    Buf seeds = { 0 };
    for (uint32_t i = 0; i < u->seeds.len && ok; i++) {
        const Seed *sd = &u->seeds.items[i];
        DeclId m = member_of_node(c, u, sd->file, sd->at);
        if (!m || sd->fn >= s->ndecl || !s->dkey[sd->fn]) {
            ok = false;
            break;
        }
        buf_cstr(&seeds, s->dmod[sd->fn]);
        buf_cstr(&seeds, s->dkey[sd->fn]);
        buf_u32(&seeds, sd->n);
        for (uint32_t k = 0; k < sd->n; k++)
            buf_u32(&seeds, incr_enc_type(&e, sd->args[k]));
        const Decl *mp = &p->decls.items[m];
        buf_cstr(&seeds, s->dkey[m]);
        buf_u32(&seeds, mp->item - sd->at);
        buf_u32(&seeds, ast_node(file_ast(c, mp->file), sd->at)->kind);
    }
    Buf kedges = { 0 };
    for (uint32_t i = 0; i < u->kedges.len && ok; i++) {
        const KernelEdge *x = &u->kedges.items[i];
        DeclId m = member_of_node(c, u, x->file, x->at);
        if (!m) {
            ok = false;
            break;
        }
        buf_cstr(&kedges, s->dmod[x->from]);
        buf_cstr(&kedges, s->dkey[x->from]);
        buf_cstr(&kedges, s->dmod[x->to]);
        buf_cstr(&kedges, s->dkey[x->to]);
        const Decl *mp = &p->decls.items[m];
        buf_cstr(&kedges, s->dkey[m]);
        buf_u32(&kedges, mp->item - x->at);
        buf_u32(&kedges, ast_node(file_ast(c, mp->file), x->at)->kind);
        buf_u8(&kedges, x->flags);
        buf_u32(&kedges, x->nargs);
        for (uint32_t k = 0; k < x->nargs; k++) {
            const KernelCArg *a = &p->kernel_cargs.items[x->args + k];
            buf_u8(&kedges, a->kind);
            if (a->kind == KA_FN) {
                buf_cstr(&kedges, s->dmod[a->v]);
                buf_cstr(&kedges, s->dkey[a->v]);
            } else if (a->kind == KA_PAR || a->kind == KA_LIT) {
                buf_u32(&kedges, a->v);
                buf_u8(&kedges, a->dep);
            }
        }
    }
    ok = ok && !e.bad;
    if (ok && errors) {
        buf_cstr(&deps, "");
        buf_cstr(&deps, "");
        buf_hash(&deps, u->fullview);
        ndeps++;
        /* And its own declarations' whole interfaces, which its key covers
         * without a type's methods: an error may be a method it did not
         * find. */
        for (uint32_t i = 0; i < u->members.len; i++) {
            DeclId d = u->members.items[i];
            if (!s->dkey[d])
                continue;
            buf_cstr(&deps, s->dmod[d]);
            buf_cstr(&deps, s->dkey[d]);
            buf_hash(&deps, s->deep[d]);
            ndeps++;
        }
    }
    if (ok) {
        Hash depsig = hash_of(deps.p, deps.len);
        buf_hash(&body, depsig);
        buf_u8(&body, (uint8_t)((s->lowering_ran || u->quiet ? 1 : 0) | (errors ? 2 : 0)));
        buf_u32(&body, ndeps);
        buf_bytes(&body, deps.p, deps.len);
        buf_u32(&body, e.n);
        buf_bytes(&body, e.b.p, e.b.len);
        buf_u32(&body, ninsts);
        buf_bytes(&body, insts.p, insts.len);
        buf_u32(&body, u->seeds.len);
        buf_bytes(&body, seeds.p, seeds.len);
        buf_u32(&body, u->failed.len);
        for (uint32_t i = 0; i < u->failed.len; i++)
            buf_cstr(&body, s->dkey[u->failed.items[i]]);
        buf_u32(&body, u->kedges.len);
        buf_bytes(&body, kedges.p, kedges.len);
        buf_u32(&body, ndiags);
        buf_bytes(&body, diags.p, diags.len);
        *out = body;
    } else {
        buf_free(&body);
    }
    buf_free(&deps);
    buf_free(&diags);
    buf_free(&insts);
    buf_free(&seeds);
    buf_free(&kedges);
    buf_free(&e.b);
    return ok;
}

void incr_store_variant(Compiler *c, const char *kind, Hash key, const Buf *rec)
{
    struct Incr *in = c->incr;
    Buf out = { 0 };
    buf_u32(&out, CACHE_FORMAT);
    size_t len;
    uint8_t *old = cache_read(&in->cache, kind, key, &len);
    Hash sig;
    memcpy(&sig.lo, rec->p, 8);
    memcpy(&sig.hi, rec->p + 8, 8);
    const char *keep[UNIT_VARIANTS];
    uint32_t keep_len[UNIT_VARIANTS], nkeep = 0;
    if (old) {
        Rd r = rd_init(old, len);
        if (rd_u32(&r) == CACHE_FORMAT) {
            uint32_t nv = rd_u32(&r);
            for (uint32_t i = 0; i < nv && !r.bad && nkeep < UNIT_VARIANTS - 1; i++) {
                uint32_t vl;
                const char *v = rd_str(&r, &vl);
                if (r.bad || vl < 16)
                    break;
                Hash vs;
                memcpy(&vs.lo, v, 8);
                memcpy(&vs.hi, v + 8, 8);
                if (hash_eq(vs, sig))
                    continue;
                keep[nkeep] = v;
                keep_len[nkeep++] = vl;
            }
        }
    }
    buf_u32(&out, nkeep + 1);
    buf_str(&out, (const char *)rec->p, rec->len);
    for (uint32_t i = 0; i < nkeep; i++)
        buf_str(&out, keep[i], keep_len[i]);
    cache_write(&in->cache, kind, key, out.p, out.len);
    buf_free(&out);
    free(old);
}

void incr_units_finish(Compiler *c, bool store)
{
    struct Incr *in = c->incr;
    UnitState *s = in->us;
    if (!s)
        return;
    /* The diagnostics of each unit, in order. */
    uint32_t *dstart = incr_xcalloc(s->nunits + 2, sizeof *dstart);
    uint32_t *dg = incr_xcalloc(c->diags.len + 1, sizeof *dg);
    for (uint32_t i = 0; i < c->diags.len; i++) {
        uint32_t un = c->diags.items[i].unit;
        if (un && un <= s->nunits)
            dstart[un + 1]++;
    }
    for (uint32_t i = 1; i <= s->nunits + 1; i++)
        dstart[i] += dstart[i - 1];
    uint32_t *fill = incr_xcalloc(s->nunits + 2, sizeof *fill);
    memcpy(fill, dstart, (s->nunits + 2) * sizeof *fill);
    for (uint32_t i = 0; i < c->diags.len; i++) {
        uint32_t un = c->diags.items[i].unit;
        if (un && un <= s->nunits)
            dg[fill[un]++] = i;
    }
    free(fill);
    if (store)
        s->stored = incr_xcalloc(s->nunits + 1, 1);
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (store && u->fresh && !u->uncacheable) {
            Buf rec = { 0 };
            if (encode_record(c, s, u, i, dg + dstart[i + 1], dstart[i + 2] - dstart[i + 1], &rec)) {
                incr_store_variant(c, "unit", u->key, &rec);
                s->stored[i] = 1;
            }
            buf_free(&rec);
        }
    }
    if (store)
        incr_ghost_store(c, s, dg, dstart);
    for (uint32_t i = 0; i < s->nunits; i++) {
        free(s->units[i].entry);
        free(s->units[i].code_entry);
        free(s->units[i].kir_entry);
    }
    free(dstart);
    free(dg);
    free(s->units);
    free(s->dclass);
    free(s->dkey);
    free(s->dmod);
    free(s->idh);
    free(s->shallow);
    free(s->deep);
    free(s->unit_of);
    free(s->tstamp);
    free(s->dstamp);
    free(s->shallow_ext);
    free(s->deep_self);
    free(s->deep_ext);
    free(s->th);
    free(s->th_ok);
    free(s->type_stamp);
    incr_hmap_free(&s->ids);
    incr_hmap_free(&s->file_by_path);
    free(s->dstub);
    incr_hmap_free(&s->gids);
    free(s->gdecls);
    free(s->gunits);
    if (s->mdeps)
        for (uint32_t m = 0; m < c->prog->modules.len; m++)
            buf_free(&s->mdeps[m]);
    free(s->mdeps);
    free(s->mndeps);
    free(s->msig);
    free(s->mok);
    free(s->stored);
    free(s);
    in->us = NULL;
}
