/* Code generation with the build cache (incr.h; DESIGN.md 9.8, 9.9).
 *
 * A build with --cache makes the program's C as records, one per unit of
 * code generation (cgen.h, cname.h): a declaration's unit, an instance
 * of a generic function, an instantiation of a generic type. Each record
 * is kept in the cache under the unit's code key with the dependencies
 * it was made with, and is made again only when no record of its key has
 * dependencies that hold, which a unit checked in this run never has
 * (incr_plan checks a unit again whose code is missing). The records of
 * one module become one translation unit (cg_write_tu), which main.c
 * compiles through the object cache.
 *
 * The records needed are those of every declaration unit with code, and
 * of every unit their records name: the instances and generic types they
 * use, found from the records themselves, so a record kept from an
 * earlier run brings in what it uses without its body being lowered. */
#define _POSIX_C_SOURCE 200809L

#include "incr_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include "platform.h"

#include "cgen.h"
#include "cname.h"
#include "kir.h"
#include "lower.h"
#include "types.h"

/* Bumped whenever cgen.c changes the C it writes for the same KIR. */
#define CGEN_VERSION 55

enum { CU_DECL, CU_INST, CU_TYPE };

typedef struct CodeUnit {
    Hash id;                    /* the owner hash naming the unit (cname.h) */
    Hash key;
    uint8_t kind;
    uint32_t ui;                /* CU_DECL: the declaration unit */
    InstId inst;                /* CU_INST */
    TypeId type;                /* CU_TYPE */
    const char *module;         /* the module whose translation unit holds it */
    const CgRecord *rec;        /* NULL until needed for a unit of a module left unchecked */
    Hash rhash;                 /* the hash of its encoded record */
    /* A unit of a module left unchecked (incr_ghost.c), known from its
     * module's code summary: what its record says. */
    bool ghost;
    /* The owners its record names: first the ncode whose code it calls or
     * names (code_edge), then those it names only types of. */
    const Hash *dem;
    uint32_t ndem, ncode;
    bool long_fn, root, c_exports;
} CodeUnit;

typedef struct Code {
    Compiler *c;
    KirProgram *kp;
    CheckResult *r;
    UnitState *s;
    CgShared *sh;
    Vec(CodeUnit) cus;
    HMap by_id;                 /* id -> index + 1 */
    HMap type_ix;               /* CU_TYPE id -> TypeId */
    HMap inst_ix;               /* CU_INST id -> InstId */
    bool indexed;
    const KirBody **body;       /* per InstId */
    uint32_t nbody;
    U32Map global_ix;           /* DeclId -> index in kp->globals + 1 */
    /* The field defaults and `where` checks each unit owns: a list per
     * unit through the instances. */
    uint32_t *owned_head, *owned_next;
    bool failed;
    bool demanded;              /* units to make in the next attempt (demand_desc) */
    bool noted;                 /* the last demand_desc that failed noted one */
} Code;

/* ---- Keys ------------------------------------------------------------------------- */

/* What the C of every unit depends on beyond its inputs (test-contract
 * 1, "Debugging and profiling"): the root module's name, which symbols
 * spell (cn_module_sym), and `--opt=debug`, which names the variables. */
static Hash code_env(Compiler *c)
{
    Hasher h;
    hasher_init(&h, 0xC0DF);
    incr_hash_cstr(&h, c->root_sym);
    hasher_u32(&h, c->opt_debug);
    return hasher_done(&h);
}

static Hash code_key(Compiler *c, uint32_t kind, Hash a, Hash b)
{
    Hasher h;
    hasher_init(&h, 0xC0DE);
    hasher_u32(&h, CGEN_VERSION);
    hasher_hash(&h, code_env(c));
    hasher_u32(&h, kind);
    hasher_hash(&h, a);
    hasher_hash(&h, b);
    return hasher_done(&h);
}

/* Whether a field of generic type d has a call for its default (4.4):
 * that call's body does not depend on the type parameters, and d's unit
 * owns it (lower_decl_extras), as a type that is not generic does. */
static bool generic_default_call(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    const Ast *ast = file_ast(c, dp->file);
    if (!ast || dp->kind == DK_UNION)
        return false;
    uint32_t nv = dp->kind == DK_ENUM ? dp->count : 1;
    for (uint32_t v = 0; v < nv; v++) {
        uint32_t first = dp->first, n = dp->count;
        if (dp->kind == DK_ENUM) {
            first = decl_variant(c, d, v)->first_field;
            n = decl_variant(c, d, v)->field_count;
        }
        for (uint32_t i = 0; i < n; i++) {
            NodeId def = c->prog->fields.items[first + i].default_value;
            if (def && ast_node(ast, def)->kind == N_CALL)
                return true;
        }
    }
    return false;
}

/* Whether member d has code of its own: a function with a body, a type,
 * a module-level variable. Generic declarations have none, their
 * instances do, but for the bodies a generic type owns: the calls of its
 * field defaults, and a distinct type's (the `where` checks of its
 * instances are their own, CU_TYPE). */
static bool has_code(Compiler *c, DeclId d)
{
    const Decl *dp = decl_get(c, d);
    switch (dp->kind) {
    case DK_FN:
        return !dp->ntparams && !(dp->attrs & DA_EXTERN);
    case DK_STRUCT: case DK_ENUM: case DK_UNION:
        return !dp->ntparams || generic_default_call(c, d);
    case DK_DISTINCT:
        return true;
    case DK_CONST:
        return dp->name && type_kind(c, dp->type) == TY_ARRAY;
    case DK_LET: case DK_VAR: case DK_ONCE_LET: case DK_TASK_LOCAL:
        return dp->name != 0;
    default:
        return false;
    }
}

static bool unit_has_code(Compiler *c, const Unit *u)
{
    for (uint32_t i = 0; i < u->members.len; i++)
        if (has_code(c, u->members.items[i]))
            return true;
    return false;
}

