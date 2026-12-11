/* KIR kept by the build cache (incr.h; DESIGN.md 9.10).
 *
 * A run that checks a unit but makes no code for it, a `check` or a build
 * that fails, keeps the unit's KIR: the bodies of its functions, with the
 * closures and compare glue they make. A later build whose unit record
 * holds, but which has no code record for it, makes its code from that
 * KIR without checking it again (test-contract 7.3 rules 3 and 4). A
 * failed build lowers its clean units for this, without reporting what
 * lowering finds: a unit whose lowering reports anything keeps nothing.
 *
 * A record names everything by what it is, never by the numbers of one
 * run: types through the type table of unit records (incr_enc_type),
 * declarations by module and key, instances by declaration and type
 * arguments (a closure by its parent and ordinal, compare glue by type
 * and operator), the tables of dispatch, formatting and destruction by
 * their types, files by path, names by their text. Decoding makes each
 * again in this run's KirProgram as lowering would have. */
#define _POSIX_C_SOURCE 200809L

#include "incr_internal.h"

#include <stdio.h>
#include <stdlib.h>

#include "kir.h"
#include "lower.h"
#include "types.h"

/* Bumped whenever the encoding below or the meaning of KIR changes. */
#define KIR_VERSION 45

Hash incr_kir_key(Hash unit_key)
{
    Hasher h;
    hasher_init(&h, 0x4b12);
    hasher_u32(&h, CACHE_FORMAT);
    hasher_u32(&h, KIR_VERSION);
    hasher_hash(&h, unit_key);
    return hasher_done(&h);
}

/* ---- Encoding ------------------------------------------------------------------------ */

typedef struct KEnc {
    Compiler *c;
    KirProgram *kp;
    const KirBody **byinst;
    uint32_t nbyinst;
    Enc e;
    Buf insts;
    uint32_t ninsts;
    U32Map inst_ix;             /* InstId -> index + 1 */
    Buf files;
    uint32_t nfiles;
    U32Map file_ix;             /* file + 1 -> index + 1 */
    /* The bodies to write, in order: the unit's, then those they make. */
    Vec(InstId) todo;
    U32Map queued;
    Buf bodies;
    bool bad;
} KEnc;

static void k_sym(KEnc *k, Buf *b, Sym s)
{
    if (!s) {
        buf_u8(b, 0);
        return;
    }
    buf_u8(b, 1);
    buf_str(b, sym_text(&k->c->names, s), sym_len(&k->c->names, s));
}

static void k_span(KEnc *k, Buf *b, Span sp)
{
    uint32_t f = 0;
    if (!sp.file && !sp.start && !sp.end && !sp.line) {
        /* no position: names no file */
    } else if (sp.file < k->c->files.len) {
        if (!u32map_get(&k->file_ix, sp.file + 1, &f)) {
            buf_cstr(&k->files, k->c->files.items[sp.file]->path);
            f = ++k->nfiles;
            u32map_put(&k->c->arena, &k->file_ix, sp.file + 1, f);
        }
    } else if (sp.file || sp.start || sp.end) {
        k->bad = true;
    }
    buf_u32(b, f);
    buf_u32(b, sp.start);
    buf_u32(b, sp.end);
    buf_u32(b, sp.line);
    buf_u32(b, sp.col);
}

static void k_type(KEnc *k, Buf *b, TypeId t)
{
    buf_u32(b, incr_enc_type(&k->e, t));
}

static void k_const(KEnc *k, Buf *b, const ConstValue *v, int depth)
{
    if (depth > 64) {
        k->bad = true;
        return;
    }
    buf_u8(b, v->kind);
    buf_u8(b, v->neg);
    buf_u64(b, (uint64_t)v->mag);
    buf_u64(b, (uint64_t)(v->mag >> 64));
    uint64_t bits;
    memcpy(&bits, &v->f, sizeof bits);
    buf_u64(b, bits);
    k_sym(k, b, v->str);
    buf_u32(b, v->nelems);
    for (uint32_t i = 0; i < v->nelems; i++)
        k_const(k, b, &v->elems[i], depth + 1);
}

static void queue_body(KEnc *k, InstId i)
{
    uint32_t v;
    if (u32map_get(&k->queued, i, &v))
        return;
    u32map_put(&k->c->arena, &k->queued, i, 1);
    vec_push(&k->c->arena, &k->todo, i);
}