bool incr_code_find(Compiler *c, Unit *u)
{
    if (!unit_has_code(c, u))
        return true;
    free(u->code_entry);
    u->code_entry = incr_find_variant(c, "code", code_key(c, CU_DECL, u->key, (Hash){ 0, 0 }), u->module, &u->code_pos,
                                      &u->code_len);
    free(u->kir_entry);
    u->kir_entry = NULL;
    if (u->code_entry)
        return true;
    /* Else its code is made from the KIR a run kept that checked it but
     * made no code (incr_kir.c). */
    if (c->incr->kir_off || !incr_kir_unit(c, u))
        return false;
    u->kir_entry = incr_find_variant(c, "kir", incr_kir_key(u->key), u->module, &u->kir_pos, &u->kir_len);
    return u->kir_entry != NULL;
}

/* The declarations a type names, through instantiations to their
 * generics and arguments, into out (without repeats). */
void incr_type_decls(Compiler *c, TypeId t, U32Map *seen, DeclList *out, int depth)
{
    if (t < TY_FIRST_CONSTRUCTED || depth > 64)
        return;
    uint32_t v;
    if (u32map_get(seen, t | 0x80000000u, &v))
        return;
    u32map_put(&c->arena, seen, t | 0x80000000u, 1);
    const Type ty = *type_get(c, t);
    switch (type_a_mode(ty.kind)) {
    case CNF_TYPE:
        incr_type_decls(c, ty.a, seen, out, depth + 1);
        break;
    case CNF_DECL:
        if (ty.a) {
            const Decl *dp = decl_get(c, ty.a);
            if (dp->generic) {
                if (!u32map_get(seen, dp->generic, &v)) {
                    u32map_put(&c->arena, seen, dp->generic, 1);
                    vec_push(&c->arena, out, dp->generic);
                }
                for (uint32_t i = 0; i < decl_get(c, dp->generic)->ntparams; i++)
                    incr_type_decls(c, dp->targs[i], seen, out, depth + 1);
            } else if (!u32map_get(seen, ty.a, &v)) {
                u32map_put(&c->arena, seen, ty.a, 1);
                vec_push(&c->arena, out, ty.a);
            }
        }
        break;
    default:
        break;
    }
    if (type_n_mode(ty.kind, ty.flags) == CNF_TYPE)
        incr_type_decls(c, (TypeId)ty.n, seen, out, depth + 1);
    uint32_t len = type_list_len(c, t);
    for (uint32_t i = 0; i < len; i++)
        if (type_list_is_type(ty.kind, i))
            incr_type_decls(c, type_list(c, t)[i], seen, out, depth + 1);
}

/* The key and dependencies of the code of generic g with arguments
 * targs: g's unit's key and dependencies, and the key and deep interface
 * of each declaration the arguments name (spec 8.7). False when they
 * cannot be named in another run. */
static bool generic_inputs(Code *cd, uint32_t kind, Hash name, DeclId g, const TypeId *targs, uint32_t n,
                           Hash *key, Buf *deps, uint32_t *ndeps, DeclList *named)
{
    Compiler *c = cd->c;
    UnitState *s = cd->s;
    if (g >= s->ndecl || !s->unit_of[g])
        return false;
    uint32_t gu = s->unit_of[g] - 1;
    if (s->units[gu].uncacheable || !incr_unit_deps(c, gu, deps, ndeps))
        return false;
    Hasher h;
    hasher_init(&h, 0x1257);
    hasher_hash(&h, name);
    hasher_hash(&h, s->units[gu].key);
    U32Map seen = { 0 };
    DeclList ds = { 0 };
    for (uint32_t i = 0; i < n; i++)
        incr_type_decls(c, targs[i], &seen, &ds, 0);
    for (uint32_t i = 0; i < ds.len; i++) {
        DeclId d = ds.items[i];
        if (d >= s->ndecl)
            return false;
        if (s->dclass[d] == DC_PRELUDE)
            continue;
        if (s->dclass[d] != DC_USER || !s->unit_of[d] || s->units[s->unit_of[d] - 1].uncacheable)
            return false;
        hasher_hash(&h, s->units[s->unit_of[d] - 1].key);
        vec_push(&c->arena, named, d);
        buf_cstr(deps, s->dmod[d]);
        buf_cstr(deps, s->dkey[d]);
        buf_hash(deps, incr_dep_hash(s, d, s->units[gu].module));
        (*ndeps)++;
    }
    *key = code_key(cd->c, kind, hasher_done(&h), (Hash){ 0, 0 });
    return true;
}

/* ---- Records ------------------------------------------------------------------------ */

static uint32_t cu_add(Code *cd, CodeUnit cu)
{
    vec_push(&cd->c->arena, &cd->cus, cu);
    incr_hmap_put(&cd->by_id, cu.id, cd->cus.len);
    return cd->cus.len - 1;
}

static const KirBody *body_of(Code *cd, InstId inst)
{
    return inst && inst < cd->nbody ? cd->body[inst] : NULL;
}

static void index_bodies(Code *cd)
{
    KirProgram *kp = cd->kp;
    uint32_t n = kp->instances.len + 1;
    if (n > cd->nbody) {
        const KirBody **b = arena_alloc(&cd->c->arena, n * sizeof *b);
        memset(b, 0, n * sizeof *b);
        cd->body = b;
        cd->nbody = n;
    }
    for (uint32_t i = 0; i < kp->bodies.len; i++)
        cd->body[kp->bodies.items[i]->inst] = kp->bodies.items[i];
}

static bool add_body(Code *cd, Cgen *g, InstId inst)
{
    const KirBody *b = body_of(cd, inst);
    if (!b)
        return false;
    cg_add_body(g, b);
    return true;
}

/* The code of nominal type t, with an enum's payload types. */
static void add_type(Code *cd, Cgen *g, TypeId t)
{
    Compiler *c = cd->c;
    uint32_t drop = lower_type_glue(c, cd->kp, t);
    cg_add_type_code(g, t, drop);
    if (type_kind(c, t) != TY_ENUM)
        return;
    DeclId d = type_decl(c, t);
    for (uint32_t v = 0; v < decl_get(c, d)->count; v++) {
        if (!decl_variant(c, d, v)->payload)
            continue;
        TypeId pt = type_payload(c, d, v);
        drop = lower_type_glue(c, cd->kp, pt);
        cg_add_type_code(g, pt, drop);
    }
}

/* Makes the record of unit cu from this run's KIR. */
static const CgRecord *generate(Code *cd, CodeUnit *cu)
{
    Compiler *c = cd->c;
    KirProgram *kp = cd->kp;
    Cgen *g = cg_begin(c, kp, (CgOpts){ .split = true, .self = cu->id, .sh = cd->sh });
    bool ok = true;
    if (cu->kind == CU_DECL) {
        Unit *u = &cd->s->units[cu->ui];
        for (uint32_t i = 0; i < u->members.len; i++) {
            DeclId d = u->members.items[i];
            const Decl *dp = decl_get(c, d);
            if (!has_code(c, d))
                continue;
            uint32_t inst = 0, gi = 0;
            switch (dp->kind) {
            case DK_FN:
                if (u32map_get(&kp->plain_inst, d, &inst))
                    add_body(cd, g, inst);
                break;
            case DK_STRUCT: case DK_ENUM: case DK_UNION:
                if (!dp->ntparams && !type_c_enum_int(c, dp->type))
                    add_type(cd, g, dp->type);
                break;
            default:
                if (u32map_get(&cd->global_ix, d, &gi))
                    cg_add_global(g, d, &kp->global_init.items[gi - 1]);
                if (dp->kind == DK_ONCE_LET && u32map_get(&kp->plain_inst, d, &inst))
                    ok &= add_body(cd, g, inst);
                break;
            }
            if (d == c->prog->main)
                cg_add_main(g);
        }
        /* The bodies the unit's types own (lower_decl_extras). */
        for (uint32_t i = cd->owned_head ? cd->owned_head[cu->ui] : 0; i; i = cd->owned_next[i])
            add_body(cd, g, i);
    } else if (cu->kind == CU_INST) {
        ok = add_body(cd, g, cu->inst);
    } else {
        add_type(cd, g, cu->type);
    }
    const CgRecord *rec = ok ? cg_end(g) : NULL;
    if (!rec && ok)
        cd->failed = true;
    return rec;
}

/* Whether the record defines code of its own unit, for the log. */
static bool defines_own(const CgRecord *r, Hash self)
{
    for (uint32_t i = 0; i < r->pieces.len; i++) {
        const CgPiece *p = &r->pieces.items[i];
        if (!p->ext && (p->kind == CK_MAIN || hash_eq(p->owner, self)))
            return true;
    }
    return false;
}

static void log_cu(Code *cd, const CodeUnit *cu)
{
    Compiler *c = cd->c;
    if (cu->kind == CU_DECL) {
        Unit *u = &cd->s->units[cu->ui];
        if (defines_own(cu->rec, cu->id))
            incr_log_unit(c, "codegen", u->module, u->name, NULL, NULL, 0, false);
    } else if (cu->kind == CU_INST) {
        const KirInstance *in = &cd->kp->instances.items[cu->inst];
        incr_log_codegen(c, in->fn, in->targs, in->ntargs);
    } else {
        const Decl *dp = decl_get(c, type_decl(c, cu->type));
        incr_log_codegen(c, dp->generic, dp->targs, decl_get(c, dp->generic)->ntparams);
    }
}

/* Stores the record of cu (encoded: rec) under its key, with its
 * dependencies. */
static void store(Code *cd, const CodeUnit *cu, const Buf *rec, const Buf *deps, uint32_t ndeps)
{
    Buf v = { 0 };
    buf_hash(&v, hash_of(deps->p, deps->len));
    buf_u32(&v, ndeps);
    buf_bytes(&v, deps->p, deps->len);
    buf_bytes(&v, rec->p, rec->len);
    incr_store_variant(cd->c, "code", cu->key, &v);
    buf_free(&v);
}

static Hash desc_key(Hash owner)
{
    Hasher h;
    hasher_init(&h, 0xcde5);
    hasher_u32(&h, CACHE_FORMAT);
    hasher_hash(&h, owner);
    return hasher_done(&h);
}

/* What names the record of an instance or generic type in another run,
 * where neither may be known (demand): its generic and the declarations
 * its arguments name, from which its key is made again, then its
 * arguments, in a type table of their own, so that a run that has no
 * record of it can make it (incr_demanded). The layout is that of a seed
 * of a summary (incr_ghost.c put_seed) but for the kind. */
static void store_desc(Code *cd, const CodeUnit *cu, DeclId g, const TypeId *targs, uint32_t n,
                       const DeclList *named)
{
    struct Incr *in = cd->c->incr;
    UnitState *s = cd->s;
    Hash key = desc_key(cu->id);
    if (cache_has(&in->cache, "cudesc", key))
        return;
    Buf b = { 0 };
    buf_u8(&b, cu->kind);
    buf_cstr(&b, s->dmod[g]);
    buf_cstr(&b, s->dkey[g]);
    buf_u32(&b, named->len);
    for (uint32_t i = 0; i < named->len; i++) {
        buf_cstr(&b, s->dmod[named->items[i]]);
        buf_cstr(&b, s->dkey[named->items[i]]);
    }
    Enc e = { .c = cd->c, .s = s };
    uint32_t *refs = arena_alloc(&cd->c->arena, (n + 1) * sizeof *refs);
    for (uint32_t i = 0; i < n; i++)
        refs[i] = incr_enc_type(&e, targs[i]);
    if (e.bad) {
        buf_free(&e.b);
        buf_free(&b);
        return;
    }
    Buf tab = { 0 };
    buf_u32(&tab, e.n);
    buf_bytes(&tab, e.b.p, e.b.len);
    buf_u32(&b, (uint32_t)tab.len);
    buf_bytes(&b, tab.p, tab.len);
    buf_free(&tab);
    buf_u32(&b, n);
    for (uint32_t i = 0; i < n; i++)
        buf_u32(&b, refs[i]);
    buf_free(&e.b);
    cache_write(&in->cache, "cudesc", key, b.p, b.len);
    buf_free(&b);
}