/* The index of instance i in the record's table, written on first use. */
static uint32_t k_inst(KEnc *k, InstId i)
{
    Compiler *c = k->c;
    uint32_t v;
    if (u32map_get(&k->inst_ix, i, &v))
        return v - 1;
    if (!i || i >= k->kp->instances.len) {
        k->bad = true;
        return 0;
    }
    const KirInstance in = k->kp->instances.items[i];
    Buf b = { 0 };
    switch ((KirInstKind)in.kind) {
    case KI_FN:
        buf_u8(&b, KI_FN);
        incr_enc_decl(&k->e, &b, in.fn);
        buf_u32(&b, in.ntargs);
        for (uint32_t t = 0; t < in.ntargs; t++)
            k_type(k, &b, in.targs[t]);
        buf_u8(&b, in.aux ? 1 : 0);
        if (in.aux)
            queue_body(k, i);
        break;
    case KI_CLOSURE: {
        /* Its parent first, which decoding makes first. */
        uint32_t parent = k_inst(k, in.aux);
        buf_u8(&b, KI_CLOSURE);
        buf_u32(&b, parent);
        buf_u32(&b, in.ordinal);
        incr_enc_decl(&k->e, &b, in.fn);
        /* Its `fn` type, which gives its parameters' convention (cgen.c,
         * fnv_mode). */
        buf_u8(&b, in.fty ? 1 : 0);
        if (in.fty)
            k_type(k, &b, in.fty);
        queue_body(k, i);
        break;
    }
    case KI_COMPARE: {
        const KirCompareGlue *gl = &k->kp->compares.items[in.aux];
        buf_u8(&b, KI_COMPARE);
        k_type(k, &b, gl->type);
        buf_u8(&b, gl->op);
        buf_u8(&b, gl->flags);
        queue_body(k, i);
        break;
    }
    case KI_DEFAULT: {
        /* The field's place in its declaration (cgen.c, inst_hash). */
        const Decl *dp = decl_get(c, in.fn);
        uint64_t at = UINT64_MAX;
        if (dp->kind != DK_ENUM && in.aux >= dp->first && in.aux < dp->first + dp->count)
            at = in.aux - dp->first;
        for (uint32_t vi = 0; at == UINT64_MAX && dp->kind == DK_ENUM && vi < dp->count; vi++) {
            const Variant *var = decl_variant(c, in.fn, vi);
            if (in.aux >= var->first_field && in.aux < var->first_field + var->field_count)
                at = (uint64_t)vi << 32 | (in.aux - var->first_field);
        }
        if (at == UINT64_MAX)
            k->bad = true;
        buf_u8(&b, KI_DEFAULT);
        incr_enc_decl(&k->e, &b, in.fn);
        buf_u64(&b, at);
        break;
    }
    default:
        k->bad = true;
        break;
    }
    buf_bytes(&k->insts, b.p, b.len);
    buf_free(&b);
    uint32_t ix = k->ninsts++;
    u32map_put(&c->arena, &k->inst_ix, i, ix + 1);
    return ix;
}

static void k_place(KEnc *k, Buf *b, const KirPlace *p)
{
    buf_u8(b, p->base_kind);
    if (p->base_kind == KB_GLOBAL)
        incr_enc_decl(&k->e, b, p->base);
    else
        buf_u32(b, p->base);
    buf_u32(b, p->first_proj);
    buf_u32(b, p->nproj);
    k_type(k, b, p->type);
}

static void k_operand(KEnc *k, Buf *b, const KirOperand *o)
{
    buf_u8(b, o->kind);
    k_type(k, b, o->type);
    switch (o->kind) {
    case KO_COPY: case KO_MOVE:
        k_place(k, b, &o->place);
        break;
    case KO_CONST:
        buf_u32(b, o->konst);
        break;
    case KO_FN:
        buf_u32(b, k_inst(k, o->inst));
        incr_enc_decl(&k->e, b, o->decl);
        break;
    default:
        k->bad = true;
    }
}

/* Table references: by the types that make them again. */
static void k_drop(KEnc *k, Buf *b, uint32_t id)
{
    if (!id || id >= k->kp->drops.len) {
        buf_u8(b, 0);
        if (id)
            k->bad = true;
        return;
    }
    buf_u8(b, 1);
    k_type(k, b, k->kp->drops.items[id].type);
}

static void k_formatter(KEnc *k, Buf *b, uint32_t id)
{
    if (!id || id >= k->kp->formatters.len) {
        buf_u8(b, 0);
        if (id)
            k->bad = true;
        return;
    }
    buf_u8(b, 1);
    k_type(k, b, k->kp->formatters.items[id].type);
}

static void k_vtable(KEnc *k, Buf *b, uint32_t id)
{
    if (!id || id >= k->kp->vtables.len) {
        k->bad = true;
        buf_u32(b, 0);
        buf_u32(b, 0);
        return;
    }
    k_type(k, b, k->kp->vtables.items[id].type);
    k_type(k, b, k->kp->vtables.items[id].iface);
}

/* The path of KirVtNode n, written as its include indexes in order (n,
 * then the indexes), then `extra` values: the slot of a dispatch. */
static void k_vtnode(KEnc *k, Buf *b, uint32_t n, const uint32_t *extra, uint32_t nextra)
{
    const KirProgram *kp = k->kp;
    Vec(uint32_t) out = { 0 };
    struct F { uint32_t n; uint8_t st; };
    Vec(struct F) stack = { 0 };
    if (n >= kp->vtnodes.len && n) {
        k->bad = true;
        buf_u32(b, 0);
        return;
    }
    if (n)
        vec_push(&k->c->arena, &stack, ((struct F){ n, 0 }));
    while (stack.len) {
        struct F *f = &stack.items[stack.len - 1];
        const KirVtNode *v = &kp->vtnodes.items[f->n];
        if (f->st == 0) {
            f->st = 1;
            if (v->first && v->first < f->n)
                vec_push(&k->c->arena, &stack, ((struct F){ v->first, 0 }));
            continue;
        }
        if (f->st == 1) {
            f->st = 2;
            vec_push(&k->c->arena, &out, v->idx);
            if (v->rest && v->rest < f->n)
                vec_push(&k->c->arena, &stack, ((struct F){ v->rest, 0 }));
            continue;
        }
        stack.len--;
    }
    buf_u32(b, out.len + nextra);
    for (uint32_t i = 0; i < out.len; i++)
        buf_u32(b, out.items[i]);
    for (uint32_t i = 0; i < nextra; i++)
        buf_u32(b, extra[i]);
}

static void k_rvalue(KEnc *k, Buf *b, const KirRvalue *rv)
{
    buf_u8(b, rv->kind);
    buf_u32(b, rv->flags);
    k_type(k, b, rv->type);
    buf_u32(b, rv->first_op);
    buf_u32(b, rv->nops);
    bool place = kir_rvalue_has_place(rv);
    buf_u8(b, place);
    if (place)
        k_place(k, b, &rv->place);
    if (rv->kind == KR_CALL && (rv->flags & KRF_BOUND))
        k->bad = true;          /* only in specializations, which are instances */
    switch (rv->kind) {
    case KR_TO_ERROR:
        k_formatter(k, b, rv->aux);
        k_drop(k, b, rv->op);
        break;
    case KR_ERR_FAIL:
        k_drop(k, b, rv->op);
        break;
    case KR_DYN:
        buf_u32(b, rv->op);
        k_vtable(k, b, rv->aux);
        break;
    case KR_DYN_UPCAST: case KR_DYN_SLICE:
        buf_u32(b, rv->op);
        k_vtnode(k, b, rv->aux, NULL, 0);
        break;
    case KR_DYN_CALL:
        buf_u32(b, rv->op);
        if (!rv->aux || rv->aux + 1 >= k->kp->paths.len) {
            k->bad = true;
            buf_u32(b, 0);
        } else {
            k_vtnode(k, b, k->kp->paths.items[rv->aux], &k->kp->paths.items[rv->aux + 1], 1);
        }
        break;
    case KR_MANAGED:
        buf_u32(b, rv->op);
        if (rv->op == KM_NEW)
            k_drop(k, b, rv->aux);
        else if (rv->op == KM_REF_DYN)
            k_vtable(k, b, rv->aux);
        else
            buf_u32(b, rv->aux);
        break;
    default:
        buf_u32(b, rv->op);
        buf_u32(b, rv->aux);
        break;
    }
}

static void k_stmt(KEnc *k, Buf *b, const KirStmt *st)
{
    buf_u8(b, st->kind);
    buf_u32(b, st->first_op);
    buf_u32(b, st->nops);
    buf_u32(b, st->local);
    k_span(k, b, st->span);
    switch (st->kind) {
    case KS_ASSIGN:
        k_place(k, b, &st->place);
        k_rvalue(k, b, &st->rv);
        break;
    case KS_TRACE:
        k_place(k, b, &st->place);
        break;
    case KS_KPRINT: case KS_PANIC:
        k_sym(k, b, st->format);
        if (st->kind == KS_PANIC)
            buf_u32(b, st->aux);        /* 1: reported at the caller */
        break;
    case KS_RUNTIME:
        /* aux: a drop glue (lower.c, runtime_call_aux). */
        k_sym(k, b, st->format);
        k_drop(k, b, st->aux);
        break;
    case KS_FORMAT:
        k_place(k, b, &st->place);
        k_formatter(k, b, st->aux);
        break;
    case KS_DROP:
        k_place(k, b, &st->place);
        k_drop(k, b, st->aux);
        buf_u32(b, st->rv.op);
        break;
    case KS_ONCE:
        incr_enc_decl(&k->e, b, st->aux);
        break;
    case KS_CHECK_BOUNDS: case KS_CHECK_SOME: case KS_STORAGE_DEAD:
        break;
    default:
        k->bad = true;
    }
}

static void k_body(KEnc *k, const KirBody *bd)
{
    Buf *b = &k->bodies;
    buf_u32(b, k_inst(k, bd->inst));
    incr_enc_decl(&k->e, b, bd->fn);
    buf_u32(b, bd->nparams);
    buf_u8(b, (uint8_t)(bd->closure | (bd->explicit_geometry << 1) | (bd->block_always_continues << 2)));
    k_span(k, b, bd->closing_brace);
    buf_u32(b, bd->locals.len);
    for (uint32_t i = 0; i < bd->locals.len; i++) {
        const KirLocal *l = &bd->locals.items[i];
        k_type(k, b, l->type);
        k_sym(k, b, l->name);
        k_span(k, b, l->span);
        buf_u32(b, (uint32_t)(l->is_param | l->user << 1 | l->by_pointer << 2 | l->by_ref << 3 | l->owner << 4
                              | l->mut_closure << 5 | l->is_flag << 6 | l->const_copy << 7
                              | l->move_param << 8 | l->is_workgroup << 9));
        buf_u32(b, l->flag);
    }
    buf_u32(b, bd->projs.len);
    for (uint32_t i = 0; i < bd->projs.len; i++) {
        buf_u8(b, bd->projs.items[i].kind);
        buf_u32(b, bd->projs.items[i].a);
        buf_u32(b, bd->projs.items[i].b);
    }
    buf_u32(b, bd->operands.len);
    for (uint32_t i = 0; i < bd->operands.len; i++)
        k_operand(k, b, &bd->operands.items[i]);
    buf_u32(b, bd->consts.len);
    for (uint32_t i = 0; i < bd->consts.len; i++)
        k_const(k, b, &bd->consts.items[i], 0);
    buf_u32(b, bd->blocks.len);
    for (uint32_t i = 0; i < bd->blocks.len; i++) {
        const KirBlock *bl = &bd->blocks.items[i];
        buf_u32(b, bl->unroll_hint);
        buf_u32(b, bl->stmts.len);
        for (uint32_t s = 0; s < bl->stmts.len; s++)
            k_stmt(k, b, &bl->stmts.items[s]);
        const KirTerm *t = &bl->term;
        buf_u8(b, t->kind);
        buf_u8(b, t->implicit);
        buf_u32(b, t->target);
        buf_u32(b, t->other);
        buf_u32(b, t->first_op);
        buf_u32(b, t->nops);
        k_span(k, b, t->span);
        buf_u32(b, t->cases.len);
        for (uint32_t ci = 0; ci < t->cases.len; ci++) {
            k_const(k, b, &t->cases.items[ci].value, 0);
            buf_u32(b, t->cases.items[ci].target);
        }
    }
}