/* Finds or makes the record of cu. */
static bool settle(Code *cd, uint32_t ix)
{
    Compiler *c = cd->c;
    CodeUnit *cu = &cd->cus.items[ix];
    Buf deps = { 0 };
    uint32_t ndeps = 0;
    bool cacheable;
    if (cu->kind == CU_DECL) {
        Unit *u = &cd->s->units[cu->ui];
        cu->key = code_key(c, CU_DECL, u->key, (Hash){ 0, 0 });
        if (!u->fresh && u->code_entry) {
            Rd r = rd_init(u->code_entry + u->code_pos, u->code_len);
            cu->rec = cg_decode(&c->arena, &r);
            cu->rhash = hash_of(u->code_entry + u->code_pos, u->code_len);
            return cu->rec != NULL;
        }
        /* Checked in this run, or its KIR kept (incr_kir.c). */
        if (!u->fresh && !u->kir_entry)
            return false;
        cacheable = incr_unit_deps(c, cu->ui, &deps, &ndeps);
    } else {
        DeclId g;
        const TypeId *targs;
        uint32_t n;
        if (cu->kind == CU_INST) {
            const KirInstance *in = &cd->kp->instances.items[cu->inst];
            g = in->fn;
            targs = in->targs;
            n = in->ntargs;
        } else {
            const Decl *dp = decl_get(c, type_decl(c, cu->type));
            g = dp->generic;
            targs = dp->targs;
            n = decl_get(c, g)->ntparams;
        }
        DeclList named = { 0 };
        cacheable = generic_inputs(cd, cu->kind, cu->id, g, targs, n, &cu->key, &deps, &ndeps, &named);
        if (cacheable) {
            store_desc(cd, cu, g, targs, n, &named);
            size_t pos, len;
            uint8_t *e = incr_find_variant(c, "code", cu->key, cd->s->units[cd->s->unit_of[g] - 1].module,
                                           &pos, &len);
            if (e) {
                Rd r = rd_init(e + pos, len);
                cu->rec = cg_decode(&c->arena, &r);
                cu->rhash = hash_of(e + pos, len);
                free(e);
                if (cu->rec) {
                    buf_free(&deps);
                    return true;
                }
            }
        }
    }
    cu->rec = generate(cd, cu);
    cu = &cd->cus.items[ix];
    if (cu->rec) {
        log_cu(cd, cu);
        Buf rec = { 0 };
        cg_encode(cu->rec, &rec);
        cu->rhash = hash_of(rec.p, rec.len);
        if (cacheable)
            store(cd, cu, &rec, &deps, ndeps);
        buf_free(&rec);
    }
    buf_free(&deps);
    return cu->rec != NULL;
}

/* The units of instances and generic types this run knows, by id. */
static void index_units(Code *cd)
{
    Compiler *c = cd->c;
    KirProgram *kp = cd->kp;
    cd->indexed = true;
    for (TypeId t = TY_FIRST_CONSTRUCTED; t < c->types->types.len; t++) {
        TypeKind k = type_kind(c, t);
        if ((k == TY_STRUCT || k == TY_ENUM || k == TY_UNION) && decl_get(c, type_decl(c, t))->generic
            && !type_is_open(c, t))
            incr_hmap_put(&cd->type_ix, cn_unit_type(c, t), t);
    }
    for (InstId i = 1; i < kp->instances.len; i++) {
        const KirInstance *in = &kp->instances.items[i];
        if (in->kind == KI_FN && in->ntargs && body_of(cd, i))
            incr_hmap_put(&cd->inst_ix, cn_unit_inst(c, in->fn, in->targs, in->ntargs), i);
    }
}

/* Adds the unit named `owner` that this run neither checked nor lowered,
 * named by a record of a unit it did not make: from its description
 * (store_desc), its record kept from an earlier run. */
static bool demand_desc(Code *cd, Hash owner)
{
    Compiler *c = cd->c;
    struct Incr *in = c->incr;
    size_t len;
    uint8_t *e = cache_read(&in->cache, "cudesc", desc_key(owner), &len);
    if (!e)
        return false;
    Rd r = rd_init(e, len);
    uint8_t kind = rd_u8(&r);
    uint32_t gml, gkl;
    const char *gm = rd_str(&r, &gml), *gk = rd_str(&r, &gkl);
    Hash gkey = { 0, 0 };
    bool ok = !r.bad && (kind == CU_INST || kind == CU_TYPE) && incr_unit_key_of(c, gm, gml, gk, gkl, &gkey);
    Hasher h;
    hasher_init(&h, 0x1257);
    hasher_hash(&h, owner);
    hasher_hash(&h, gkey);
    uint32_t n = ok ? rd_u32(&r) : 0;
    for (uint32_t i = 0; i < n && ok; i++) {
        uint32_t ml, kl;
        const char *m = rd_str(&r, &ml), *k = rd_str(&r, &kl);
        Hash uk;
        ok = !r.bad && incr_unit_key_of(c, m, ml, k, kl, &uk);
        if (ok)
            hasher_hash(&h, uk);
    }
    if (ok) {
        uint32_t tl = rd_u32(&r);
        (void)rd_bytes(&r, tl);
        uint32_t na = rd_u32(&r);
        for (uint32_t i = 0; i < na && !r.bad; i++)
            (void)rd_u32(&r);
    }
    ok = ok && rd_end(&r);
    char *module = ok ? arena_strndup(&c->arena, gm, gml) : NULL;
    if (!ok) {
        free(e);
        return false;
    }
    Hash key = code_key(c, kind, hasher_done(&h), (Hash){ 0, 0 });
    size_t pos;
    uint8_t *v = incr_find_variant(c, "code", key, module, &pos, &len);
    if (!v) {
        /* Not made yet, such as an instance of a generic whose body this
         * run checks, which no unit checked in this run uses: the next
         * attempt checks it (9.11). */
        if (in->ghosts)
            cd->noted = incr_demanded(c, owner, e, r.len, kind == CU_INST);
        free(e);
        return false;
    }
    free(e);
    e = v;
    Rd rr = rd_init(e + pos, len);
    const CgRecord *rec = cg_decode(&c->arena, &rr);
    Hash rh = hash_of(e + pos, len);
    free(e);
    if (!rec)
        return false;
    cu_add(cd, (CodeUnit){ .id = owner, .key = key, .kind = kind, .module = module, .rec = rec, .rhash = rh });
    return true;
}

/* Adds the unit named `owner`, which a record names. */
static bool demand(Code *cd, Hash owner)
{
    if (incr_hmap_get(&cd->by_id, owner))
        return true;
    if (!cd->indexed)
        index_units(cd);
    uint32_t v = incr_hmap_get(&cd->type_ix, owner);
    if (v && v != HMAP_AMBIGUOUS) {
        const Decl *dp = decl_get(cd->c, type_decl(cd->c, v));
        uint32_t ix = cu_add(cd, (CodeUnit){
            .id = owner, .kind = CU_TYPE, .type = v,
            .module = incr_module_name(cd->c, decl_get(cd->c, dp->generic)->module),
        });
        return settle(cd, ix);
    }
    v = incr_hmap_get(&cd->inst_ix, owner);
    if (v && v != HMAP_AMBIGUOUS) {
        const KirInstance *in = &cd->kp->instances.items[v];
        uint32_t ix = cu_add(cd, (CodeUnit){
            .id = owner, .kind = CU_INST, .inst = v,
            .module = incr_module_name(cd->c, decl_get(cd->c, in->fn)->module),
        });
        return settle(cd, ix);
    }
    return demand_desc(cd, owner);
}

/* ---- Units of modules left unchecked ------------------------------------------- */

/* Whether ext piece p of a record names code of its owner's unit that
 * the record's code needs in the link: anything but a type, whose
 * definition each translation unit writes itself from the owner's record
 * (cg_write_tu). */