/* Whether unit u's code can come from KIR kept: its members are all
 * functions with code of their own (a type's code needs no KIR, but
 * the bodies it owns are lowered with it; a variable's value is
 * lowered with the program). */
static bool kir_unit(Compiler *c, const Unit *u)
{
    if (!u->members.len)
        return false;
    for (uint32_t i = 0; i < u->members.len; i++) {
        const Decl *dp = decl_get(c, u->members.items[i]);
        if (dp->kind != DK_FN || dp->ntparams || (dp->attrs & DA_EXTERN) || dp->generic)
            return false;
    }
    return true;
}

bool incr_kir_unit(Compiler *c, const Unit *u)
{
    return kir_unit(c, u);
}

/* The KIR of unit u: false when it cannot be named in another run. */
static bool encode(Compiler *c, KirProgram *kp, const KirBody **byinst, uint32_t nbyinst, const Unit *u, Buf *out)
{
    UnitState *s = c->incr->us;
    KEnc k = { .c = c, .kp = kp, .byinst = byinst, .nbyinst = nbyinst, .e = { .c = c, .s = s } };
    for (uint32_t i = 0; i < u->members.len; i++) {
        uint32_t inst;
        if (!u32map_get(&kp->plain_inst, u->members.items[i], &inst)) {
            k.bad = true;
            break;
        }
        queue_body(&k, inst);
    }
    for (uint32_t i = 0; i < k.todo.len && !k.bad; i++) {
        InstId inst = k.todo.items[i];
        const KirBody *bd = inst < nbyinst ? byinst[inst] : NULL;
        if (!bd) {
            k.bad = true;
            break;
        }
        k_body(&k, bd);
    }
    bool ok = !k.bad && !k.e.bad;
    if (ok) {
        buf_u32(out, k.e.n);
        buf_bytes(out, k.e.b.p, k.e.b.len);
        buf_u32(out, k.nfiles);
        buf_bytes(out, k.files.p, k.files.len);
        buf_u32(out, k.ninsts);
        buf_bytes(out, k.insts.p, k.insts.len);
        buf_u32(out, k.todo.len);
        buf_bytes(out, k.bodies.p, k.bodies.len);
    }
    buf_free(&k.e.b);
    buf_free(&k.insts);
    buf_free(&k.files);
    buf_free(&k.bodies);
    return ok;
}

/* Stores the KIR of each unit checked in this run that qualifies: want
 * says which, by unit index. */
static void store_units(Compiler *c, KirProgram *kp, const bool *want)
{
    UnitState *s = c->incr->us;
    uint32_t nb = kp->instances.len + 1;
    const KirBody **byinst = incr_xcalloc(nb, sizeof *byinst);
    for (uint32_t i = 0; i < kp->bodies.len; i++)
        if (kp->bodies.items[i]->inst < nb)
            byinst[kp->bodies.items[i]->inst] = kp->bodies.items[i];
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (!want[i])
            continue;
        Buf deps = { 0 };
        uint32_t ndeps = 0;
        Buf payload = { 0 };
        if (incr_unit_deps(c, i, &deps, &ndeps) && encode(c, kp, byinst, nb, u, &payload)) {
            Buf v = { 0 };
            buf_hash(&v, hash_of(deps.p, deps.len));
            buf_u32(&v, ndeps);
            buf_bytes(&v, deps.p, deps.len);
            buf_bytes(&v, payload.p, payload.len);
            incr_store_variant(c, "kir", incr_kir_key(u->key), &v);
            buf_free(&v);
        }
        buf_free(&deps);
        buf_free(&payload);
    }
    free(byinst);
}

/* Per unit, whether a diagnostic of the given minimum severity names it;
 * *global when one names no unit. */
static bool *unit_diags(Compiler *c, bool errors_only, bool *global)
{
    UnitState *s = c->incr->us;
    bool *has = incr_xcalloc(s->nunits + 1, 1);
    *global = false;
    for (uint32_t i = 0; i < c->diags.len; i++) {
        const Diagnostic *g = &c->diags.items[i];
        if (errors_only && g->severity != SEV_ERROR)
            continue;
        if (g->unit && g->unit <= s->nunits)
            has[g->unit - 1] = true;
        else
            *global = true;
    }
    return has;
}

void incr_kir_store(Compiler *c, KirProgram *kp)
{
    struct Incr *in = c->incr;
    UnitState *s = in ? in->us : NULL;
    if (!s || !in->has_cache || in->kir_off || c->unimplemented || !kp)
        return;
    bool global;
    bool *has = unit_diags(c, false, &global);
    bool *want = incr_xcalloc(s->nunits + 1, 1);
    for (uint32_t i = 0; i < s->nunits; i++) {
        const Unit *u = &s->units[i];
        want[i] = u->fresh && !u->ghost && !u->uncacheable && !has[i] && kir_unit(c, u);
    }
    store_units(c, kp, want);
    free(want);
    free(has);
}