static bool code_edge(const CgPiece *p)
{
    return p->ext && !hash_zero(p->owner) && p->kind != CK_TYPE;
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

/* The owners record r names (CodeUnit.dem), each once: those of its code
 * edges first, *ncode of them. */
static Hash *rec_owners(Arena *a, const CgRecord *r, uint32_t *n, uint32_t *ncode)
{
    Hash *h = arena_alloc(a, (r->pieces.len + 1) * sizeof *h);
    uint32_t k = 0;
    for (int pass = 0; pass < 2; pass++) {
        uint32_t from = k;
        for (uint32_t i = 0; i < r->pieces.len; i++) {
            const CgPiece *p = &r->pieces.items[i];
            if (p->ext && !hash_zero(p->owner) && code_edge(p) == (pass == 0))
                h[k++] = p->owner;
        }
        if (k - from > 1)
            qsort(h + from, k - from, sizeof *h, cmp_hash);
        uint32_t m = from;
        for (uint32_t i = from; i < k; i++) {
            if (i > from && hash_eq(h[i], h[i - 1]))
                continue;
            /* An owner of code edges is not repeated among the others. */
            if (pass == 1 && bsearch(&h[i], h, *ncode, sizeof *h, cmp_hash))
                continue;
            h[m++] = h[i];
        }
        k = m;
        if (pass == 0)
            *ncode = k;
    }
    *n = k;
    return h;
}

/* A module's code summary ("cdecl", keyed by its summary's key and
 * signature, incr_ghost.c): each unit with code, by id, with its code
 * key, the hash of its record, and what of the record the other modules'
 * code needs: the owners it names (those of its code edges first),
 * whether it is a root, whether it is long, and whether it exports to C. */
static void put_cdecl(Arena *a, const CodeUnit *cu, Buf *b)
{
    const CgRecord *r = cu->rec;
    buf_hash(b, cu->id);
    buf_hash(b, cu->key);
    buf_hash(b, cu->rhash);
    buf_u8(b, (uint8_t)(r->long_fn | r->root << 1 | r->c_exports << 2));
    uint32_t n, ncode;
    Hash *h = rec_owners(a, r, &n, &ncode);
    buf_u32(b, n);
    buf_u32(b, ncode);
    for (uint32_t i = 0; i < n; i++)
        buf_hash(b, h[i]);
}

static bool ghost_units(Code *cd)
{
    Compiler *c = cd->c;
    struct Incr *in = c->incr;
    for (uint32_t gi = 0; gi < in->ngm && in->ghosts; gi++) {
        GMod *g = &in->gm[gi];
        if (!gm_ghost(g) || !g->valid)
            continue;
        size_t len;
        uint8_t *e = cache_read(&in->cache, "cdecl", incr_cdecl_key(g, g->sig, code_env(c)), &len);
        if (!e) {
            incr_promote(c, g->name);
            return false;
        }
        const char *module = arena_strndup(&c->arena, g->name, strlen(g->name));
        Rd r = rd_init(e, len);
        bool ok = rd_u32(&r) == CACHE_FORMAT;
        uint32_t n = ok ? rd_u32(&r) : 0;
        for (uint32_t i = 0; i < n && ok && !r.bad; i++) {
            CodeUnit cu = { .kind = CU_DECL, .ghost = true, .module = module };
            cu.id = rd_hash(&r);
            cu.key = rd_hash(&r);
            cu.rhash = rd_hash(&r);
            uint8_t fl = rd_u8(&r);
            cu.long_fn = fl & 1;
            cu.root = (fl & 2) != 0;
            cu.c_exports = (fl & 4) != 0;
            cu.ndem = rd_u32(&r);
            cu.ncode = rd_u32(&r);
            if (r.bad || cu.ndem > len || cu.ncode > cu.ndem)
                break;
            Hash *dem = arena_alloc(&c->arena, (cu.ndem + 1) * sizeof *dem);
            for (uint32_t k = 0; k < cu.ndem; k++)
                dem[k] = rd_hash(&r);
            cu.dem = dem;
            if (r.bad || incr_hmap_get(&cd->by_id, cu.id)) {
                ok = false;
                break;
            }
            cu_add(cd, cu);
        }
        ok = ok && rd_end(&r);
        free(e);
        if (!ok) {
            incr_promote(c, g->name);
            return false;
        }
    }
    return true;
}

/* The record of a unit of a module left unchecked, when a translation
 * unit is written again. */
static bool load_ghost(Code *cd, CodeUnit *cu)
{
    Compiler *c = cd->c;
    size_t pos, len;
    uint8_t *e = incr_find_variant(c, "code", cu->key, cu->module, &pos, &len);
    if (!e)
        return false;
    Rd r = rd_init(e + pos, len);
    const CgRecord *rec = hash_eq(hash_of(e + pos, len), cu->rhash) ? cg_decode(&c->arena, &r) : NULL;
    free(e);
    cu->rec = rec;
    return rec != NULL;
}

/* Stores the code summary of each module checked in this run that may
 * be left unchecked in a later one. */
static void store_cdecls(Code *cd)
{
    Compiler *c = cd->c;
    struct Incr *in = c->incr;
    Program *p = c->prog;
    if (!in->gm)
        return;
    for (ModuleId m = 0; m < p->modules.len; m++) {
        Module *mod = module_get(c, m);
        const char *name = incr_module_name(c, m);
        if (mod->stub || !name || !strncmp(name, "std/", 4))
            continue;
        GMod *g = incr_gm_find(in, name);
        Hash sig;
        if (!g || g->state == GM_MISSING || hash_zero(g->mk) || !incr_module_deps(c, m, &sig))
            continue;
        Hash key = incr_cdecl_key(g, sig, code_env(c));
        if (cache_has(&in->cache, "cdecl", key))
            continue;
        Buf b = { 0 };
        uint32_t n = 0;
        bool ok = true;
        for (uint32_t i = 0; i < cd->cus.len; i++) {
            const CodeUnit *cu = &cd->cus.items[i];
            if (cu->kind != CU_DECL || strcmp(cu->module, name))
                continue;
            if (cu->ghost || !cu->rec || cd->s->units[cu->ui].uncacheable) {
                ok = false;
                break;
            }
            put_cdecl(&c->arena, cu, &b);
            n++;
        }
        if (ok) {
            Buf e = { 0 };
            buf_u32(&e, CACHE_FORMAT);
            buf_u32(&e, n);
            buf_bytes(&e, b.p, b.len);
            cache_write(&in->cache, "cdecl", key, e.p, e.len);
            buf_free(&e);
        }
        buf_free(&b);
    }
}

/* ---- Translation units ------------------------------------------------------------------ */

/* What writing a translation unit read: the records of other units it
 * resolved, which its memo depends on. */
typedef struct TuCtx {
    Code *cd;
    const char *module;         /* the module whose file is written */
    Buf used;
    uint32_t nresolved;
    bool bad;
} TuCtx;

static const CgRecord *tu_resolve(void *ctx, Hash owner)
{
    TuCtx *tc = ctx;
    Code *cd = tc->cd;
    uint32_t v = incr_hmap_get(&cd->by_id, owner);
    if (!v || v == HMAP_AMBIGUOUS)
        return NULL;
    CodeUnit *cu = &cd->cus.items[v - 1];
    if (!cu->rec && !load_ghost(cd, cu)) {
        tc->bad = true;
        return NULL;
    }
    buf_hash(&tc->used, owner);
    buf_hash(&tc->used, cu->rhash);
    tc->nresolved++;
    return cu->rec;
}

/* The record of an `@inline` function that the file copies (cg_write_tu):
 * of another module only. Its record is then among those the memo of the
 * file depends on, so that an edit of the function's body writes the
 * files of the modules that call it again, and no other edit does. */
static const CgRecord *tu_inline(void *ctx, Hash owner)
{
    TuCtx *tc = ctx;
    Code *cd = tc->cd;
    uint32_t v = incr_hmap_get(&cd->by_id, owner);
    if (!v || v == HMAP_AMBIGUOUS || !strcmp(cd->cus.items[v - 1].module, tc->module))
        return NULL;
    return tu_resolve(ctx, owner);
}

typedef struct ModRec {
    const char *module;
    Hash id;
    uint32_t ix;
} ModRec;

static int cmp_modrec(const void *a, const void *b)
{
    const ModRec *x = a, *y = b;
    int r = strcmp(x->module, y->module);
    if (r)
        return r;
    if (x->id.hi != y->id.hi)
        return x->id.hi < y->id.hi ? -1 : 1;
    if (x->id.lo != y->id.lo)
        return x->id.lo < y->id.lo ? -1 : 1;
    return 0;
}

/* Whether a memo variant of a translation unit holds: the records it
 * resolved are as they were. Consumes them. */
static bool tu_memo_holds(Code *cd, Rd *r)
{
    uint32_t n = rd_u32(r);
    bool ok = true;
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        Hash id = rd_hash(r), rh = rd_hash(r);
        uint32_t v = incr_hmap_get(&cd->by_id, id);
        ok = ok && v && v != HMAP_AMBIGUOUS && hash_eq(cd->cus.items[v - 1].rhash, rh);
    }
    return ok && !r->bad;
}

/* The translation unit of one module, from the records of its units
 * (sorted by id): known by the hash of its text when a memo of it holds,
 * else written. */
static bool module_tu(Code *cd, TuCtx *tc, const ModRec *mr, uint32_t n, IncrTu *out)
{
    Compiler *c = cd->c;
    struct Incr *in = c->incr;
    const char *module = mr[0].module;
    Hasher oh;
    hasher_init(&oh, 0x7e31);
    hasher_u32(&oh, n);
    bool long_fn = false;
    for (uint32_t k = 0; k < n; k++) {
        const CodeUnit *cu = &cd->cus.items[mr[k].ix];
        hasher_hash(&oh, cu->id);
        hasher_hash(&oh, cu->rhash);
        long_fn |= cu->rec ? cu->rec->long_fn : cu->long_fn;
    }
    Hasher kh;
    hasher_init(&kh, 0x7e30);
    hasher_u32(&kh, CACHE_FORMAT);
    hasher_u32(&kh, CGEN_VERSION);
    hasher_hash(&kh, in->self);
    incr_hash_cstr(&kh, module);
    hasher_hash(&kh, hasher_done(&oh));
    Hash key = hasher_done(&kh);
    *out = (IncrTu){ .module = module, .long_fn = long_fn };
    size_t len;
    uint8_t *e = in->need_text ? NULL : cache_read(&in->cache, "tumemo", key, &len);
    if (e) {
        Rd r = rd_init(e, len);
        uint32_t nv = rd_u32(&r) == CACHE_FORMAT ? rd_u32(&r) : 0;
        bool hit = false;
        for (uint32_t i = 0; i < nv && !r.bad && !hit; i++) {
            uint32_t vl;
            const char *v = rd_str(&r, &vl);
            Rd vr = rd_init(v, vl);
            rd_hash(&vr);
            if (!r.bad && tu_memo_holds(cd, &vr)) {
                out->text_hash = rd_hash(&vr);
                hit = rd_end(&vr);
            }
        }
        free(e);
        if (hit)
            return true;
    }
    const CgRecord **recs = arena_alloc(&c->arena, (n + 1) * sizeof *recs);
    for (uint32_t k = 0; k < n; k++) {
        CodeUnit *cu = &cd->cus.items[mr[k].ix];
        if (!cu->rec && !load_ghost(cd, cu)) {
            incr_promote(c, module);
            return false;
        }
        recs[k] = cu->rec;
    }
    tc->used.len = 0;
    tc->nresolved = 0;
    tc->bad = false;
    tc->module = module;
    FILE *f = platform_capture_open(&out->text, &out->len);
    if (!f)
        fatal("out of memory");
    bool ok = cg_write_tu(c, recs, n, true, tu_resolve, tu_inline, tc, f);
    if (!platform_capture_finish(f, &out->text, &out->len))
        fatal("cannot capture generated C");
    if (!ok || tc->bad) {
        free(out->text);
        out->text = NULL;
        if (tc->bad)
            incr_restart_full(c);
        return false;
    }
    out->text_hash = hash_of(out->text, out->len);
    Buf v = { 0 };
    Hasher sh;
    hasher_init(&sh, 0x7e32);
    hasher_bytes(&sh, tc->used.p, tc->used.len);
    buf_hash(&v, hasher_done(&sh));
    buf_u32(&v, tc->nresolved);
    buf_bytes(&v, tc->used.p, tc->used.len);
    buf_hash(&v, out->text_hash);
    incr_store_variant(c, "tumemo", key, &v);
    buf_free(&v);
    return true;
}

/* The units the program reaches (DESIGN.md 9.14), by index in cd->cus:
 * from the roots (CgRecord.root), each unit whose code a reached unit's
 * record names (code_edge), the owners of ghost units from their code
 * summaries. Each unit and each edge is visited once. */
static uint8_t *reachable(Code *cd)
{
    Compiler *c = cd->c;
    uint32_t n = cd->cus.len;
    uint8_t *reach = arena_alloc(&c->arena, n + 1);
    memset(reach, 0, n + 1);
    uint32_t *work = arena_alloc(&c->arena, (n + 1) * sizeof *work), top = 0;
    for (uint32_t i = 0; i < n; i++) {
        const CodeUnit *cu = &cd->cus.items[i];
        if (cu->rec ? cu->rec->root : cu->root) {
            reach[i] = 1;
            work[top++] = i;
        }
    }
    while (top) {
        const CodeUnit *cu = &cd->cus.items[work[--top]];
        uint32_t ne = cu->rec ? cu->rec->pieces.len : cu->ncode;
        for (uint32_t e = 0; e < ne; e++) {
            Hash owner;
            if (cu->rec) {
                if (!code_edge(&cu->rec->pieces.items[e]))
                    continue;
                owner = cu->rec->pieces.items[e].owner;
            } else {
                owner = cu->dem[e];
            }
            uint32_t v = incr_hmap_get(&cd->by_id, owner);
            if (v && v != HMAP_AMBIGUOUS && !reach[v - 1]) {
                reach[v - 1] = 1;
                work[top++] = v - 1;
            }
        }
    }
    return reach;
}