void incr_kir_quiet(Compiler *c, CheckResult *r)
{
    struct Incr *in = c->incr;
    UnitState *s = in ? in->us : NULL;
    if (!s || !in->has_cache || in->kir_off || c->unimplemented || !r)
        return;
    bool global;
    bool *bad = unit_diags(c, true, &global);
    if (global) {
        free(bad);
        return;
    }
    KirProgram *kp = arena_alloc(&c->arena, sizeof *kp);
    bool *want = incr_xcalloc(s->nunits + 1, 1);
    for (uint32_t i = 0; i < s->nunits; i++) {
        Unit *u = &s->units[i];
        if (!u->fresh || u->ghost || u->uncacheable || bad[i] || !kir_unit(c, u))
            continue;
        /* Nothing it uses may have errors: a type with errors checks
         * silently, but has no code. */
        bool ok = true;
        for (uint32_t k = 0; k < u->touched.len && ok; k++) {
            DeclId d = u->touched.items[k];
            if (d < s->ndecl && s->unit_of[d] && bad[s->unit_of[d] - 1])
                ok = false;
        }
        for (uint32_t k = 0; k < u->members.len && ok; k++)
            ok = r->bodies[u->members.items[k]] != NULL;
        if (!ok)
            continue;
        uint32_t ndiags = c->diags.len, errs = c->error_count, unimpl = c->unimplemented;
        bool quiet = c->quiet_unimplemented;
        c->quiet_unimplemented = true;
        c->cur_unit = i + 1;
        for (uint32_t k = 0; k < u->members.len && c->unimplemented == unimpl; k++)
            lower_one(c, kp, r, u->members.items[k]);
        c->cur_unit = 0;
        c->quiet_unimplemented = quiet;
        ok = c->diags.len == ndiags && c->error_count == errs && c->unimplemented == unimpl;
        c->diags.len = ndiags;
        c->error_count = errs;
        c->unimplemented = unimpl;
        if (!ok)
            continue;
        /* Lowering found nothing in it: its record says it was lowered. */
        u->quiet = true;
        want[i] = true;
    }
    store_units(c, kp, want);
    free(want);
    free(bad);
}

/* ---- Decoding ------------------------------------------------------------------------ */

typedef struct KDec {
    Compiler *c;
    KirProgram *kp;
    Dec d;
    uint32_t *files;            /* index -> file */
    uint32_t nfiles;
    InstId *insts;
    bool *made;                 /* per index: compare glue new in this run */
    uint32_t ninsts;
    bool bad;
} KDec;

static Sym d_sym(KDec *k, Rd *r)
{
    if (!rd_u8(r))
        return 0;
    uint32_t l;
    const char *t = rd_str(r, &l);
    return r->bad ? 0 : intern(&k->c->names, t, l);
}

static Span d_span(KDec *k, Rd *r)
{
    Span sp;
    uint32_t f = rd_u32(r);
    sp.start = rd_u32(r);
    sp.end = rd_u32(r);
    sp.line = rd_u32(r);
    sp.col = rd_u32(r);
    if (f > k->nfiles) {
        k->bad = true;
        f = 0;
    }
    sp.file = f ? k->files[f - 1] : 0;
    return sp;
}

static TypeId d_type(KDec *k, Rd *r)
{
    return incr_dec_ref(&k->d, rd_u32(r));
}

static bool d_const(KDec *k, Rd *r, ConstValue *v, int depth)
{
    if (depth > 64 || r->bad)
        return false;
    memset(v, 0, sizeof *v);
    v->kind = rd_u8(r);
    v->neg = rd_u8(r) != 0;
    uint64_t lo = rd_u64(r), hi = rd_u64(r);
    v->mag = (unsigned __int128)hi << 64 | lo;
    uint64_t bits = rd_u64(r);
    memcpy(&v->f, &bits, sizeof bits);
    v->str = d_sym(k, r);
    uint32_t n = rd_u32(r);
    if (r->bad || n > r->len - r->pos)
        return false;
    v->nelems = n;
    if (n) {
        ConstValue *e = arena_alloc(&k->c->arena, n * sizeof *e);
        for (uint32_t i = 0; i < n; i++)
            if (!d_const(k, r, &e[i], depth + 1))
                return false;
        v->elems = e;
    }
    return !r->bad;
}

static InstId d_inst(KDec *k, Rd *r)
{
    uint32_t i = rd_u32(r);
    if (i >= k->ninsts) {
        k->bad = true;
        return 0;
    }
    return k->insts[i];
}

static DeclId d_decl(KDec *k, Rd *r)
{
    return incr_dec_decl(&k->d, r);
}

static bool d_insts(KDec *k, Rd *r)
{
    Compiler *c = k->c;
    KirProgram *kp = k->kp;
    uint32_t n = rd_u32(r);
    if (r->bad || n > r->len - r->pos)
        return false;
    k->insts = arena_alloc(&c->arena, (n + 1) * sizeof *k->insts);
    k->made = arena_alloc(&c->arena, n + 1);
    if (!kp->instances.len)
        vec_push(&c->arena, &kp->instances, ((KirInstance){ 0 }));
    for (uint32_t i = 0; i < n && !r->bad && !k->bad && !k->d.bad; i++) {
        uint8_t kind = rd_u8(r);
        InstId id = 0;
        switch (kind) {
        case KI_FN: {
            DeclId fn = d_decl(k, r);
            uint32_t nt = rd_u32(r);
            if (r->bad || !fn || nt > 4096)
                return false;
            TypeId *targs = arena_alloc(&c->arena, (nt + 1) * sizeof *targs);
            for (uint32_t t = 0; t < nt; t++)
                targs[t] = d_type(k, r);
            uint8_t kwrap = rd_u8(r);
            if (k->d.bad || r->bad)
                return false;
            id = kwrap ? kir_kernel_wrap_instance(c, kp, fn, nt ? targs : NULL, nt)
                       : kir_instance(c, kp, fn, nt ? targs : NULL, nt);
            break;
        }
        case KI_CLOSURE: {
            uint32_t p = rd_u32(r), ordinal = rd_u32(r);
            DeclId fn = d_decl(k, r);
            TypeId fty = rd_u8(r) ? d_type(k, r) : 0;
            if (r->bad || k->d.bad || p >= i)
                return false;
            InstId parent = k->insts[p];
            id = kir_closure_ref(c, kp, fn, 0, parent, ordinal, fty);
            if (ordinal >= LIT_UNNUMBERED) {
                uint32_t made = 0;
                u32map_get(&kp->closures_made, parent, &made);
                if (ordinal - LIT_UNNUMBERED + 1 > made)
                    u32map_put(&c->arena, &kp->closures_made, parent, ordinal - LIT_UNNUMBERED + 1);
            }
            break;
        }
        case KI_COMPARE: {
            TypeId t = d_type(k, r);
            uint8_t op = rd_u8(r), flags = rd_u8(r);
            if (r->bad || k->d.bad)
                return false;
            bool made;
            id = lower_compare_inst(c, kp, t, op, flags, &made);
            k->made[i] = made;
            break;
        }
        case KI_DEFAULT: {
            DeclId fn = d_decl(k, r);
            uint64_t at = rd_u64(r);
            if (r->bad || !fn)
                return false;
            const Decl *dp = decl_get(c, fn);
            uint32_t fi;
            if (dp->kind == DK_ENUM) {
                uint32_t v = (uint32_t)(at >> 32), f = (uint32_t)at;
                if (v >= dp->count || f >= decl_variant(c, fn, v)->field_count)
                    return false;
                fi = decl_variant(c, fn, v)->first_field + f;
            } else {
                if (at >= dp->count)
                    return false;
                fi = dp->first + (uint32_t)at;
            }
            uint32_t found;
            if (u32map_get(&kp->default_by_field, fi + 1, &found)) {
                id = found;
            } else {
                id = kir_closure_instance(c, kp, KI_DEFAULT, fn, 0, fi);
                u32map_put(&c->arena, &kp->default_by_field, fi + 1, id);
            }
            break;
        }
        default:
            return false;
        }
        k->insts[i] = id;
        k->ninsts = i + 1;
    }
    return !r->bad && !k->bad && !k->d.bad && k->ninsts == n;
}