int incr_code(Compiler *c, KirProgram *kp, CheckResult *r, IncrTu **tus, uint32_t *ntus, bool *c_exports)
{
    struct Incr *in = c->incr;
    UnitState *s = in ? in->us : NULL;
    if (!s || !in->o.build)
        return 0;
    Code cd = { .c = c, .kp = kp, .r = r, .s = s };
    /* The bodies the types of units checked in this run own, lowered as
     * part of their units. */
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (!u->fresh)
            continue;
        for (uint32_t k = 0; k < u->members.len; k++) {
            DeclId d = u->members.items[k];
            DeclKind dk = decl_get(c, d)->kind;
            if (dk == DK_STRUCT || dk == DK_ENUM || dk == DK_DISTINCT) {
                c->cur_unit = i + 1;
                lower_decl_extras(c, kp, r, d);
                c->cur_unit = 0;
            }
        }
    }
    if (c->error_count || c->unimplemented)
        return -1;
    /* The KIR kept of units this run did not check, whose code it
     * makes (incr_kir.c). One that cannot be read again: the run starts
     * again without any. */
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (u->fresh || u->ghost || u->code_entry || !u->kir_entry)
            continue;
        if (!incr_kir_decode(c, kp, u->kir_entry + u->kir_pos, u->kir_len) || c->error_count || c->unimplemented) {
            in->kir_off = true;
            incr_restart_full(c);
            return -1;
        }
    }
    index_bodies(&cd);
    cd.owned_head = arena_alloc(&c->arena, (s->nunits + 1) * sizeof *cd.owned_head);
    cd.owned_next = arena_alloc(&c->arena, (kp->instances.len + 1) * sizeof *cd.owned_next);
    memset(cd.owned_head, 0, (s->nunits + 1) * sizeof *cd.owned_head);
    memset(cd.owned_next, 0, (kp->instances.len + 1) * sizeof *cd.owned_next);
    for (uint32_t i = kp->instances.len; i-- > 1;) {
        const KirInstance *ki = &kp->instances.items[i];
        DeclId owner = ki->kind == KI_DEFAULT ? ki->fn : 0;
        if (owner && owner < s->ndecl && s->unit_of[owner]) {
            uint32_t ui = s->unit_of[owner] - 1;
            cd.owned_next[i] = cd.owned_head[ui];
            cd.owned_head[ui] = i;
        }
    }
    for (uint32_t i = 0; i < kp->globals.len; i++)
        u32map_put(&c->arena, &cd.global_ix, kp->globals.items[i], i + 1);
    cd.sh = cg_shared_new(c);
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (u->ghost || !unit_has_code(c, u))
            continue;
        Hash id = cn_unit_decl(c, u->members.items[0]);
        if (incr_hmap_get(&cd.by_id, id)) {
            tool_fail("internal-error", "internal error: two units of code named %s", u->name);
            goto failed;
        }
        uint32_t ix = cu_add(&cd, (CodeUnit){ .id = id, .kind = CU_DECL, .ui = i, .module = u->module });
        if (!settle(&cd, ix))
            goto failed;
    }
    /* The units of the modules left unchecked, from their code
     * summaries. */
    if (!ghost_units(&cd))
        goto failed;
    /* What the records name, until every name has its record. */
    for (uint32_t i = 0; i < cd.cus.len; i++) {
        const CodeUnit *cu = &cd.cus.items[i];
        uint32_t n = cu->rec ? cu->rec->pieces.len : cu->ndem;
        for (uint32_t p = 0; p < n; p++) {
            cu = &cd.cus.items[i];
            Hash owner;
            const char *name = NULL;
            if (cu->rec) {
                const CgPiece *pc = &cu->rec->pieces.items[p];
                if (!pc->ext || hash_zero(pc->owner))
                    continue;
                owner = pc->owner;
                name = pc->name;
            } else {
                owner = cu->dem[p];
            }
            if (!demand(&cd, owner)) {
                if (in->ghosts || cd.noted) {
                    if (!cd.noted) {
                        incr_restart_full(c);
                        goto failed;
                    }
                    cd.noted = false;
                    cd.demanded = true;
                    continue;
                }
                if (!cd.failed)
                    tool_fail("internal-error", "internal error: no code for %s", name ? name : "a unit");
                goto failed;
            }
        }
    }
    /* Units to make that this attempt did not check: the next one does. */
    if (cd.demanded) {
        in->restart = true;
        goto failed;
    }
    /* Only the units the program reaches are written (DESIGN.md 9.14). */
    uint8_t *reach = reachable(&cd);
    /* The records by module. */
    TuCtx tc = { .cd = &cd };
    ModRec *mr = arena_alloc(&c->arena, (cd.cus.len + 1) * sizeof *mr);
    uint32_t nmr = 0;
    for (uint32_t i = 0; i < cd.cus.len; i++) {
        const CodeUnit *cu = &cd.cus.items[i];
        if (!reach[i])
            continue;
        *c_exports |= cu->rec ? cu->rec->c_exports : cu->c_exports;
        mr[nmr++] = (ModRec){ cu->module, cu->id, i };
    }
    qsort(mr, nmr, sizeof *mr, cmp_modrec);
    Vec(IncrTu) out = { 0 };
    for (uint32_t i = 0; i < nmr;) {
        uint32_t j = i;
        while (j < nmr && !strcmp(mr[j].module, mr[i].module))
            j++;
        IncrTu tu;
        if (!module_tu(&cd, &tc, mr + i, j - i, &tu)) {
            for (uint32_t k = 0; k < out.len; k++)
                free(out.items[k].text);
            goto failed;
        }
        vec_push(&c->arena, &out, tu);
        i = j;
    }
    store_cdecls(&cd);
    buf_free(&tc.used);
    incr_hmap_free(&cd.by_id);
    incr_hmap_free(&cd.type_ix);
    incr_hmap_free(&cd.inst_ix);
    *tus = out.items;
    *ntus = out.len;
    return 1;
failed:
    incr_hmap_free(&cd.by_id);
    incr_hmap_free(&cd.type_ix);
    incr_hmap_free(&cd.inst_ix);
    return -1;
}