static KirPlace d_place(KDec *k, Rd *r)
{
    KirPlace p = { 0 };
    p.base_kind = rd_u8(r);
    if (p.base_kind == KB_GLOBAL)
        p.base = d_decl(k, r);
    else if (p.base_kind == KB_LOCAL)
        p.base = rd_u32(r);
    else
        k->bad = true;
    p.first_proj = rd_u32(r);
    p.nproj = rd_u32(r);
    p.type = d_type(k, r);
    return p;
}

static KirOperand d_operand(KDec *k, Rd *r)
{
    KirOperand o = { 0 };
    o.kind = rd_u8(r);
    o.type = d_type(k, r);
    switch (o.kind) {
    case KO_COPY: case KO_MOVE:
        o.place = d_place(k, r);
        break;
    case KO_CONST:
        o.konst = rd_u32(r);
        break;
    case KO_FN:
        o.inst = d_inst(k, r);
        o.decl = d_decl(k, r);
        break;
    default:
        k->bad = true;
    }
    return o;
}

static uint32_t d_drop(KDec *k, Rd *r)
{
    if (!rd_u8(r))
        return 0;
    TypeId t = d_type(k, r);
    if (k->d.bad || r->bad)
        return 0;
    uint32_t id = lower_drop_glue(k->c, k->kp, t);
    if (!id)
        k->bad = true;
    return id;
}

static uint32_t d_formatter(KDec *k, Rd *r)
{
    if (!rd_u8(r))
        return 0;
    TypeId t = d_type(k, r);
    if (k->d.bad || r->bad)
        return 0;
    uint32_t errs = k->c->error_count, unimpl = k->c->unimplemented;
    uint32_t id = lower_formatter(k->c, k->kp, t);
    if (!id || k->c->error_count != errs || k->c->unimplemented != unimpl)
        k->bad = true;
    return id;
}

static uint32_t d_vtable(KDec *k, Rd *r)
{
    TypeId t = d_type(k, r), iface = d_type(k, r);
    if (k->d.bad || r->bad)
        return 0;
    uint32_t errs = k->c->error_count, unimpl = k->c->unimplemented;
    uint32_t id = lower_vtable(k->c, k->kp, t, iface);
    if (!id || k->c->error_count != errs || k->c->unimplemented != unimpl)
        k->bad = true;
    return id;
}

/* A KirVtNode written by k_vtnode, made again as a chain of `first`
 * links; with `call`, its last value is a dispatch's slot, and the result
 * is the [node, slot] pair in KirProgram.paths. */
static uint32_t d_vtnode(KDec *k, Rd *r, bool call)
{
    uint32_t n = rd_u32(r);
    if (r->bad || (call && !n) || n > r->len - r->pos) {
        k->bad = true;
        return 0;
    }
    uint32_t node = 0;
    for (uint32_t i = 0; i + call < n; i++)
        node = lower_vtnode(k->c, k->kp, node, rd_u32(r), 0);
    if (!call)
        return node;
    uint32_t pr[2] = { node, rd_u32(r) };
    return lower_add_path(k->c, k->kp, pr, 2);
}

static KirRvalue d_rvalue(KDec *k, Rd *r)
{
    KirRvalue rv = { 0 };
    rv.kind = rd_u8(r);
    rv.flags = (uint16_t)rd_u32(r);
    rv.type = d_type(k, r);
    rv.first_op = rd_u32(r);
    rv.nops = rd_u32(r);
    if (rd_u8(r))
        rv.place = d_place(k, r);
    switch (rv.kind) {
    case KR_TO_ERROR: {
        rv.aux = d_formatter(k, r);
        uint32_t glue = d_drop(k, r);
        if (glue > UINT16_MAX)
            k->bad = true;
        rv.op = (uint16_t)glue;
        break;
    }
    case KR_ERR_FAIL: {
        uint32_t glue = d_drop(k, r);
        if (glue > UINT16_MAX)
            k->bad = true;
        rv.op = (uint16_t)glue;
        break;
    }
    case KR_DYN:
        rv.op = (uint16_t)rd_u32(r);
        rv.aux = d_vtable(k, r);
        break;
    case KR_DYN_UPCAST: case KR_DYN_SLICE: case KR_DYN_CALL:
        rv.op = (uint16_t)rd_u32(r);
        rv.aux = d_vtnode(k, r, rv.kind == KR_DYN_CALL);
        break;
    case KR_MANAGED:
        rv.op = (uint16_t)rd_u32(r);
        if (rv.op == KM_NEW)
            rv.aux = d_drop(k, r);
        else if (rv.op == KM_REF_DYN)
            rv.aux = d_vtable(k, r);
        else
            rv.aux = rd_u32(r);
        break;
    default:
        rv.op = (uint16_t)rd_u32(r);
        rv.aux = rd_u32(r);
        break;
    }
    return rv;
}

static KirStmt d_stmt(KDec *k, Rd *r)
{
    KirStmt st = { 0 };
    st.kind = rd_u8(r);
    st.first_op = rd_u32(r);
    st.nops = rd_u32(r);
    st.local = rd_u32(r);
    st.span = d_span(k, r);
    switch (st.kind) {
    case KS_ASSIGN:
        st.place = d_place(k, r);
        st.rv = d_rvalue(k, r);
        /* A spawn's glue, found by type (cgen.c, emit_spawn). */
        if (st.rv.kind == KR_CALL && (st.rv.flags & KRF_SPAWN) && !(st.rv.op & SPF_LEND) && !k->bad)
            lower_spawn_glue(k->c, k->kp, st.rv.type, st.rv.op);
        break;
    case KS_TRACE:
        st.place = d_place(k, r);
        break;
    case KS_KPRINT: case KS_PANIC:
        st.format = d_sym(k, r);
        if (st.kind == KS_PANIC)
            st.aux = rd_u32(r);
        break;
    case KS_RUNTIME:
        st.format = d_sym(k, r);
        st.aux = d_drop(k, r);
        break;
    case KS_FORMAT:
        st.place = d_place(k, r);
        st.aux = d_formatter(k, r);
        break;
    case KS_DROP:
        st.place = d_place(k, r);
        st.aux = d_drop(k, r);
        st.rv.op = (uint16_t)rd_u32(r);
        break;
    case KS_ONCE:
        st.aux = d_decl(k, r);
        break;
    case KS_CHECK_BOUNDS: case KS_CHECK_SOME: case KS_STORAGE_DEAD:
        break;
    default:
        k->bad = true;
    }
    return st;
}

#define K_OK(k, r) (!(r)->bad && !(k)->bad && !(k)->d.bad)

static bool d_count(Rd *r, uint32_t *n)
{
    *n = rd_u32(r);
    return !r->bad && *n <= r->len - r->pos;
}

/* Whether every index in body b stays within it. */
static bool valid_place(const KirBody *b, const KirPlace *p)
{
    if (p->base_kind == KB_LOCAL && p->base >= b->locals.len)
        return false;
    return (uint64_t)p->first_proj + p->nproj <= b->projs.len;
}

static bool valid_ops(const KirBody *b, uint32_t first, uint32_t n)
{
    if ((uint64_t)first + n > b->operands.len)
        return false;
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if ((o->kind == KO_COPY || o->kind == KO_MOVE) && !valid_place(b, &o->place))
            return false;
        if (o->kind == KO_CONST && o->konst >= b->consts.len)
            return false;
    }
    return true;
}

static bool valid_body(const KirBody *b)
{
    if (!b->locals.len || !b->blocks.len || b->nparams >= b->locals.len)
        return false;
    for (uint32_t i = 0; i < b->locals.len; i++)
        if (b->locals.items[i].flag >= b->locals.len)
            return false;
    for (uint32_t i = 0; i < b->projs.len; i++)
        if (b->projs.items[i].kind == KP_INDEX && b->projs.items[i].a >= b->locals.len)
            return false;
    for (uint32_t i = 0; i < b->blocks.len; i++) {
        const KirBlock *bl = &b->blocks.items[i];
        for (uint32_t s = 0; s < bl->stmts.len; s++) {
            const KirStmt *st = &bl->stmts.items[s];
            if (!valid_ops(b, st->first_op, st->nops) || !valid_place(b, &st->place) || st->local >= b->locals.len)
                return false;
            if (st->kind == KS_ASSIGN
                && (!valid_ops(b, st->rv.first_op, st->rv.nops) || !valid_place(b, &st->rv.place)))
                return false;
        }
        const KirTerm *t = &bl->term;
        if (!valid_ops(b, t->first_op, t->nops))
            return false;
        if ((t->kind == KT_GOTO || t->kind == KT_BRANCH || t->kind == KT_SWITCH) && t->target >= b->blocks.len)
            return false;
        if ((t->kind == KT_BRANCH || t->kind == KT_SWITCH) && t->other >= b->blocks.len)
            return false;
        for (uint32_t ci = 0; ci < t->cases.len; ci++)
            if (t->cases.items[ci].target >= b->blocks.len)
                return false;
    }
    return true;
}

/* Decodes one body; *keep false for compare glue this run has already. */
static KirBody *d_body(KDec *k, Rd *r, bool *keep)
{
    Compiler *c = k->c;
    uint32_t ix = rd_u32(r);
    if (r->bad || ix >= k->ninsts)
        return NULL;
    KirBody *b = arena_alloc(&c->arena, sizeof *b);
    b->inst = k->insts[ix];
    const KirInstance *in = &k->kp->instances.items[b->inst];
    *keep = in->kind != KI_COMPARE || k->made[ix];
    b->fn = d_decl(k, r);
    b->nparams = rd_u32(r);
    uint8_t bflags = rd_u8(r);
    b->closure = (bflags & 1) != 0;
    b->block_always_continues = (bflags & 4) != 0;
    b->explicit_geometry = ((bflags >> 1) & 1) != 0;
    b->closing_brace = d_span(k, r);
    uint32_t n;
    if (!d_count(r, &n))
        return NULL;
    vec_reserve(&c->arena, &b->locals, n);
    for (uint32_t i = 0; i < n && K_OK(k, r); i++) {
        KirLocal l = { 0 };
        l.type = d_type(k, r);
        l.name = d_sym(k, r);
        l.span = d_span(k, r);
        uint32_t f = rd_u32(r);
        l.is_param = f & 1;
        l.user = (f >> 1) & 1;
        l.by_pointer = (f >> 2) & 1;
        l.by_ref = (f >> 3) & 1;
        l.owner = (f >> 4) & 1;
        l.mut_closure = (f >> 5) & 1;
        l.is_flag = (f >> 6) & 1;
        l.const_copy = (f >> 7) & 1;
        l.move_param = (f >> 8) & 1;
        l.is_workgroup = (f >> 9) & 1;
        l.flag = rd_u32(r);
        vec_push(&c->arena, &b->locals, l);
    }
    if (!K_OK(k, r) || !d_count(r, &n))
        return NULL;
    vec_reserve(&c->arena, &b->projs, n);
    for (uint32_t i = 0; i < n && K_OK(k, r); i++) {
        KirProj p;
        p.kind = rd_u8(r);
        p.a = rd_u32(r);
        p.b = rd_u32(r);
        vec_push(&c->arena, &b->projs, p);
    }
    if (!K_OK(k, r) || !d_count(r, &n))
        return NULL;
    vec_reserve(&c->arena, &b->operands, n);
    for (uint32_t i = 0; i < n && K_OK(k, r); i++) {
        KirOperand o = d_operand(k, r);
        vec_push(&c->arena, &b->operands, o);
    }
    if (!K_OK(k, r) || !d_count(r, &n))
        return NULL;
    vec_reserve(&c->arena, &b->consts, n);
    for (uint32_t i = 0; i < n && K_OK(k, r); i++) {
        ConstValue v;
        if (!d_const(k, r, &v, 0))
            return NULL;
        vec_push(&c->arena, &b->consts, v);
    }
    if (!K_OK(k, r) || !d_count(r, &n))
        return NULL;
    vec_reserve(&c->arena, &b->blocks, n);
    for (uint32_t i = 0; i < n && K_OK(k, r); i++) {
        KirBlock bl = { 0 };
        bl.unroll_hint = (uint16_t)rd_u32(r);
        uint32_t ns;
        if (!d_count(r, &ns))
            return NULL;
        vec_reserve(&c->arena, &bl.stmts, ns);
        for (uint32_t s = 0; s < ns && K_OK(k, r); s++) {
            KirStmt st = d_stmt(k, r);
            vec_push(&c->arena, &bl.stmts, st);
        }
        KirTerm *t = &bl.term;
        t->kind = rd_u8(r);
        t->implicit = rd_u8(r) != 0;
        t->target = rd_u32(r);
        t->other = rd_u32(r);
        t->first_op = rd_u32(r);
        t->nops = rd_u32(r);
        t->span = d_span(k, r);
        uint32_t nc;
        if (!d_count(r, &nc))
            return NULL;
        for (uint32_t ci = 0; ci < nc && K_OK(k, r); ci++) {
            KirCase cs;
            if (!d_const(k, r, &cs.value, 0))
                return NULL;
            cs.target = rd_u32(r);
            vec_push(&c->arena, &t->cases, cs);
        }
        vec_push(&c->arena, &b->blocks, bl);
    }
    if (!K_OK(k, r) || !valid_body(b))
        return NULL;
    return b;
}

/* The file of each path the record names, in this run. */
static bool d_files(KDec *k, Rd *r)
{
    Compiler *c = k->c;
    UnitState *s = c->incr->us;
    uint32_t n;
    if (!d_count(r, &n))
        return false;
    if (!s->files_indexed) {
        s->files_indexed = true;
        for (uint32_t f = 0; f < c->files.len; f++) {
            const char *p = c->files.items[f]->path;
            incr_hmap_put(&s->file_by_path, hash_of(p, strlen(p)), f + 1);
        }
    }
    k->files = arena_alloc(&c->arena, (n + 1) * sizeof *k->files);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t l;
        const char *p = rd_str(r, &l);
        if (r->bad)
            return false;
        uint32_t f = incr_hmap_get(&s->file_by_path, hash_of(p, l));
        if (!f || f == HMAP_AMBIGUOUS)
            return false;
        k->files[i] = f - 1;
    }
    k->nfiles = n;
    return true;
}

bool incr_kir_decode(Compiler *c, struct KirProgram *kp, const uint8_t *p, size_t len)
{
    UnitState *s = c->incr->us;
    KDec k = { .c = c, .kp = kp, .d = { .c = c, .s = s } };
    Rd r = rd_init(p, len);
    if (!incr_dec_types(&k.d, &r) || !d_files(&k, &r) || !d_insts(&k, &r))
        return false;
    uint32_t n;
    if (!d_count(&r, &n))
        return false;
    for (uint32_t i = 0; i < n; i++) {
        bool keep;
        KirBody *b = d_body(&k, &r, &keep);
        if (!b)
            return false;
        if (keep)
            vec_push(&c->arena, &kp->bodies, b);
    }
    return rd_end(&r) && !r.bad;
}
