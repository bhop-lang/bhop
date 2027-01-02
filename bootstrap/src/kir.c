/* KIR construction, analyses and dump (kir.h). */
#include "kir.h"
#include "idset.h"

#include <inttypes.h>
#include <string.h>

/* ---- Building ------------------------------------------------------------ */

uint64_t kir_type_align(Compiler *c, TypeId t)
{
    uint64_t size, align;
    return type_layout(c, t, &size, &align) ? align : 1;
}

/* The alignment that the address of place p is known to have: that of
 * its type, unless a field of a `@packed` struct on its path places it
 * lower (at 1, or at the field's own `@align(n)`). A dereference or an
 * element of a slice or buffer is aligned again. One walk over the
 * projections. */
uint64_t kir_place_align(Compiler *c, const KirBody *b, KirPlace p)
{
    TypeId t = p.base_kind == KB_LOCAL ? b->locals.items[p.base].type : decl_get(c, p.base)->type;
    uint64_t g = UINT64_MAX;
    for (uint32_t i = 0; i < p.nproj; i++) {
        const KirProj *pj = &b->projs.items[p.first_proj + i];
        TypeId u = type_underlying(c, t);
        TypeKind k = type_kind(c, u);
        uint64_t step = 0;          /* 0: the alignment of the new type */
        bool fresh = false;         /* an address aligned for its type */
        switch (pj->kind) {
        case KP_FIELD:
            if (k == TY_RANGE) {
                t = pj->a < 2 || pj->a == 5 || pj->a == 6 ? type_elem(c, u) : pj->a == 2 ? TY_U128 : TY_BOOL;
            } else if (k == TY_PAYLOAD) {
                Variant *v = decl_variant(c, type_get(c, u)->a, (uint32_t)type_get(c, u)->n);
                t = c->prog->fields.items[v->first_field + pj->a].type;
            } else {
                const Field *f = decl_field(c, type_decl(c, u), pj->a);
                t = f->type;
                if (k == TY_STRUCT && (decl_get(c, type_decl(c, u))->attrs & DA_PACKED))
                    step = f->align ? f->align : 1;
                else if (f->align > kir_type_align(c, t))
                    step = f->align;
            }
            break;
        case KP_PAYLOAD:
            t = type_payload(c, type_decl(c, u), pj->a);
            break;
        case KP_TUPLE:
            t = type_list(c, u)[pj->a];
            break;
        case KP_INDEX:
            fresh = k == TY_SLICE || k == TY_BUF;
            t = k == TY_MATRIX ? type_vector(c, type_elem(c, u), (uint32_t)(type_get(c, u)->n & 0xFF))
                               : type_elem(c, u);
            break;
        case KP_DEREF:
            fresh = true;
            t = type_elem(c, u);
            break;
        case KP_VARIANT_FIELD: {
            Variant *v = decl_variant(c, type_decl(c, u), pj->a);
            t = c->prog->fields.items[v->first_field + pj->b].type;
            break;
        }
        case KP_LANE: case KP_OPT_VALUE: case KP_ERR_VALUE:
            t = type_elem(c, u);
            break;
        case KP_ERR_ERROR:
            t = type_err(c, u);
            break;
        }
        if (fresh) {
            g = UINT64_MAX;
            continue;
        }
        if (!step)
            step = kir_type_align(c, t);
        if (step < g)
            g = step;
    }
    return g;
}


InstId kir_closure_instance(Compiler *c, KirProgram *kp, KirInstKind kind, DeclId fn, NodeId lit, uint32_t aux)
{
    if (!kp->instances.len)
        vec_push(&c->arena, &kp->instances, ((KirInstance){ 0 }));
    uint32_t ordinal = 0;
    if (kind == KI_CLOSURE) {
        u32map_get(&kp->closures_made, aux, &ordinal);
        u32map_put(&c->arena, &kp->closures_made, aux, ordinal + 1);
    }
    vec_push(&c->arena, &kp->instances, ((KirInstance){ fn, NULL, 0, lit, (uint8_t)kind, aux, ordinal, 0 }));
    return kp->instances.len - 1;
}

InstId kir_closure_ref(Compiler *c, KirProgram *kp, DeclId fn, NodeId lit, InstId parent, uint32_t number,
                       TypeId fty)
{
    if (!kp->instances.len)
        vec_push(&c->arena, &kp->instances, ((KirInstance){ 0 }));
    TypeId key[2] = { type_constarg(c, TY_U32, parent), type_constarg(c, TY_U32, number) };
    TypeId kt = type_targs(c, key, 2);
    uint32_t found;
    if (u32map_get(&kp->closure_by_key, kt, &found)) {
        KirInstance *in = &kp->instances.items[found];
        if (lit && !in->lit)
            in->lit = lit;
        if (fty && !in->fty)
            in->fty = fty;
        return found;
    }
    vec_push(&c->arena, &kp->instances,
             ((KirInstance){ fn, NULL, 0, lit, KI_CLOSURE, parent, number, fty }));
    InstId id = kp->instances.len - 1;
    u32map_put(&c->arena, &kp->closure_by_key, kt, id);
    return id;
}

static uint32_t inst_hash(DeclId fn, const TypeId *targs, uint32_t ntargs)
{
    uint32_t h = hash_bytes(&fn, sizeof fn) ^ hash_bytes(targs, ntargs * sizeof *targs) * 31u;
    return h ? h : 1;
}

static InstId kir_instance_ex(Compiler *c, KirProgram *kp, DeclId fn, const TypeId *targs, uint32_t ntargs, uint32_t kwrap)
{
    /* Direct calls and function values both use this instance identity. */
    DeclId body = specialized_body(c, fn, targs, ntargs);
    if (body) {
        fn = body;
        targs = NULL;
        ntargs = 0;
    }
    if (!kp->instances.len)
        vec_push(&c->arena, &kp->instances, ((KirInstance){ 0 }));
    uint32_t found;
    if (!ntargs && !kwrap && u32map_get(&kp->plain_inst, fn, &found))
        return found;
    /* Instances with type arguments or kernel-wrap mode are keyed by hash of (fn, targs, kwrap). */
    uint32_t h = 0, head = 0;
    if (ntargs || kwrap) {
        h = inst_hash(fn, targs, ntargs) ^ (kwrap * 2654435761u);
        if (!h) h = 1;
        u32map_get(&kp->inst_by_hash, h, &head);
    }
    for (InstId i = head; i; i = kp->inst_next.items[i]) {
        const KirInstance *in = &kp->instances.items[i];
        if (in->kind == KI_FN && in->fn == fn && in->ntargs == ntargs && in->aux == kwrap &&
            (!ntargs || !memcmp(in->targs, targs, ntargs * sizeof *targs)))
            return i;
    }
    TypeId *copy = NULL;
    if (ntargs) {
        copy = arena_alloc(&c->arena, ntargs * sizeof *copy);
        memcpy(copy, targs, ntargs * sizeof *copy);
    }
    vec_push(&c->arena, &kp->instances, ((KirInstance){ fn, copy, ntargs, 0, KI_FN, kwrap, 0, 0 }));
    InstId id = kp->instances.len - 1;
    while (kp->inst_next.len < kp->instances.len)
        vec_push(&c->arena, &kp->inst_next, 0);
    if (ntargs || kwrap) {
        kp->inst_next.items[id] = head;
        u32map_put(&c->arena, &kp->inst_by_hash, h, id);
    }
    if (!ntargs && !kwrap)
        u32map_put(&c->arena, &kp->plain_inst, fn, id);
    return id;
}

InstId kir_instance(Compiler *c, KirProgram *kp, DeclId fn, const TypeId *targs, uint32_t ntargs)
{
    return kir_instance_ex(c, kp, fn, targs, ntargs, 0);
}

InstId kir_kernel_wrap_instance(Compiler *c, KirProgram *kp, DeclId fn, const TypeId *targs, uint32_t ntargs)
{
    return kir_instance_ex(c, kp, fn, targs, ntargs, 1);
}

KirBody *kir_body_new(Compiler *c, InstId inst, DeclId fn, TypeId ret)
{
    KirBody *b = arena_alloc(&c->arena, sizeof *b);
    b->inst = inst;
    b->fn = fn;
    vec_push(KIR_AR(c), &b->locals, ((KirLocal){ .type = ret }));
    vec_push(KIR_AR(c), &b->projs, ((KirProj){ 0 }));     /* index 0 unused */
    return b;
}

#define COMPACT(to, v)                                                       \
    do {                                                                     \
        void *p_ = (v).len ? arena_alloc((to), (size_t)(v).len * sizeof *(v).items) : NULL; \
        if ((v).len)                                                         \
            memcpy(p_, (v).items, (size_t)(v).len * sizeof *(v).items);     \
        (v).items = p_;                                                      \
        (v).cap = (v).len;                                                   \
    } while (0)

void kir_body_compact(KirBody *b, Arena *to)
{
    COMPACT(to, b->locals);
    COMPACT(to, b->blocks);
    for (uint32_t i = 0; i < b->blocks.len; i++) {
        COMPACT(to, b->blocks.items[i].stmts);
        COMPACT(to, b->blocks.items[i].term.cases);
    }
    COMPACT(to, b->projs);
    COMPACT(to, b->operands);
    COMPACT(to, b->consts);
    COMPACT(to, b->parts);
    COMPACT(to, b->asms);
    for (uint32_t i = 0; i < b->asms.len; i++) {
        KirAsm *ka = &b->asms.items[i];
        if (ka->nops && ka->ops) {
            KirAsmOp *p = arena_alloc(to, (size_t)ka->nops * sizeof *p);
            memcpy(p, ka->ops, (size_t)ka->nops * sizeof *p);
            ka->ops = p;
        }
    }
}

/* ---- Move forwarding ----------------------------------------------------
 *
 * Lowering puts each value it makes in a temporary and moves it on:
 * `_6 = Call(new); _8 = move _6; _10 = Aggregate(.., move _8); _12 =
 * move _10; Call(push, .., move _12)`. A temporary with drop glue lives
 * in its frame record, in memory (cgen.c), so each move is a copy that
 * reloads what was just stored. When the temporary is used only by that
 * move, and nothing but drop-flag stores comes between its assignment and
 * the move, the assignment is made to the move's target instead and the
 * move removed. The temporary's flag is still set and cleared, and its
 * drop, if any, never runs. Runs after the checks, on code only. */

typedef struct FwdState {
    const KirBody *b;
    uint32_t *nuse;             /* per local: reads and moves */
    uint32_t *ndef;             /* per local: assignments of the whole */
    bool *pinned;               /* per local: used in a way not to forward */
} FwdState;

static void fwd_place(FwdState *st, const KirPlace *p, bool pin)
{
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pr = &st->b->projs.items[p->first_proj + i];
        if (pr->kind == KP_INDEX)
            st->nuse[pr->a]++;
    }
    if (p->base_kind != KB_LOCAL)
        return;
    st->nuse[p->base]++;
    if (pin || p->nproj)
        st->pinned[p->base] = true;
}

static void fwd_operands(FwdState *st, uint32_t first, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &st->b->operands.items[first + i];
        if (o->kind == KO_COPY || o->kind == KO_MOVE)
            fwd_place(st, &o->place, false);
    }
}

/* Whether s stores a constant into a drop flag. */
static bool fwd_flag_store(const KirBody *b, const KirStmt *s)
{
    return s->kind == KS_ASSIGN && s->place.base_kind == KB_LOCAL && s->place.nproj == 0
           && b->locals.items[s->place.base].is_flag && s->rv.kind == KR_USE && s->rv.nops == 1
           && b->operands.items[s->rv.first_op].kind == KO_CONST;
}

/* Whether flag is 0 or statement i of blk clears it. */
static bool fwd_flag_cleared(const KirBody *b, const KirBlock *blk, uint32_t i, LocalId flag)
{
    if (!flag)
        return true;
    if (i >= blk->stmts.len || !fwd_flag_store(b, &blk->stmts.items[i])
        || blk->stmts.items[i].place.base != flag)
        return false;
    const ConstValue *v = &b->consts.items[b->operands.items[blk->stmts.items[i].rv.first_op].konst];
    return v->mag == 0;
}

void kir_forward_moves(Compiler *c, KirBody *b, Arena *scratch)
{
    uint32_t n = b->locals.len;
    if (!n)
        return;
    FwdState st = { .b = b };
    st.nuse = arena_alloc(scratch, n * sizeof *st.nuse);
    st.ndef = arena_alloc(scratch, n * sizeof *st.ndef);
    st.pinned = arena_alloc(scratch, n * sizeof *st.pinned);
    uint32_t *defat = arena_alloc(scratch, n * sizeof *defat);
    /* pay[l]: the statement that stores the value of l, an error union
     * whose assignment (defat[l]) is a header-only Ok. */
    uint32_t *pay = arena_alloc(scratch, n * sizeof *pay);
    memset(st.nuse, 0, n * sizeof *st.nuse);
    memset(st.ndef, 0, n * sizeof *st.ndef);
    memset(st.pinned, 0, n * sizeof *st.pinned);
    for (LocalId l = 0; l < n; l++) {
        const KirLocal *lo = &b->locals.items[l];
        defat[l] = UINT32_MAX;
        pay[l] = UINT32_MAX;
        if (l == 0 || l <= b->nparams || lo->name || lo->user || lo->is_param || lo->by_pointer
            || lo->by_ref || lo->is_flag || lo->const_copy || lo->move_param || lo->mut_closure
            || lo->is_workgroup)
            st.pinned[l] = true;
    }
    for (uint32_t i = 0; i < b->parts.len; i++)
        st.pinned[b->parts.items[i].owner] = true;
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            const KirStmt *s = &blk->stmts.items[i];
            switch (s->kind) {
            case KS_ASSIGN:
                if (kir_rvalue_has_place(&s->rv))
                    fwd_place(&st, &s->rv.place, true);
                fwd_operands(&st, s->rv.first_op, s->rv.nops);
                if (s->place.base_kind == KB_LOCAL && s->place.nproj == 0)
                    st.ndef[s->place.base]++;
                else
                    fwd_place(&st, &s->place, true);
                break;
            case KS_DROP:
                /* A drop by flag stays, and finds the flag clear. */
                if (s->place.base_kind == KB_LOCAL && (s->place.nproj || !s->local))
                    st.pinned[s->place.base] = true;
                break;
            case KS_STORAGE_DEAD:
                break;
            case KS_TRACE: case KS_FORMAT:
                fwd_place(&st, &s->place, true);
                fwd_operands(&st, s->first_op, s->nops);
                break;
            default:
                fwd_operands(&st, s->first_op, s->nops);
                break;
            }
        }
        fwd_operands(&st, blk->term.first_op, blk->term.nops);
    }
    /* Per block, defat[l] is the index in the rewritten statements of the
     * assignment to l, while it is the last that is not a flag store. */
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        KirBlock *blk = &b->blocks.items[bb];
        uint32_t w = 0, last = UINT32_MAX;
        LocalId lastdef = 0;
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            KirStmt s = blk->stmts.items[i];
            if (fwd_flag_store(b, &s)) {
                blk->stmts.items[w++] = s;
                continue;
            }
            if (s.kind == KS_ASSIGN && s.place.base_kind == KB_LOCAL && s.place.nproj == 0
                && s.rv.kind == KR_USE && s.rv.nops == 1) {
                const KirOperand *o = &b->operands.items[s.rv.first_op];
                LocalId a = o->place.base, t = s.place.base;
                if (o->kind == KO_MOVE && o->place.base_kind == KB_LOCAL && o->place.nproj == 0
                    && last != UINT32_MAX && lastdef == a && defat[a] == last && a != t
                    && !st.pinned[a] && st.nuse[a] == 1 && st.ndef[a] == 1
                    && (t == 0 || t > b->nparams) && !b->locals.items[t].by_pointer
                    && b->locals.items[a].type == b->locals.items[t].type
                    && fwd_flag_cleared(b, blk, i + 1, b->locals.items[a].flag)) {
                    blk->stmts.items[last].place.base = t;
                    if (pay[a] != UINT32_MAX)
                        blk->stmts.items[pay[a]].place.base = t;
                    /* Never holding a value now, it needs no place in the
                     * frame record; its drop stays, by its flag, clear. */
                    b->locals.items[a].flag = 0;
                    defat[a] = UINT32_MAX;
                    defat[t] = last;
                    pay[t] = pay[a];
                    pay[a] = UINT32_MAX;
                    lastdef = t;
                    continue;
                }
            }
            /* `_t = Ok(move _a)` after `_a`'s assignment: that one stores
             * into `_t`'s value instead, and the Ok sets only the header,
             * so that a large value is built where it ends up. */
            uint32_t payload = UINT32_MAX;
            if (s.kind == KS_ASSIGN && s.place.base_kind == KB_LOCAL && s.place.nproj == 0
                && s.rv.kind == KR_ERR_OK && s.rv.nops == 1) {
                const KirOperand *o = &b->operands.items[s.rv.first_op];
                LocalId a = o->place.base, t = s.place.base;
                if (o->kind == KO_MOVE && o->place.base_kind == KB_LOCAL && o->place.nproj == 0
                    && last != UINT32_MAX && lastdef == a && defat[a] == last && a != t && pay[a] == UINT32_MAX
                    && !st.pinned[a] && st.nuse[a] == 1 && st.ndef[a] == 1
                    && (t == 0 || t > b->nparams) && !b->locals.items[t].by_pointer
                    && type_elem(c, b->locals.items[t].type) == b->locals.items[a].type
                    && fwd_flag_cleared(b, blk, i + 1, b->locals.items[a].flag)) {
                    blk->stmts.items[last].place = kir_place_project(c, b, kir_place_local(b, t),
                        (KirProj){ .kind = KP_ERR_VALUE }, b->locals.items[a].type);
                    b->locals.items[a].flag = 0;
                    defat[a] = UINT32_MAX;
                    s.rv.nops = 0;
                    payload = last;
                }
            }
            if (lastdef)
                defat[lastdef] = UINT32_MAX;
            lastdef = 0;
            last = w;
            if (s.kind == KS_ASSIGN && s.place.base_kind == KB_LOCAL && s.place.nproj == 0) {
                lastdef = s.place.base;
                defat[lastdef] = w;
                pay[lastdef] = payload;
            }
            blk->stmts.items[w++] = s;
        }
        if (lastdef)
            defat[lastdef] = UINT32_MAX;
        blk->stmts.len = w;
    }
}

bool kir_part_overlaps(const KirBody *b, const KirPart *part, const KirPlace *p, bool *covers)
{
    *covers = false;
    if (p->base_kind != KB_LOCAL || p->base != part->owner)
        return false;
    uint32_t n = p->nproj < part->nproj ? p->nproj : part->nproj;
    for (uint32_t i = 0; i < n; i++) {
        const KirProj *x = &b->projs.items[p->first_proj + i], *y = &b->projs.items[part->first_proj + i];
        if (x->kind != y->kind || x->a != y->a)
            return false;
    }
    *covers = p->nproj <= part->nproj;
    return true;
}

LocalId kir_local(Compiler *c, KirBody *b, TypeId type, Sym name, Span span, bool user)
{
    KirLocal l = { .type = type, .name = name, .span = span, .user = user };
    vec_push(KIR_AR(c), &b->locals, l);
    return b->locals.len - 1;
}

BlockId kir_block(Compiler *c, KirBody *b)
{
    vec_push(KIR_AR(c), &b->blocks, ((KirBlock){ 0 }));
    return b->blocks.len - 1;
}

KirPlace kir_place_local(const KirBody *b, LocalId l)
{
    return (KirPlace){ KB_LOCAL, l, 0, 0, b->locals.items[l].type };
}

KirPlace kir_place_project(Compiler *c, KirBody *b, KirPlace base, KirProj p, TypeId type)
{
    KirPlace r = base;
    r.nproj = base.nproj + 1;
    r.type = type;
    /* Projections are never changed once made, so a base whose list ends
     * the array shares it: a path of n steps takes O(n), not O(n^2). */
    if (base.nproj && base.first_proj + base.nproj == b->projs.len) {
        vec_push(KIR_AR(c), &b->projs, p);
        return r;
    }
    r.first_proj = b->projs.len;
    for (uint32_t i = 0; i < base.nproj; i++)
        vec_push(KIR_AR(c), &b->projs, b->projs.items[base.first_proj + i]);
    vec_push(KIR_AR(c), &b->projs, p);
    return r;
}

KirOperand kir_copy(KirPlace p) { return (KirOperand){ .kind = KO_COPY, .type = p.type, .place = p }; }
KirOperand kir_move(KirPlace p) { return (KirOperand){ .kind = KO_MOVE, .type = p.type, .place = p }; }

KirOperand kir_const(Compiler *c, KirBody *b, TypeId type, ConstValue v)
{
    vec_push(KIR_AR(c), &b->consts, v);
    return (KirOperand){ .kind = KO_CONST, .type = type, .konst = b->consts.len - 1 };
}

uint32_t kir_operands(Compiler *c, KirBody *b, const KirOperand *ops, uint32_t n)
{
    uint32_t first = b->operands.len;
    for (uint32_t i = 0; i < n; i++)
        vec_push(KIR_AR(c), &b->operands, ops[i]);
    return first;
}

/* Sets drop flag `flag` to v after the statements pushed so far. */
static void set_flag(Compiler *c, KirBody *b, BlockId bb, LocalId flag, bool v, Span at)
{
    KirOperand o = kir_const(c, b, TY_BOOL, (ConstValue){ .kind = CV_BOOL, .mag = v });
    KirStmt st = { .kind = KS_ASSIGN, .place = kir_place_local(b, flag), .span = at };
    st.rv = (KirRvalue){ .kind = KR_USE, .type = TY_BOOL, .first_op = kir_operands(c, b, &o, 1), .nops = 1 };
    vec_push(KIR_AR(c), &b->blocks.items[bb].stmts, st);
}

/* Pushes s, then keeps the drop flags of the owners it moves out of or
 * assigns as a whole (KirLocal.flag): a move clears the flag, an
 * assignment sets it. */
void kir_push(Compiler *c, KirBody *b, BlockId bb, KirStmt s)
{
    vec_push(KIR_AR(c), &b->blocks.items[bb].stmts, s);
    uint32_t first = s.kind == KS_ASSIGN ? s.rv.first_op : s.first_op;
    uint32_t n = s.kind == KS_ASSIGN ? s.rv.nops : s.nops;
    if (s.kind == KS_DROP)
        n = 0;
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &b->operands.items[first + i];
        if (o->kind == KO_MOVE && o->place.base_kind == KB_LOCAL && o->place.nproj == 0
            && b->locals.items[o->place.base].flag)
            set_flag(c, b, bb, b->locals.items[o->place.base].flag, false, s.span);
    }
    if (s.kind == KS_ASSIGN && s.place.base_kind == KB_LOCAL && s.place.nproj == 0
        && b->locals.items[s.place.base].flag)
        set_flag(c, b, bb, b->locals.items[s.place.base].flag, true, s.span);
}

void kir_terminate(KirBody *b, BlockId bb, KirTerm t)
{
    b->blocks.items[bb].term = t;
}

/* ---- Successors ------------------------------------------------------------ */

static uint32_t successors(const KirBody *b, BlockId bb, BlockId *out, uint32_t max)
{
    const KirTerm *t = &b->blocks.items[bb].term;
    uint32_t n = 0;
    switch (t->kind) {
    case KT_GOTO:
        out[n++] = t->target;
        break;
    case KT_BRANCH:
        out[n++] = t->target;
        out[n++] = t->other;
        break;
    case KT_SWITCH:
        for (uint32_t i = 0; i < t->cases.len && n + 1 < max; i++)
            out[n++] = t->cases.items[i].target;
        out[n++] = t->other;
        break;
    default:
        break;
    }
    return n;
}

static uint32_t max_successors(const KirBody *b, BlockId bb)
{
    const KirTerm *t = &b->blocks.items[bb].term;
    return t->kind == KT_SWITCH ? t->cases.len + 1 : 2;
}

void kir_cfg(const KirBody *b, Arena *a, KirCfg *g)
{
    uint32_t nb = b->blocks.len, ne = 0;
    g->soff = arena_alloc(a, (nb + 1) * sizeof *g->soff);
    for (uint32_t bb = 0; bb < nb; bb++)
        ne += max_successors(b, bb);
    g->succ = arena_alloc(a, (ne + 1) * sizeof *g->succ);
    uint32_t o = 0;
    for (uint32_t bb = 0; bb < nb; bb++) {
        g->soff[bb] = o;
        o += successors(b, bb, &g->succ[o], max_successors(b, bb));
    }
    g->soff[nb] = o;
    g->poff = arena_alloc(a, (nb + 1) * sizeof *g->poff);
    for (uint32_t j = 0; j < o; j++)
        g->poff[g->succ[j] + 1]++;
    for (uint32_t bb = 0; bb < nb; bb++)
        g->poff[bb + 1] += g->poff[bb];
    g->pred = arena_alloc(a, (o + 1) * sizeof *g->pred);
    uint32_t *fill = arena_alloc(a, (nb + 1) * sizeof *fill);
    for (uint32_t bb = 0; bb < nb; bb++)
        for (uint32_t j = g->soff[bb]; j < g->soff[bb + 1]; j++) {
            uint32_t s = g->succ[j];
            g->pred[g->poff[s] + fill[s]++] = bb;
        }
    /* Reverse postorder, by depth-first search. */
    g->order = arena_alloc(a, (nb + 1) * sizeof *g->order);
    g->reach = arena_alloc(a, nb + 1);
    g->nr = 0;
    if (!nb)
        return;
    BlockId *stack = arena_alloc(a, (size_t)nb * sizeof *stack);
    uint32_t *next = fill;
    memset(next, 0, (nb + 1) * sizeof *next);
    uint32_t sp = 0, pos = nb;
    stack[sp++] = 0;
    g->reach[0] = true;
    while (sp) {
        BlockId bb = stack[sp - 1];
        if (g->soff[bb] + next[bb] < g->soff[bb + 1]) {
            BlockId s = g->succ[g->soff[bb] + next[bb]++];
            if (!g->reach[s]) {
                g->reach[s] = true;
                stack[sp++] = s;
            }
            continue;
        }
        sp--;
        g->order[--pos] = bb;
    }
    g->nr = nb - pos;
    memmove(g->order, g->order + pos, g->nr * sizeof *g->order);
}

/* ---- Definite assignment and missing return (DESIGN.md 5.3) ---------------- */

/* Each user local's state is independent of the others', and matters only
 * where the local is live: where some path reaches a use of it before an
 * assignment of it as a whole (a move is a use). So the entry state of a
 * block keeps only live user locals: those some path leaves unassigned
 * (`un`, the complement of the locals assigned on every path) and those
 * some path moved out of (`mv`). A local that is not live is assigned
 * before its next use on every path, so it counts as assigned. In a body
 * without errors both sets are empty: no live local is unassigned. The
 * sets are persistent (idset.h), and so is the liveness, whose sets share
 * what does not change from one block to the next. */
/* A use of a variable after its value or a part was moved out. */
typedef struct DaMovedUse {
    uint32_t l;
    Span at;
} DaMovedUse;

typedef struct DaState {
    Compiler *c;
    const KirBody *b;
    Arena scratch;
    PPool pool;
    PFam fam;                   /* sets of user locals */
    KirCfg g;
    int32_t *uix;               /* local -> user local index, or -1 */
    bool *uparam;               /* per user local: a parameter */
    uint32_t nu;
    /* The parts moved out of user locals (KirPart): each a variable of its
     * own after the user locals, reported as local count + part index. */
    uint32_t nl;
    int32_t *pslot;             /* part -> its index among the variables, or -1 */
    uint32_t *pfirst;           /* local -> its first part, index + 1, or 0 */
    uint8_t *cur;               /* per user local: DA_* */
    Vec(uint32_t) touched;      /* those with DA_LISTED */
    PNode **live_in, **un, **mv;
    PNode *lw;                  /* liveness: the set being computed */
    bool *reached, *pending;
    /* Reporting pass: the earliest unassigned use of each local. */
    bool report;
    Span *first_use;
    bool *has_use;
    bool *after_move;           /* the first use found may follow a move */
    /* Every use after a move in a block is an error of its own (7.2),
     * one per line; an unassigned local is reported at its first use. */
    Vec(DaMovedUse) moved_uses;
} DaState;

enum { DA_UNSET = 1, DA_MOVED = 2, DA_LISTED = 4 };

static bool span_before(Span a, Span b)
{
    return a.file != b.file ? a.file < b.file : a.start < b.start;
}

static void da_set(DaState *st, uint32_t u, uint8_t set, uint8_t clear)
{
    if (!(st->cur[u] & DA_LISTED)) {
        st->cur[u] |= DA_LISTED;
        vec_push(&st->scratch, &st->touched, u);
    }
    st->cur[u] = (uint8_t)((st->cur[u] & ~clear) | set);
}

/* The variables a statement or terminator reads (for liveness): f gets
 * the variable's index and its report index. */
typedef void (*DaUse)(DaState *st, uint32_t u, uint32_t ri, Span at);

static void da_use_local(DaState *st, LocalId l, Span at, DaUse f)
{
    if (st->uix[l] >= 0)
        f(st, (uint32_t)st->uix[l], l, at);
}

/* A use of place p: of its local and the parts p overlaps. When p is the
 * target of an assignment, the parts it covers are assigned, not used. */
static void da_use_place_(DaState *st, const KirPlace *p, Span at, DaUse f, bool target)
{
    if (p->base_kind != KB_LOCAL)
        return;
    da_use_local(st, p->base, at, f);
    for (uint32_t i = st->pfirst[p->base]; i; i = st->b->parts.items[i - 1].next) {
        bool covers;
        if (st->pslot[i - 1] >= 0 && kir_part_overlaps(st->b, &st->b->parts.items[i - 1], p, &covers)
            && !(target && covers))
            f(st, (uint32_t)st->pslot[i - 1], st->nl + i - 1, at);
    }
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pj = &st->b->projs.items[p->first_proj + i];
        if (pj->kind == KP_INDEX)
            da_use_local(st, pj->a, at, f);
    }
}

static void da_use_place(DaState *st, const KirPlace *p, Span at, DaUse f)
{
    da_use_place_(st, p, at, f, false);
}

static void da_use_operands(DaState *st, uint32_t first, uint32_t n, Span at, DaUse f)
{
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &st->b->operands.items[first + i];
        if (o->kind == KO_COPY || o->kind == KO_MOVE)
            da_use_place(st, &o->place, at, f);
    }
}

/* Calls f for each local s reads, moves out of included. */
static void da_uses(DaState *st, const KirStmt *s, DaUse f)
{
    switch (s->kind) {
    case KS_ASSIGN: {
        const KirRvalue *rv = &s->rv;
        if (kir_rvalue_has_place(rv))
            da_use_place(st, &rv->place, s->span, f);
        da_use_operands(st, rv->first_op, rv->nops, s->span, f);
        if (s->place.nproj != 0 || s->place.base_kind != KB_LOCAL)
            da_use_place_(st, &s->place, s->span, f, true);
        break;
    }
    case KS_CHECK_BOUNDS: case KS_CHECK_SOME: case KS_KPRINT: case KS_PANIC: case KS_RUNTIME:
        da_use_operands(st, s->first_op, s->nops, s->span, f);
        break;
    case KS_FORMAT:
    case KS_TRACE:
        da_use_operands(st, s->first_op, s->nops, s->span, f);
        da_use_place(st, &s->place, s->span, f);
        break;
    default:
        break;
    }
}

static void use_local(DaState *st, uint32_t u, uint32_t l, Span at)
{
    if (!(st->cur[u] & DA_UNSET))
        return;
    if (st->cur[u] & DA_MOVED) {
        if (!st->report) {
            /* Reported, then assigned for the blocks after it, so that
             * a match's arms do not repeat the use of its operand. */
            da_set(st, u, 0, DA_UNSET);
            return;
        }
        for (uint32_t i = st->moved_uses.len; i-- > 0;) {
            const DaMovedUse *d = &st->moved_uses.items[i];
            if (d->at.file == at.file && d->at.line == at.line)
                return;         /* reported on this line */
        }
        vec_push(&st->scratch, &st->moved_uses, ((DaMovedUse){ .l = l, .at = at }));
        return;
    }
    if (st->report && (!st->has_use[l] || span_before(at, st->first_use[l]))) {
        st->first_use[l] = at;
        st->has_use[l] = true;
        st->after_move[l] = (st->cur[u] & DA_MOVED) != 0;
    }
    da_set(st, u, 0, DA_UNSET);   /* reported once, then treated as assigned */
}

/* Sets and clears flags of each part of a user local that place p covers. */
static void da_covered(DaState *st, const KirPlace *p, uint8_t set, uint8_t clear)
{
    if (p->base_kind != KB_LOCAL)
        return;
    for (uint32_t i = st->pfirst[p->base]; i; i = st->b->parts.items[i - 1].next) {
        bool covers;
        if (st->pslot[i - 1] >= 0 && kir_part_overlaps(st->b, &st->b->parts.items[i - 1], p, &covers) && covers)
            da_set(st, (uint32_t)st->pslot[i - 1], set, clear);
    }
}

/* A move out of a whole user local leaves it unassigned (7.2), and a move
 * out of a part of one the parts it covers. */
static void use_operands(DaState *st, uint32_t first, uint32_t n, Span at)
{
    da_use_operands(st, first, n, at, use_local);
    for (uint32_t i = 0; i < n; i++) {
        const KirOperand *o = &st->b->operands.items[first + i];
        if (o->kind != KO_MOVE || o->place.base_kind != KB_LOCAL)
            continue;
        if (o->place.nproj == 0) {
            if (st->uix[o->place.base] >= 0)
                da_set(st, (uint32_t)st->uix[o->place.base], DA_MOVED | DA_UNSET, 0);
        } else {
            da_covered(st, &o->place, DA_MOVED | DA_UNSET, 0);
        }
    }
}

static void transfer(DaState *st, BlockId bb)
{
    const KirBlock *blk = &st->b->blocks.items[bb];
    for (uint32_t i = 0; i < blk->stmts.len; i++) {
        const KirStmt *s = &blk->stmts.items[i];
        switch (s->kind) {
        case KS_ASSIGN: {
            const KirRvalue *rv = &s->rv;
            bool out_ref_def = rv->kind == KR_REF && (rv->flags & KRF_OUT) != 0;
            if (out_ref_def && rv->place.base_kind == KB_LOCAL) {
                bool direct_loc = rv->place.nproj == 0 && st->uix[rv->place.base] >= 0;
                bool out_deref = rv->place.nproj == 1
                    && st->b->projs.items[rv->place.first_proj].kind == KP_DEREF
                    && st->b->locals.items[rv->place.base].is_out_param
                    && st->uix[rv->place.base] >= 0;
                if (direct_loc || out_deref)
                    da_set(st, (uint32_t)st->uix[rv->place.base], 0, DA_UNSET | DA_MOVED);
                else
                    da_use_place(st, &rv->place, s->span, use_local);
            } else if (kir_rvalue_has_place(rv)) {
                da_use_place(st, &rv->place, s->span, use_local);
            }
            use_operands(st, rv->first_op, rv->nops, s->span);
            bool assign_out = s->place.base_kind == KB_LOCAL && s->place.nproj == 1
                && st->b->projs.items[s->place.first_proj].kind == KP_DEREF
                && st->b->locals.items[s->place.base].is_out_param
                && st->uix[s->place.base] >= 0;
            if ((s->place.nproj == 0 && s->place.base_kind == KB_LOCAL) || assign_out) {
                if (st->uix[s->place.base] >= 0)
                    da_set(st, (uint32_t)st->uix[s->place.base], 0, DA_UNSET | DA_MOVED);
            } else {
                da_use_place_(st, &s->place, s->span, use_local, true);
            }
            da_covered(st, &s->place, 0, DA_UNSET | DA_MOVED);
            break;
        }
        case KS_CHECK_BOUNDS: case KS_CHECK_SOME: case KS_KPRINT: case KS_PANIC: case KS_RUNTIME:
            use_operands(st, s->first_op, s->nops, s->span);
            break;
        case KS_FORMAT:
        case KS_TRACE:
            use_operands(st, s->first_op, s->nops, s->span);
            da_use_place(st, &s->place, s->span, use_local);
            break;
        default:
            break;
        }
    }
    use_operands(st, blk->term.first_op, blk->term.nops, blk->term.span);
}

/* ---- Liveness of user locals ---- */

static void live_add(DaState *st, uint32_t u, uint32_t ri, Span at)
{
    (void)at;
    (void)ri;
    ps_add(&st->fam, &st->lw, u);
}

/* Liveness: an assignment to place p ends the variables it covers. */
static void live_kill(DaState *st, const KirPlace *p)
{
    if (p->base_kind != KB_LOCAL)
        return;
    if (p->nproj == 0 && st->uix[p->base] >= 0)
        ps_del(&st->fam, &st->lw, (uint32_t)st->uix[p->base]);
    for (uint32_t i = st->pfirst[p->base]; i; i = st->b->parts.items[i - 1].next) {
        bool covers;
        if (st->pslot[i - 1] >= 0 && kir_part_overlaps(st->b, &st->b->parts.items[i - 1], p, &covers) && covers)
            ps_del(&st->fam, &st->lw, (uint32_t)st->pslot[i - 1]);
    }
}

static void da_liveness(DaState *st)
{
    const KirBody *b = st->b;
    KirCfg *g = &st->g;
    for (uint32_t oi = 0; oi < g->nr; oi++)
        st->pending[g->order[oi]] = true;
    bool any = true;
    while (any) {
        any = false;
        for (uint32_t oi = g->nr; oi-- > 0;) {
            BlockId bb = g->order[oi];
            if (!st->pending[bb])
                continue;
            st->pending[bb] = false;
            const KirBlock *blk = &b->blocks.items[bb];
            st->lw = NULL;
            for (uint32_t j = g->soff[bb]; j < g->soff[bb + 1]; j++) {
                PNode *t = pf_union(&st->fam, st->lw, st->live_in[g->succ[j]]);
                pn_release(&st->fam, st->lw);
                st->lw = t;
            }
            if (blk->term.kind == KT_RETURN) {
                for (LocalId l = 0; l < b->locals.len; l++)
                    if (b->locals.items[l].is_out_param && st->uix[l] >= 0)
                        ps_add(&st->fam, &st->lw, (uint32_t)st->uix[l]);
            }
            da_use_operands(st, blk->term.first_op, blk->term.nops, blk->term.span, live_add);
            for (uint32_t i = blk->stmts.len; i-- > 0;) {
                const KirStmt *s = &blk->stmts.items[i];
                /* The uses come before the definition: remove it first. */
                if (s->kind == KS_ASSIGN)
                    live_kill(st, &s->place);
                da_uses(st, s, live_add);
            }
            if (!pf_equal(&st->fam, st->lw, st->live_in[bb])) {
                pn_release(&st->fam, st->live_in[bb]);
                st->live_in[bb] = st->lw;
                for (uint32_t j = g->poff[bb]; j < g->poff[bb + 1]; j++)
                    if (g->reach[g->pred[j]] && !st->pending[g->pred[j]]) {
                        st->pending[g->pred[j]] = true;
                        any = true;
                    }
            } else {
                pn_release(&st->fam, st->lw);
            }
            st->lw = NULL;
        }
    }
}

/* Last-use moves (7.2): a retaining copy of a whole user local marked
 * KRF_LASTUSE stays a candidate only where no path from just after it
 * reaches a use of the local before an assignment of it: one backward
 * walk of each block from the liveness at its exit, linear in the body.
 * The borrow checker then drops the candidates where a borrow of the
 * local is live (kir_check_borrows), and the rest move (cgen). */
static void da_last_uses(DaState *st)
{
    KirBody *b = (KirBody *)st->b;
    KirCfg *g = &st->g;
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        KirBlock *blk = &b->blocks.items[bb];
        bool any = false;
        for (uint32_t i = 0; i < blk->stmts.len && !any; i++)
            any = blk->stmts.items[i].kind == KS_ASSIGN && (blk->stmts.items[i].rv.flags & KRF_LASTUSE);
        if (!any)
            continue;
        if (!g->reach[bb]) {
            for (uint32_t i = 0; i < blk->stmts.len; i++)
                blk->stmts.items[i].rv.flags &= (uint16_t)~KRF_LASTUSE;
            continue;
        }
        st->lw = NULL;
        for (uint32_t j = g->soff[bb]; j < g->soff[bb + 1]; j++) {
            PNode *t = pf_union(&st->fam, st->lw, st->live_in[g->succ[j]]);
            pn_release(&st->fam, st->lw);
            st->lw = t;
        }
        da_use_operands(st, blk->term.first_op, blk->term.nops, blk->term.span, live_add);
        for (uint32_t i = blk->stmts.len; i-- > 0;) {
            KirStmt *s = &blk->stmts.items[i];
            if (s->kind == KS_ASSIGN && (s->rv.flags & KRF_LASTUSE)) {
                const KirOperand *o = &b->operands.items[s->rv.first_op];
                int32_t u = o->place.base_kind == KB_LOCAL && !o->place.nproj ? st->uix[o->place.base] : -1;
                if (u < 0 || ps_has(&st->fam, st->lw, (uint32_t)u))
                    s->rv.flags &= (uint16_t)~KRF_LASTUSE;
            }
            if (s->kind == KS_ASSIGN)
                live_kill(st, &s->place);
            da_uses(st, s, live_add);
        }
        pn_release(&st->fam, st->lw);
        st->lw = NULL;
    }
}

/* The working state := the entry state of bb. */
static void da_load(DaState *st, BlockId bb)
{
    for (uint32_t i = 0; i < st->touched.len; i++)
        st->cur[st->touched.items[i]] = 0;
    st->touched.len = 0;
    PS_EACH(u, &st->fam, st->un[bb])
        da_set(st, u, DA_UNSET, 0);
    PS_EACH(u, &st->fam, st->mv[bb])
        da_set(st, u, DA_MOVED, 0);
}

/* Joins the working state into the entry state of bb: unassigned on some
 * path, moved on some; whether that changed it. Only the locals loaded or
 * touched can be either. */
static bool da_join(DaState *st, BlockId bb)
{
    bool changed = !st->reached[bb];
    st->reached[bb] = true;
    for (uint32_t i = 0; i < st->touched.len; i++) {
        uint32_t u = st->touched.items[i];
        uint8_t f = st->cur[u];
        if (!(f & (DA_UNSET | DA_MOVED)) || !ps_has(&st->fam, st->live_in[bb], u))
            continue;
        if (f & DA_UNSET)
            changed |= ps_add(&st->fam, &st->un[bb], u);
        if (f & DA_MOVED)
            changed |= ps_add(&st->fam, &st->mv[bb], u);
    }
    return changed;
}

void kir_check_body(Compiler *c, KirBody *b)
{
    uint32_t nb = b->blocks.len, nl = b->locals.len;
    if (nb == 0)
        return;
    DaState st = { .c = c, .b = b };
    st.pool.arena = &st.scratch;
    kir_cfg(b, &st.scratch, &st.g);
    uint32_t np = b->parts.len;
    st.nl = nl;
    st.uix = arena_alloc(&st.scratch, (size_t)nl * sizeof *st.uix);
    st.uparam = arena_alloc(&st.scratch, (size_t)nl + np + 1);
    st.pslot = arena_alloc(&st.scratch, ((size_t)np + 1) * sizeof *st.pslot);
    st.pfirst = arena_alloc(&st.scratch, (size_t)nl * sizeof *st.pfirst);
    for (LocalId l = 0; l < nl; l++) {
        st.uix[l] = b->locals.items[l].user ? (int32_t)st.nu : -1;
        if (b->locals.items[l].user)
            st.uparam[st.nu++] = (b->locals.items[l].is_param && !b->locals.items[l].is_out_param)
                                 || b->locals.items[l].is_workgroup;
    }
    for (uint32_t i = np; i-- > 0;) {
        const KirPart *pt = &b->parts.items[i];
        st.pslot[i] = st.uix[pt->owner] >= 0 ? (int32_t)st.nu : -1;
        if (st.uix[pt->owner] >= 0)
            st.uparam[st.nu++] = b->locals.items[pt->owner].is_param;
        if (!st.pfirst[pt->owner])
            st.pfirst[pt->owner] = i + 1;
    }
    pf_init(&st.fam, &st.pool, PF_SET, st.nu, NULL);
    st.cur = arena_alloc(&st.scratch, st.nu + 1);
    st.live_in = arena_alloc(&st.scratch, (size_t)nb * sizeof *st.live_in);
    st.un = arena_alloc(&st.scratch, (size_t)nb * sizeof *st.un);
    st.mv = arena_alloc(&st.scratch, (size_t)nb * sizeof *st.mv);
    st.reached = arena_alloc(&st.scratch, nb);
    st.pending = arena_alloc(&st.scratch, nb);
    st.first_use = arena_alloc(&st.scratch, (size_t)(nl + np) * sizeof(Span));
    st.has_use = arena_alloc(&st.scratch, nl + np + 1);
    st.after_move = arena_alloc(&st.scratch, nl + np + 1);

    da_liveness(&st);
    da_last_uses(&st);

    /* A block's entry state is the union over its predecessors, starting
     * from nothing for blocks not yet reached, so unreachable code never
     * reports. At the entry, the user variables that are not parameters
     * are unassigned. */
    PS_EACH(u, &st.fam, st.live_in[0])
        if (!st.uparam[u])
            ps_add(&st.fam, &st.un[0], u);
    st.reached[0] = true;
    st.pending[0] = true;
    bool any = true;
    while (any) {
        any = false;
        for (uint32_t oi = 0; oi < st.g.nr; oi++) {
            BlockId bb = st.g.order[oi];
            if (!st.pending[bb])
                continue;
            st.pending[bb] = false;
            da_load(&st, bb);
            transfer(&st, bb);
            for (uint32_t j = st.g.soff[bb]; j < st.g.soff[bb + 1]; j++) {
                BlockId s = st.g.succ[j];
                if (da_join(&st, s) && !st.pending[s]) {
                    st.pending[s] = true;
                    any = true;
                }
            }
        }
    }

    st.report = true;
    for (BlockId bb = 0; bb < nb; bb++) {
        if (!st.g.reach[bb])
            continue;
        da_load(&st, bb);
        transfer(&st, bb);
    }
    for (uint32_t i = 0; i < st.moved_uses.len; i++) {
        uint32_t l = st.moved_uses.items[i].l;
        Span s = st.moved_uses.items[i].at;
        uint32_t end = span_head_end(c, s.file, s.start, s.end);
        if (l >= nl)
            diag_report(c, SEV_ERROR, "use-after-move", s.file, s.start, end, s.line, s.col,
                        "a part of `%s` is used after it was moved out on some path",
                        sym_text(&c->names, b->locals.items[b->parts.items[l - nl].owner].name));
        else
            diag_report(c, SEV_ERROR, "use-after-move", s.file, s.start, end, s.line, s.col,
                        "`%s` is used after its value was moved out on some path",
                        sym_text(&c->names, b->locals.items[l].name));
    }
    for (uint32_t l = 0; l < nl + np; l++) {
        if (!st.has_use[l])
            continue;
        Span s = st.first_use[l];
        uint32_t end = span_head_end(c, s.file, s.start, s.end);
        /* When some path moved the value out, that is the error (7.2). */
        if (l >= nl)
            diag_report(c, SEV_ERROR, "use-after-move", s.file, s.start, end, s.line, s.col,
                        "a part of `%s` is used after it was moved out on some path",
                        sym_text(&c->names, b->locals.items[b->parts.items[l - nl].owner].name));
        else if (st.after_move[l])
            diag_report(c, SEV_ERROR, "use-after-move", s.file, s.start, end, s.line, s.col,
                        "`%s` is used after its value was moved out on some path",
                        sym_text(&c->names, b->locals.items[l].name));
        else
            diag_report(c, SEV_ERROR, "use-before-assign", s.file, s.start, end, s.line, s.col,
                        "`%s` is used before it is assigned on every path",
                        sym_text(&c->names, b->locals.items[l].name));
    }

    /* A reachable implicit return from a function with a result. */
    for (BlockId bb = 0; bb < nb; bb++) {
        const KirTerm *t = &b->blocks.items[bb].term;
        if (st.g.reach[bb] && t->kind == KT_RETURN && t->implicit && b->locals.items[0].type != TY_VOID) {
            Span s = b->closing_brace;
            uint32_t end = span_head_end(c, s.file, s.start, s.end);
            diag_report(c, SEV_ERROR, "missing-return", s.file, s.start, end, s.line, s.col,
                        "the end of the function is reachable without a `return`");
            break;
        }
    }
    /* Every `out` parameter must be initialized on every normal return path. */
    bool has_out = false;
    for (LocalId l = 0; l < nl; l++)
        has_out |= b->locals.items[l].is_out_param;
    if (has_out) {
        for (BlockId bb = 0; bb < nb; bb++) {
            const KirTerm *t = &b->blocks.items[bb].term;
            if (!st.g.reach[bb] || t->kind != KT_RETURN || t->is_err_ret)
                continue;
            /* Skip error-return blocks (fail / try propagation): they assign KR_ERR_ERR to _0. */
            bool is_err_ret = false;
            const KirBlock *blk = &b->blocks.items[bb];
            for (uint32_t si = blk->stmts.len; si-- > 0;) {
                const KirStmt *ks = &blk->stmts.items[si];
                if (ks->kind == KS_ASSIGN && ks->place.base_kind == KB_LOCAL && ks->place.base == 0
                    && ks->place.nproj == 0 && ks->rv.kind == KR_ERR_FAIL) {
                    is_err_ret = true;
                    break;
                }
            }
            if (is_err_ret)
                continue;
            st.report = false;
            da_load(&st, bb);
            transfer(&st, bb);
            for (LocalId l = 0; l < nl; l++) {
                if (!b->locals.items[l].is_out_param || st.uix[l] < 0)
                    continue;
                if (st.cur[st.uix[l]] & DA_UNSET) {
                    Span s = t->implicit ? b->closing_brace : t->span;
                    uint32_t end = span_head_end(c, s.file, s.start, s.end);
                    diag_report(c, SEV_ERROR, "uninitialized-out-param", s.file, s.start, end, s.line, s.col,
                                "`out` parameter `%s` may be uninitialized at return",
                                sym_text(&c->names, b->locals.items[l].name));
                }
            }
        }
    }
    for (BlockId bb = 0; bb < nb; bb++) {
        const KirTerm *t = &b->blocks.items[bb].term;
        if (st.g.reach[bb] && t->kind == KT_UNREACHABLE && t->implicit)
            diag_report(c, SEV_ERROR, "catch-handler-completes", t->span.file, t->span.start,
                        span_head_end(c, t->span.file, t->span.start, t->span.end), t->span.line,
                        t->span.col, "the end of this `catch` handler is reachable: it must end by "
                        "`return`, `fail`, `break`, `continue` or a call of a `never` function");
    }
    arena_release(&st.scratch);
}

/* ---- Dump ------------------------------------------------------------------- */

static void dump_const(Compiler *c, const ConstValue *v, TypeId t, FILE *out)
{
    switch (v->kind) {
    case CV_INT: {
        char buf[48];
        int n = 0;
        unsigned __int128 m = v->mag;
        do {
            buf[n++] = (char)('0' + (int)(m % 10));
            m /= 10;
        } while (m);
        if (v->neg)
            fputc('-', out);
        while (n)
            fputc(buf[--n], out);
        fprintf(out, "_%s", type_name(c, t));
        break;
    }
    case CV_FLOAT: fprintf(out, "%.17g_%s", v->f, type_name(c, t)); break;
    case CV_BOOL: fputs(v->mag ? "true" : "false", out); break;
    case CV_CHAR: fprintf(out, "char(U+%04X)", (unsigned)v->mag); break;
    case CV_STR: {
        fputc('"', out);
        const char *s = sym_text(&c->names, v->str);
        for (uint32_t i = 0; i < sym_len(&c->names, v->str); i++) {
            unsigned char ch = (unsigned char)s[i];
            if (ch == '"' || ch == '\\')
                fprintf(out, "\\%c", ch);
            else if (ch < 0x20 || ch >= 0x7F)
                fprintf(out, "\\x%02X", ch);
            else
                fputc(ch, out);
        }
        fputc('"', out);
        break;
    }
    default: fputs("<none>", out); break;
    }
}

static void dump_place(Compiler *c, const KirBody *b, const KirPlace *p, FILE *out)
{
    /* Projections print inside out: (*_1).0[_3] */
    for (uint32_t i = p->nproj; i-- > 0;)
        if (b->projs.items[p->first_proj + i].kind == KP_DEREF)
            fputs("(*", out);
    if (p->base_kind == KB_LOCAL)
        fprintf(out, "_%u", p->base);
    else
        fprintf(out, "@%s", sym_text(&c->names, c->prog->decls.items[p->base].name));
    for (uint32_t i = 0; i < p->nproj; i++) {
        const KirProj *pj = &b->projs.items[p->first_proj + i];
        switch (pj->kind) {
        case KP_FIELD: fprintf(out, ".f%u", pj->a); break;
        case KP_TUPLE: fprintf(out, ".%u", pj->a); break;
        case KP_INDEX: fprintf(out, "[_%u]", pj->a); break;
        case KP_DEREF: fputc(')', out); break;
        case KP_VARIANT_FIELD: fprintf(out, ".v%u.f%u", pj->a, pj->b); break;
        case KP_PAYLOAD: fprintf(out, ".v%u", pj->a); break;
        case KP_OPT_VALUE: fputs(".some", out); break;
        case KP_ERR_VALUE: fputs(".ok", out); break;
        case KP_ERR_ERROR: fputs(".err", out); break;
        case KP_LANE: fprintf(out, ".lane%u", pj->a); break;
        }
    }
}

static void dump_operand(Compiler *c, const KirBody *b, const KirOperand *o, FILE *out)
{
    switch (o->kind) {
    case KO_COPY: fputs("copy ", out); dump_place(c, b, &o->place, out); break;
    case KO_MOVE: fputs("move ", out); dump_place(c, b, &o->place, out); break;
    case KO_CONST: fputs("const ", out); dump_const(c, &b->consts.items[o->konst], o->type, out); break;
    case KO_FN: fprintf(out, "fn %s#%u", sym_text(&c->names, c->prog->decls.items[o->decl].name), o->inst); break;
    }
}

static void dump_operands(Compiler *c, const KirBody *b, uint32_t first, uint32_t n, FILE *out)
{
    for (uint32_t i = 0; i < n; i++) {
        if (i)
            fputs(", ", out);
        dump_operand(c, b, &b->operands.items[first + i], out);
    }
}

static const char *const binop_names[] = {
    [BOP_OR] = "Or", [BOP_AND] = "And", [BOP_EQ] = "Eq", [BOP_NE] = "Ne", [BOP_LT] = "Lt",
    [BOP_LE] = "Le", [BOP_GT] = "Gt", [BOP_GE] = "Ge", [BOP_BIT_OR] = "BitOr",
    [BOP_BIT_XOR] = "BitXor", [BOP_BIT_AND] = "BitAnd", [BOP_SHL] = "Shl", [BOP_SHR] = "Shr",
    [BOP_ADD] = "Add", [BOP_SUB] = "Sub", [BOP_ADD_WRAP] = "AddWrap", [BOP_SUB_WRAP] = "SubWrap",
    [BOP_MUL] = "Mul", [BOP_DIV] = "Div", [BOP_REM] = "Rem", [BOP_MUL_WRAP] = "MulWrap",
    [BOP_ROTATE_LEFT] = "RotateLeft", [BOP_ROTATE_RIGHT] = "RotateRight",
};

bool kir_rvalue_has_place(const KirRvalue *rv)
{
    return rv->kind == KR_REF || rv->kind == KR_SLICE || rv->kind == KR_DISCRIMINANT || rv->kind == KR_DYN
           || (rv->kind == KR_VIEW && rv->op == KV_OF_ARRAY);
}

static void dump_rvalue(Compiler *c, const KirBody *b, const KirRvalue *rv, FILE *out)
{
    static const char *const names[] = {
        [KR_USE] = "", [KR_BINARY] = "", [KR_UNARY] = "", [KR_CAST] = "Cast",
        [KR_AGGREGATE] = "Aggregate", [KR_OPT_SOME] = "Some", [KR_OPT_NULL] = "Null",
        [KR_OPT_IS_SOME] = "IsSome", [KR_ERR_OK] = "Ok", [KR_ERR_FAIL] = "Fail",
        [KR_ERR_IS_ERR] = "IsErr", [KR_TO_ERROR] = "ToError", [KR_LEN] = "Len", [KR_REF] = "", [KR_SLICE] = "Slice",
        [KR_DISCRIMINANT] = "Discriminant", [KR_CALL] = "Call", [KR_RANGE] = "Range",
        [KR_FN_VALUE] = "FnValue", [KR_DYN] = "Dyn", [KR_DYN_UPCAST] = "Upcast",
        [KR_DYN_CALL] = "DynCall", [KR_DYN_SLICE] = "UpcastSlice", [KR_BUF] = "",
        [KR_ATOMIC] = "Atomic", [KR_GPU_OP] = "GpuOp",
        [KR_VIEW] = "", [KR_LANES] = "", [KR_MANAGED] = "",
    };
    static const char *const lane_names[] = {
        [KL_BLEND] = "Blend", [KL_ALL] = "All", [KL_ANY] = "Any", [KL_BITMASK] = "Bitmask",
        [KL_LOAD] = "Load", [KL_STORE] = "Store", [KL_ZIP_LO] = "ZipLo", [KL_ZIP_HI] = "ZipHi",
        [KL_SQRT] = "Sqrt", [KL_ABS] = "Abs", [KL_FLOOR] = "Floor", [KL_MIN] = "Min", [KL_MAX] = "Max"
    };
    static const char *const view_names[] = {
        [KV_RESHAPE] = "Reshape", [KV_RESHAPE_COL] = "ReshapeColMajor", [KV_STRIDED] = "Strided",
        [KV_OF_ARRAY] = "ViewOfArray", [KV_OFFSET] = "ViewOffset", [KV_EXTENT] = "Extent",
        [KV_STRIDE] = "Stride", [KV_IS_CONTIGUOUS] = "IsContiguous", [KV_TRANSPOSE] = "Transpose",
        [KV_BLOCK] = "Block", [KV_LINE] = "Line", [KV_RECAST] = "ReadOnly",
    };
    static const char *const buf_names[] = {
        [KB_SCALAR_OFFSET] = "ScalarOffset", [KB_SCALAR_AT] = "ScalarAt",
        [KB_REALLOC] = "BufRealloc", [KB_SLICE] = "BufSlice", [KB_STR_BYTES] = "StrBytes",
        [KB_STR_FROM_BYTES] = "StrFromBytes", [KB_STR_CONCAT] = "StrConcat", [KB_STR_TAKE_BYTES] = "StrTakeBytes", [KB_FMT_STR] = "FmtStr",
        [KB_STR_PART] = "StrPart", [KB_RAW_SLICE] = "RawSlice", [KB_TO_ARRAY] = "ToArray",
    };
    switch (rv->kind) {
    case KR_USE:
        dump_operands(c, b, rv->first_op, rv->nops, out);
        if (rv->flags & KRF_RETAIN)
            fputs(" retained", out);
        return;
    case KR_BINARY:
        fputs(binop_names[rv->op], out);
        break;
    case KR_UNARY:
        fputs(rv->op == UOP_NEG ? "Neg" : rv->op == UOP_NOT ? "Not" : rv->op == UOP_BITNOT ? "BitNot"
              : rv->op == UOP_COUNT_ONES ? "CountOnes" : rv->op == UOP_LEADING_ZEROS ? "LeadingZeros"
              : rv->op == UOP_TRAILING_ZEROS ? "TrailingZeros" : "SwapBytes", out);
        break;
    case KR_REF:
        fputs(rv->flags & KRF_MUT ? "&mut " : "&", out);
        dump_place(c, b, &rv->place, out);
        return;
    case KR_BUF:
        fputs(buf_names[rv->op], out);
        break;
    case KR_VIEW:
        fputs(view_names[rv->op], out);
        break;
    case KR_LANES:
        fputs(lane_names[rv->op], out);
        break;
    case KR_MANAGED: {
        static const char *const managed_names[] = {
            [KM_NEW] = "New", [KM_REF_DYN] = "RefDyn", [KM_RETYPE] = "Retype", [KM_RAW_PEEK] = "RawPeek",
        };
        fputs(managed_names[rv->op], out);
        break;
    }
    default:
        fputs(names[rv->kind], out);
        break;
    }
    if (rv->kind == KR_AGGREGATE && type_kind(c, rv->type) == TY_ENUM)
        fprintf(out, "[v%u]", rv->op);
    if (rv->kind == KR_AGGREGATE && type_kind(c, rv->type) == TY_UNION)
        fprintf(out, "[f%u]", rv->op);
    fputc('(', out);
    if (kir_rvalue_has_place(rv) && rv->kind != KR_REF) {
        dump_place(c, b, &rv->place, out);
        if (rv->nops)
            fputs(", ", out);
    }
    dump_operands(c, b, rv->first_op, rv->nops, out);
    fputc(')', out);
    if (rv->kind == KR_CAST || rv->kind == KR_AGGREGATE || rv->kind == KR_OPT_NULL
        || rv->kind == KR_ERR_OK || rv->kind == KR_ERR_FAIL)
        fprintf(out, " as %s", type_name(c, rv->type));
    if (rv->kind >= KR_DYN)
        fprintf(out, " #%u", rv->aux);
    if (rv->flags & KRF_CHECKED)
        fputs(" checked", out);
    if (rv->kind == KR_RANGE && (rv->flags & KRF_INCLUSIVE))
        fputs(" inclusive", out);
    if (rv->flags & KRF_TOTAL)
        fputs(" total", out);
}

void kir_dump(Compiler *c, const KirBody *b, FILE *out)
{
    const Decl *d = &c->prog->decls.items[b->fn];
    fprintf(out, "fn %s#%u", b->fn ? sym_text(&c->names, d->name) : "compare", b->inst);
    fputc('(', out);
    for (uint32_t i = 1; i <= b->nparams; i++)
        fprintf(out, "%s_%u: %s", i > 1 ? ", " : "", i, type_name(c, b->locals.items[i].type));
    fprintf(out, ") -> %s {\n", type_name(c, b->locals.items[0].type));
    for (LocalId l = b->nparams + 1; l < b->locals.len; l++) {
        const KirLocal *lc = &b->locals.items[l];
        fprintf(out, "    let _%u: %s;", l, type_name(c, lc->type));
        if (lc->name)
            fprintf(out, " // %s", sym_text(&c->names, lc->name));
        fputc('\n', out);
    }
    for (BlockId bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        fprintf(out, "    bb%u: {\n", bb);
        for (uint32_t i = 0; i < blk->stmts.len; i++) {
            const KirStmt *s = &blk->stmts.items[i];
            fputs("        ", out);
            switch (s->kind) {
            case KS_ASSIGN:
                dump_place(c, b, &s->place, out);
                fputs(" = ", out);
                dump_rvalue(c, b, &s->rv, out);
                break;
            case KS_CHECK_BOUNDS:
                fputs("check_bounds(", out);
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            case KS_CHECK_SOME:
                fputs("check_some(", out);
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            case KS_KPRINT: {
                ConstValue f = { .kind = CV_STR, .str = s->format };
                fputs("kprint(", out);
                dump_const(c, &f, TY_STR, out);
                if (s->nops)
                    fputs(", ", out);
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            }
            case KS_PANIC:
                if (s->format)
                    fprintf(out, "panic[%s](", sym_text(&c->names, s->format));
                else
                    fputs("panic(", out);
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            case KS_STORAGE_DEAD:
                fprintf(out, "StorageDead(_%u)", s->local);
                break;
            case KS_DROP:
                fprintf(out, "drop#%u(", s->aux);
                dump_place(c, b, &s->place, out);
                if (s->local)
                    fprintf(out, ") if _%u", s->local);
                else
                    fputc(')', out);
                break;
            case KS_FORMAT:
                fprintf(out, "format#%u(", s->aux);
                dump_place(c, b, &s->place, out);
                fputs(", ", out);
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            case KS_RUNTIME:
                fprintf(out, "%s(", sym_text(&c->names, s->format));
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            case KS_ONCE:
                fprintf(out, "once(%s)", sym_text(&c->names, decl_get(c, s->aux)->name));
                break;
            case KS_TRACE:
                fputs("trace(", out);
                dump_place(c, b, &s->place, out);
                if (s->nops)
                    fputs(", ", out);
                dump_operands(c, b, s->first_op, s->nops, out);
                fputc(')', out);
                break;
            }
            fprintf(out, ";  // %u:%u\n", s->span.line, s->span.col);
        }
        const KirTerm *t = &blk->term;
        fputs("        ", out);
        switch (t->kind) {
        case KT_NONE: fputs("<unterminated>", out); break;
        case KT_GOTO: fprintf(out, "goto bb%u", t->target); break;
        case KT_BRANCH:
            fputs("if ", out);
            dump_operands(c, b, t->first_op, t->nops, out);
            fprintf(out, " goto bb%u else bb%u", t->target, t->other);
            break;
        case KT_SWITCH:
            fputs("switch ", out);
            dump_operands(c, b, t->first_op, t->nops, out);
            fputs(" [", out);
            for (uint32_t i = 0; i < t->cases.len; i++) {
                dump_const(c, &t->cases.items[i].value, b->operands.items[t->first_op].type, out);
                fprintf(out, " => bb%u, ", t->cases.items[i].target);
            }
            fprintf(out, "_ => bb%u]", t->other);
            break;
        case KT_RETURN: fputs(t->implicit ? "return (implicit)" : "return", out); break;
        case KT_UNREACHABLE: fputs(t->implicit ? "unreachable (end of catch handler)" : "unreachable", out); break;
        }
        fputs(";\n    }\n", out);
    }
    fputs("}\n", out);
}

/* Lists own their elements, maps own their table and tasks are opaque.
 * Other struct values are traced through their declared fields. */
KirTraceContainer kir_trace_container(Compiler *c, TypeId t)
{
    if (type_kind(c, t) != TY_STRUCT)
        return KTRACE_VALUE;
    DeclId dd = type_decl(c, t);
    const Decl *d = decl_get(c, dd);
    DeclId gd = d->generic;
    if (!gd)
        return KTRACE_VALUE;
    if (gd == c->prog->list_decl && d->count >= 2 && type_kind(c, decl_field(c, dd, 0)->type) == TY_BUF)
        return KTRACE_LIST;
    if (gd == c->prog->map_decl && d->count == 1 && type_kind(c, decl_field(c, dd, 0)->type) == TY_BUF)
        return KTRACE_MAP;
    if (gd == c->prog->task_decl)
        return KTRACE_TASK;
    return KTRACE_VALUE;
}

/* Whether the parts of a value of type t hold `shared` handles: those
 * of a `List`'s elements, a `Map`'s table, and the fields'. */
static bool trace_type(KirTraceQuery *q, TypeId t)
{
    uint32_t id = 0;
    u32map_get(&q->kp->drop_by_type, t, &id);
    return kir_trace_needed(q, id);
}

static bool trace_parts(KirTraceQuery *q, TypeId t)
{
    Compiler *c = q->c;
    switch (kir_trace_container(c, t)) {
    case KTRACE_LIST: case KTRACE_MAP:
        return trace_type(q, type_elem(c, decl_field(c, type_decl(c, t), 0)->type));
    case KTRACE_TASK:
        return false;
    default:
        break;
    }
    switch (type_kind(c, t)) {
    case TY_ONCE_FN: case TY_SHARED:
        return true;
    case TY_STRUCT: {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        for (uint32_t i = 0; i < d->count; i++)
            if (trace_type(q, decl_field(c, dd, i)->type))
                return true;
        return false;
    }
    case TY_PAYLOAD: {
        Variant *var = decl_variant(c, (DeclId)type_get(c, t)->a, (uint32_t)type_get(c, t)->n);
        for (uint32_t i = 0; i < var->field_count; i++)
            if (trace_type(q, c->prog->fields.items[var->first_field + i].type))
                return true;
        return false;
    }
    case TY_ENUM: {
        DeclId dd = type_decl(c, t);
        const Decl *d = decl_get(c, dd);
        for (uint32_t v = 0; v < d->count; v++) {
            Variant *var = decl_variant(c, dd, v);
            for (uint32_t i = 0; var->payload && i < var->field_count; i++)
                if (trace_type(q, c->prog->fields.items[var->first_field + i].type))
                    return true;
        }
        return false;
    }
    case TY_ARRAY: case TY_OPTIONAL:
        return trace_type(q, type_elem(c, t));
    case TY_TUPLE: {
        uint32_t n = type_list_len(c, t);
        for (uint32_t i = 0; i < n; i++)
            if (trace_type(q, type_list(c, t)[i]))
                return true;
        return false;
    }
    case TY_ERRUNION:
        return trace_type(q, type_elem(c, t)) || trace_type(q, type_err(c, t));
    default:
        return false;
    }
}

/* Whether a value of drop glue id's type holds `shared` handles: then it
 * has glue that visits them (ksh_<h>), with which the leak report finds
 * the objects that `once let`s reach (test contract 2.5). Memoized; an
 * answer that depended on a type still being asked about (a type holding
 * itself through a `List`) is not kept unless it is yes. */
bool kir_trace_needed(KirTraceQuery *q, uint32_t id)
{
    if (!id)
        return false;
    if (!q->state) {
        q->state = arena_alloc(&q->c->arena, q->kp->drops.len + 1);
        memset(q->state, 0, q->kp->drops.len + 1);
    }
    if (q->state[id] == 3) {
        q->recursive = true;
        return false;
    }
    if (q->state[id])
        return q->state[id] == 1;
    bool taint = q->recursive;
    q->recursive = false;
    q->state[id] = 3;
    TypeId t = type_underlying(q->c, q->kp->drops.items[id].type);
    if (type_opt_niche(q->c, t)) t = type_underlying(q->c, type_elem(q->c, t));
    bool need = trace_parts(q, t);
    q->state[id] = need ? 1 : q->recursive ? 0 : 2;
    q->recursive |= taint;
    return need;
}

/* ---- Inter-procedural workgroup uniformity analysis on KIR (12.5) ---------- */

static inline uint32_t ku_words(uint32_t nbits) { return (nbits + 63) / 64; }

static inline void ku_bs_set(uint64_t *bs, uint32_t bit)
{
    bs[bit >> 6] |= UINT64_C(1) << (bit & 63);
}

static inline void ku_bs_clr(uint64_t *bs, uint32_t bit)
{
    bs[bit >> 6] &= ~(UINT64_C(1) << (bit & 63));
}

static inline bool ku_bs_test(const uint64_t *bs, uint32_t bit)
{
    return (bs[bit >> 6] >> (bit & 63)) & 1;
}

static inline bool ku_bs_or(uint64_t *dst, const uint64_t *src, uint32_t w)
{
    bool ch = false;
    for (uint32_t i = 0; i < w; i++) {
        uint64_t v = dst[i] | src[i];
        if (v != dst[i]) {
            dst[i] = v;
            ch = true;
        }
    }
    return ch;
}

static inline bool ku_bs_nonzero(const uint64_t *bs, uint32_t w)
{
    for (uint32_t i = 0; i < w; i++)
        if (bs[i])
            return true;
    return false;
}

static uint32_t ku_popcount64(uint64_t x)
{
    x -= (x >> 1) & UINT64_C(0x5555555555555555);
    x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
    return (uint32_t)((((x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f)) * UINT64_C(0x0101010101010101)) >> 56);
}

static bool ku_is_wg_gpu_op(uint16_t op)
{
    return op == KG_WORKGROUP_SUM || op == KG_WORKGROUP_MAX || op == KG_WORKGROUP_MIN;
}

static bool ku_is_tile_gpu_op(uint16_t op)
{
    return (op >= KG_TILE_ZERO && op <= KG_TILE_CAST_F16) || op == KG_SUBGROUP_BARRIER;
}

static bool ku_is_lane_varying_gpu_op(uint16_t op)
{
    return op == KG_SG_LANE || op == KG_SUBGROUP_PREFIX_COUNT ||
           op == KG_WG_LOCAL_ID_X || op == KG_WG_LOCAL_ID_Y || op == KG_WG_LOCAL_ID_Z ||
           op == KG_WG_LOCAL_INDEX;
}

static bool ku_is_uniform_gpu_op(uint16_t op)
{
    return op == KG_WG_ID_X || op == KG_WG_ID_Y || op == KG_WG_ID_Z ||
           op == KG_WG_SIZE_X || op == KG_WG_SIZE_Y || op == KG_WG_SIZE_Z ||
           op == KG_SG_SIZE || op == KG_WG_SUBGROUP_COUNT;
}

static bool ku_is_geom_gpu_op(uint16_t op)
{
    return op >= KG_WG_ID_X && op <= KG_TILE_CAST_F16;
}

static bool ku_body_uses_wg_geometry(const KirBody *b)
{
    for (uint32_t bb = 0; bb < b->blocks.len; bb++) {
        const KirBlock *blk = &b->blocks.items[bb];
        for (uint32_t k = 0; k < blk->stmts.len; k++) {
            const KirStmt *st = &blk->stmts.items[k];
            if (st->kind == KS_ASSIGN && st->rv.kind == KR_GPU_OP && ku_is_geom_gpu_op(st->rv.op))
                return true;
        }
    }
    return false;
}

static bool ku_is_grid_param_type(Compiler *c, TypeId t)
{
    if (t == TY_I64 || t == TY_USIZE || t == TY_U32)
        return true;
    if (type_kind(c, t) == TY_TUPLE) {
        uint32_t n = type_list_len(c, t);
        if (n == 2 || n == 3) {
            const TypeId *fs = type_list(c, t);
            for (uint32_t i = 0; i < n; i++)
                if (fs[i] != TY_I64 && fs[i] != TY_USIZE && fs[i] != TY_U32)
                    return false;
            return true;
        }
    }
    return false;
}

/* A device kernel entry point returns void, has at least one slice/buffer
 * parameter, and takes a trailing grid-coordinate parameter. Scalar-only
 * helpers (no slice parameter) are checked via their call summaries. */
static bool ku_is_kernel_entry(Compiler *c, const KirBody *b)
{
    if (!b->fn || b->closure || b->nparams < 2 || b->explicit_geometry)
        return false;
    const Decl *dp = decl_get(c, b->fn);
    if (dp->owner || type_fn_ret(c, dp->type) != TY_VOID)
        return false;
    if (!ku_is_grid_param_type(c, b->locals.items[b->nparams].type))
        return false;
    for (uint32_t p = 1; p < b->nparams; p++) {
        TypeId pt = type_underlying(c, b->locals.items[p].type);
        if (type_kind(c, pt) == TY_SLICE)
            return true;
    }
    return false;
}

/* Compute reachability from block 0 and immediate post-dominators ipdom[0..N-1]
 * with virtual EXIT node N (every KT_RETURN / KT_UNREACHABLE block exits to N). */
static void ku_compute_pdom(const KirBody *b, Arena *a, bool **out_reach, uint32_t **out_ipdom)
{
    uint32_t N = b->blocks.len;
    uint32_t EXIT = N;
    uint32_t M = N + 1;
    uint32_t bw = ku_words(M);

    bool *reach = arena_alloc(a, N ? N : 1);
    memset(reach, 0, N ? N : 1);
    uint32_t *ipdom = arena_alloc(a, (N + 1) * sizeof *ipdom);
    for (uint32_t i = 0; i <= N; i++)
        ipdom[i] = EXIT;

    if (!N) {
        *out_reach = reach;
        *out_ipdom = ipdom;
        return;
    }

    /* BFS reachability from entry block 0. */
    uint32_t *q = arena_alloc(a, N * sizeof *q);
    uint32_t qh = 0, qt = 0;
    reach[0] = true;
    q[qt++] = 0;
    while (qh < qt) {
        uint32_t bb = q[qh++];
        const KirTerm *t = &b->blocks.items[bb].term;
        if (t->kind == KT_GOTO) {
            if (t->target < N && !reach[t->target]) { reach[t->target] = true; q[qt++] = t->target; }
        } else if (t->kind == KT_BRANCH) {
            if (t->target < N && !reach[t->target]) { reach[t->target] = true; q[qt++] = t->target; }
            if (t->other < N && !reach[t->other]) { reach[t->other] = true; q[qt++] = t->other; }
        } else if (t->kind == KT_SWITCH) {
            for (uint32_t i = 0; i < t->cases.len; i++) {
                uint32_t s = t->cases.items[i].target;
                if (s < N && !reach[s]) { reach[s] = true; q[qt++] = s; }
            }
            if (t->other < N && !reach[t->other]) { reach[t->other] = true; q[qt++] = t->other; }
        }
    }

    /* Iterative post-dominator bitsets: pdom[EXIT] = {EXIT}, others = ALL. */
    uint64_t *pdom = arena_alloc(a, (size_t)M * bw * sizeof *pdom);
    uint64_t *tmp = arena_alloc(a, bw * sizeof *tmp);
    uint64_t last_mask = (M & 63) ? ((UINT64_C(1) << (M & 63)) - 1) : ~UINT64_C(0);
    for (uint32_t bb = 0; bb < N; bb++) {
        uint64_t *row = pdom + (size_t)bb * bw;
        for (uint32_t k = 0; k < bw; k++)
            row[k] = (k + 1 == bw) ? last_mask : ~UINT64_C(0);
    }
    memset(pdom + (size_t)EXIT * bw, 0, bw * sizeof *pdom);
    ku_bs_set(pdom + (size_t)EXIT * bw, EXIT);

    for (;;) {
        bool changed = false;
        for (uint32_t bb = N; bb-- > 0;) {
            if (!reach[bb])
                continue;
            const KirTerm *t = &b->blocks.items[bb].term;
            for (uint32_t k = 0; k < bw; k++)
                tmp[k] = (k + 1 == bw) ? last_mask : ~UINT64_C(0);
            bool any_succ = false;
            if (t->kind == KT_GOTO && t->target < N) {
                const uint64_t *srow = pdom + (size_t)t->target * bw;
                for (uint32_t k = 0; k < bw; k++) tmp[k] &= srow[k];
                any_succ = true;
            } else if (t->kind == KT_BRANCH) {
                uint32_t ss[2] = { t->target, t->other };
                for (uint32_t j = 0; j < 2; j++) {
                    if (ss[j] < N) {
                        const uint64_t *srow = pdom + (size_t)ss[j] * bw;
                        for (uint32_t k = 0; k < bw; k++) tmp[k] &= srow[k];
                        any_succ = true;
                    }
                }
            } else if (t->kind == KT_SWITCH) {
                for (uint32_t j = 0; j < t->cases.len; j++) {
                    uint32_t s = t->cases.items[j].target;
                    if (s < N) {
                        const uint64_t *srow = pdom + (size_t)s * bw;
                        for (uint32_t k = 0; k < bw; k++) tmp[k] &= srow[k];
                        any_succ = true;
                    }
                }
                if (t->other < N) {
                    const uint64_t *srow = pdom + (size_t)t->other * bw;
                    for (uint32_t k = 0; k < bw; k++) tmp[k] &= srow[k];
                    any_succ = true;
                }
            } else {
                const uint64_t *erow = pdom + (size_t)EXIT * bw;
                for (uint32_t k = 0; k < bw; k++) tmp[k] &= erow[k];
                any_succ = true;
            }
            if (!any_succ)
                continue;
            ku_bs_set(tmp, bb);
            uint64_t *row = pdom + (size_t)bb * bw;
            for (uint32_t k = 0; k < bw; k++) {
                if (row[k] != tmp[k]) {
                    row[k] = tmp[k];
                    changed = true;
                }
            }
        }
        if (!changed)
            break;
    }

    uint32_t *pc = arena_alloc(a, M * sizeof *pc);
    for (uint32_t i = 0; i < M; i++) {
        uint32_t cnt = 0;
        const uint64_t *row = pdom + (size_t)i * bw;
        for (uint32_t k = 0; k < bw; k++)
            cnt += ku_popcount64(row[k]);
        pc[i] = cnt;
    }

    for (uint32_t bb = 0; bb < N; bb++) {
        if (!reach[bb])
            continue;
        const uint64_t *row = pdom + (size_t)bb * bw;
        if (!ku_bs_test(row, EXIT)) {
            ipdom[bb] = EXIT;
            continue;
        }
        uint32_t best = EXIT, best_pc = 0;
        for (uint32_t d = 0; d < M; d++) {
            if (d != bb && ku_bs_test(row, d) && pc[d] > best_pc) {
                best = d;
                best_pc = pc[d];
            }
        }
        ipdom[bb] = best;
    }

    *out_reach = reach;
    *out_ipdom = ipdom;
}

typedef struct KuFnSum {
    const KirBody *b;
    uint32_t w;             /* words per bitset: ku_words(b->nparams + 2); bit nparams+1 = lane-varying */
    bool has_wg;
    bool has_tile;
    bool *reach;
    uint32_t *ipdom;
    uint32_t *pred_off;     /* [N + 1]: CSR predecessor list for reachable blocks */
    uint32_t *preds;
    InstId *bound_fns;      /* [b->nparams + 1] or NULL: bound closure/fn InstIds for callback params */
    uint64_t *req_uniform;  /* [w]: bit 0 = internal div, bit p = param p must be workgroup-uniform */
    uint64_t *req_sg_uniform; /* [w]: bit p = param p must be subgroup-uniform */
    uint64_t *ret_taint;    /* [w]: taint of return value _0 */
    uint64_t *ret_elem_taint; /* [w]: element-contents taint of slice/view return value _0 */
    uint64_t **param_out;   /* [b->nparams + 1]: for writable param p, taint written through p */
} KuFnSum;

typedef struct KuState {
    Compiler *c;
    Arena *scratch;
    Vec(KuFnSum) sums;
    int32_t *inst_to_sum;
    uint32_t ninsts;
    bool added_spec;
} KuState;

static bool ku_is_writable_param(Compiler *c, const KirBody *b, uint32_t p)
{
    if (p == 0 || p > b->nparams || p >= b->locals.len)
        return false;
    const KirLocal *loc = &b->locals.items[p];
    return loc->by_pointer || type_grants_mut(c, loc->type);
}

/* Build CSR predecessor lists over reachable blocks for flow-sensitive IN joins. */
static void ku_build_preds(const KirBody *b, Arena *a, const bool *reach,
                           uint32_t **out_off, uint32_t **out_preds)
{
    uint32_t N = b->blocks.len;
    uint32_t *cnt = arena_alloc(a, (N + 1) * sizeof *cnt);
    memset(cnt, 0, (N + 1) * sizeof *cnt);
    for (uint32_t bb = 0; bb < N; bb++) {
        if (!reach[bb])
            continue;
        const KirTerm *t = &b->blocks.items[bb].term;
        if (t->kind == KT_GOTO) {
            if (t->target < N) cnt[t->target]++;
        } else if (t->kind == KT_BRANCH) {
            if (t->target < N) cnt[t->target]++;
            if (t->other < N) cnt[t->other]++;
        } else if (t->kind == KT_SWITCH) {
            for (uint32_t i = 0; i < t->cases.len; i++)
                if (t->cases.items[i].target < N) cnt[t->cases.items[i].target]++;
            if (t->other < N) cnt[t->other]++;
        }
    }
    uint32_t *off = arena_alloc(a, (N + 1) * sizeof *off);
    uint32_t total = 0;
    for (uint32_t i = 0; i < N; i++) {
        off[i] = total;
        total += cnt[i];
    }
    off[N] = total;
    uint32_t *preds = arena_alloc(a, (total ? total : 1) * sizeof *preds);
    uint32_t *cur = arena_alloc(a, (N + 1) * sizeof *cur);
    memcpy(cur, off, (N + 1) * sizeof *cur);
    for (uint32_t bb = 0; bb < N; bb++) {
        if (!reach[bb])
            continue;
        const KirTerm *t = &b->blocks.items[bb].term;
        if (t->kind == KT_GOTO) {
            if (t->target < N) preds[cur[t->target]++] = bb;
        } else if (t->kind == KT_BRANCH) {
            if (t->target < N) preds[cur[t->target]++] = bb;
            if (t->other < N) preds[cur[t->other]++] = bb;
        } else if (t->kind == KT_SWITCH) {
            for (uint32_t i = 0; i < t->cases.len; i++)
                if (t->cases.items[i].target < N) preds[cur[t->cases.items[i].target]++] = bb;
            if (t->other < N) preds[cur[t->other]++] = bb;
        }
    }
    *out_off = off;
    *out_preds = preds;
}

static int32_t ku_get_or_add_spec(KuState *st, int32_t base_si, const InstId *bound_fns)
{
    const KuFnSum *base = &st->sums.items[base_si];
    uint32_t np = base->b->nparams;
    bool any_bound = false;
    if (bound_fns) {
        for (uint32_t p = 1; p <= np; p++)
            if (bound_fns[p]) { any_bound = true; break; }
    }
    if (!any_bound)
        return base_si;
    for (uint32_t i = 0; i < st->sums.len; i++) {
        const KuFnSum *cand = &st->sums.items[i];
        if (cand->b != base->b || !cand->bound_fns)
            continue;
        if (!memcmp(cand->bound_fns + 1, bound_fns + 1, np * sizeof *bound_fns))
            return (int32_t)i;
    }
    if (st->sums.len >= 2048)
        return base_si;
    KuFnSum S = { 0 };
    S.b = base->b;
    S.w = base->w;
    S.has_wg = base->has_wg;
    S.has_tile = base->has_tile;
    S.reach = base->reach;
    S.ipdom = base->ipdom;
    S.pred_off = base->pred_off;
    S.preds = base->preds;
    S.bound_fns = arena_alloc(st->scratch, (np + 1) * sizeof *S.bound_fns);
    memcpy(S.bound_fns, bound_fns, (np + 1) * sizeof *S.bound_fns);
    S.req_uniform = arena_alloc(st->scratch, S.w * sizeof *S.req_uniform);
    memset(S.req_uniform, 0, S.w * sizeof *S.req_uniform);
    S.req_sg_uniform = arena_alloc(st->scratch, S.w * sizeof *S.req_sg_uniform);
    memset(S.req_sg_uniform, 0, S.w * sizeof *S.req_sg_uniform);
    S.ret_taint = arena_alloc(st->scratch, S.w * sizeof *S.ret_taint);
    memset(S.ret_taint, 0, S.w * sizeof *S.ret_taint);
    S.ret_elem_taint = arena_alloc(st->scratch, S.w * sizeof *S.ret_elem_taint);
    memset(S.ret_elem_taint, 0, S.w * sizeof *S.ret_elem_taint);
    S.param_out = arena_alloc(st->scratch, (np + 1) * sizeof *S.param_out);
    memset(S.param_out, 0, (np + 1) * sizeof *S.param_out);
    for (uint32_t p = 1; p <= np && p < S.b->locals.len; p++) {
        if (ku_is_writable_param(st->c, S.b, p)) {
            S.param_out[p] = arena_alloc(st->scratch, S.w * sizeof *S.param_out[p]);
            memset(S.param_out[p], 0, S.w * sizeof *S.param_out[p]);
        }
    }
    vec_push(st->scratch, &st->sums, S);
    st->added_spec = true;
    return (int32_t)(st->sums.len - 1);
}

#define KU_MULTI_TARGET UINT32_MAX

static void ku_merge_target(uint32_t *slot, uint32_t val, bool *changed)
{
    if (!val)
        return;
    if (*slot == 0) {
        *slot = val;
        *changed = true;
    } else if (*slot != val && *slot != KU_MULTI_TARGET) {
        *slot = KU_MULTI_TARGET;
        *changed = true;
    }
}

static bool ku_is_slice_like(Compiler *c, TypeId t)
{
    TypeKind k = type_kind(c, type_underlying(c, t));
    return k == TY_SLICE || k == TY_VIEW;
}

static void ku_place_taint_mode(Compiler *c, uint64_t *dst, const KirBody *b, const KirPlace *pl,
                                const uint64_t *taint, uint32_t L, uint32_t w, bool include_elems)
{
    if (pl->base_kind == KB_LOCAL && pl->base < L) {
        ku_bs_or(dst, taint + (size_t)pl->base * w, w);
        /* Indexed/projected reads through a slice or view depend on its
         * pointed-to element contents (`taint + (L + base) * w`). When a bare
         * slice/view escapes into a reference, aggregate, or closure capture
         * (`include_elems == true`), include element contents conservatively. */
        if ((pl->nproj > 0 || include_elems) && ku_is_slice_like(c, b->locals.items[pl->base].type))
            ku_bs_or(dst, taint + (size_t)(L + pl->base) * w, w);
    }
    for (uint32_t i = 0; i < pl->nproj; i++) {
        const KirProj *pr = &b->projs.items[pl->first_proj + i];
        if (pr->kind == KP_INDEX && pr->a < L)
            ku_bs_or(dst, taint + (size_t)pr->a * w, w);
    }
}

static void ku_place_taint(Compiler *c, uint64_t *dst, const KirBody *b, const KirPlace *pl,
                           const uint64_t *taint, uint32_t L, uint32_t w)
{
    ku_place_taint_mode(c, dst, b, pl, taint, L, w, false);
}

static void ku_place_taint_full(Compiler *c, uint64_t *dst, const KirBody *b, const KirPlace *pl,
                                const uint64_t *taint, uint32_t L, uint32_t w)
{
    ku_place_taint_mode(c, dst, b, pl, taint, L, w, true);
}

static void ku_op_taint(Compiler *c, uint64_t *dst, const KirBody *b, const KirOperand *op,
                        const uint64_t *taint, uint32_t L, uint32_t w)
{
    if (op->kind == KO_COPY || op->kind == KO_MOVE)
        ku_place_taint_mode(c, dst, b, &op->place, taint, L, w, false);
}

static void ku_op_taint_full(Compiler *c, uint64_t *dst, const KirBody *b, const KirOperand *op,
                             const uint64_t *taint, uint32_t L, uint32_t w)
{
    if (op->kind == KO_COPY || op->kind == KO_MOVE)
        ku_place_taint_mode(c, dst, b, &op->place, taint, L, w, true);
}

static void ku_report(Compiler *c, Span sp, const char *msg)
{
    diag_report(c, SEV_ERROR, "non-uniform-workgroup-op", sp.file,
                sp.start, sp.end, sp.line, sp.col, "%s", msg);
}

/* Flow-sensitive analysis of one kernel body (or callback specialization).
 * Uses per-block IN/OUT taint environments with kill semantics on whole-local
 * overwrites, CFG post-dominators for control dependence, and dynamic callback
 * specialization for `fn(...)` parameters. */
static bool ku_analyze_body(KuState *st, Arena *body_tmp, uint32_t si, bool summarize)
{
    Compiler *c = st->c;
    const KirBody *b = st->sums.items[si].b;
    uint32_t N = b->blocks.len;
    uint32_t L = b->locals.len;
    uint32_t w = st->sums.items[si].w;
    if (!N)
        return false;

    size_t env_words = (size_t)(2 * L + 1) * w;
    uint64_t *entry_taint = arena_alloc(body_tmp, env_words * sizeof *entry_taint);
    memset(entry_taint, 0, env_words * sizeof *entry_taint);
    uint64_t *out_taint = arena_alloc(body_tmp, (size_t)N * env_words * sizeof *out_taint);
    memset(out_taint, 0, (size_t)N * env_words * sizeof *out_taint);
    uint64_t *cur = arena_alloc(body_tmp, env_words * sizeof *cur);
    uint64_t *block_div = arena_alloc(body_tmp, (size_t)N * w * sizeof *block_div);
    memset(block_div, 0, (size_t)N * w * sizeof *block_div);
    LocalId *ref_target = arena_alloc(body_tmp, (L + 1) * sizeof *ref_target);
    memset(ref_target, 0, (L + 1) * sizeof *ref_target);
    bool *ref_whole = arena_alloc(body_tmp, L + 1);
    memset(ref_whole, 0, L + 1);
    InstId *fn_target = arena_alloc(body_tmp, (L + 1) * sizeof *fn_target);
    memset(fn_target, 0, (L + 1) * sizeof *fn_target);
    uint64_t *req_acc = arena_alloc(body_tmp, w * sizeof *req_acc);
    memset(req_acc, 0, w * sizeof *req_acc);
    uint64_t *req_sg_acc = arena_alloc(body_tmp, w * sizeof *req_sg_acc);
    memset(req_sg_acc, 0, w * sizeof *req_sg_acc);
    uint32_t lane_bit = b->nparams + 1;
    uint64_t *tmp = arena_alloc(body_tmp, w * sizeof *tmp);
    uint64_t *tmp2 = arena_alloc(body_tmp, w * sizeof *tmp2);
    uint64_t *out_t = arena_alloc(body_tmp, w * sizeof *out_t);
    uint64_t *ret_et = arena_alloc(body_tmp, w * sizeof *ret_et);

    for (uint32_t l = 1; l <= b->nparams && l < L; l++) {
        if (ku_is_writable_param(c, b, l)) {
            ref_target[l] = l;
            ref_whole[l] = b->locals.items[l].by_pointer;
        }
        if (st->sums.items[si].bound_fns && st->sums.items[si].bound_fns[l])
            fn_target[l] = st->sums.items[si].bound_fns[l];
        if (summarize) {
            ku_bs_set(entry_taint + (size_t)l * w, l);
            if (ku_is_slice_like(c, b->locals.items[l].type))
                ku_bs_set(entry_taint + (size_t)(L + l) * w, b->nparams + 1 + l);
        }
    }
    if (!summarize && ku_is_kernel_entry(c, b)) {
        ku_bs_set(entry_taint + (size_t)b->nparams * w, 0);
        ku_bs_set(entry_taint + (size_t)b->nparams * w, lane_bit);
    }

    bool wg_discovered = false;

    for (int phase = 0; phase < 2; phase++) {
        bool report = (phase == 1);
        if (report && summarize)
            break;
        for (;;) {
            bool changed = false;
            const bool *reach = st->sums.items[si].reach;
            const uint32_t *ipdom = st->sums.items[si].ipdom;
            const uint32_t *pred_off = st->sums.items[si].pred_off;
            const uint32_t *preds = st->sums.items[si].preds;

            for (uint32_t bb = 0; bb < N; bb++) {
                if (!reach[bb])
                    continue;
                if (bb == 0) {
                    memcpy(cur, entry_taint, env_words * sizeof *cur);
                } else {
                    memset(cur, 0, env_words * sizeof *cur);
                }
                for (uint32_t pi = pred_off[bb]; pi < pred_off[bb + 1]; pi++) {
                    uint32_t pbb = preds[pi];
                    ku_bs_or(cur, out_taint + (size_t)pbb * env_words, (uint32_t)env_words);
                }

                const KirBlock *blk = &b->blocks.items[bb];
                const uint64_t *bdiv = block_div + (size_t)bb * w;

                for (uint32_t k = 0; k < blk->stmts.len; k++) {
                    const KirStmt *st_i = &blk->stmts.items[k];
                    if (st_i->kind == KS_BARRIER) {
                        if (summarize) {
                            ku_bs_or(req_acc, bdiv, w);
                        } else if (report && ku_bs_test(bdiv, 0)) {
                            ku_report(c, st_i->span,
                                      "workgroup barrier or reduction must execute in uniform workgroup control flow");
                        }
                        continue;
                    }
                    if (st_i->kind != KS_ASSIGN)
                        continue;

                    const KirRvalue *rv = &st_i->rv;
                    memset(tmp, 0, w * sizeof *tmp);
                    memset(ret_et, 0, w * sizeof *ret_et);
                    bool has_ret_et = false;

                    switch ((KirRvalueKind)rv->kind) {
                    case KR_USE:
                    case KR_BINARY:
                    case KR_UNARY:
                    case KR_OPT_IS_SOME:
                    case KR_ERR_IS_ERR:
                    case KR_TO_ERROR:
                    case KR_LEN:
                        for (uint32_t oi = 0; oi < rv->nops; oi++)
                            ku_op_taint(c, tmp, b, &b->operands.items[rv->first_op + oi], cur, L, w);
                        if (rv->kind == KR_USE && rv->nops == 1 &&
                            st_i->place.base_kind == KB_LOCAL && st_i->place.nproj == 0 && st_i->place.base < L) {
                            const KirOperand *src = &b->operands.items[rv->first_op];
                            if ((src->kind == KO_COPY || src->kind == KO_MOVE) &&
                                src->place.base_kind == KB_LOCAL && src->place.nproj == 0 && src->place.base < L) {
                                if (ref_target[src->place.base]) {
                                    LocalId dst_l = st_i->place.base;
                                    LocalId prev = ref_target[dst_l];
                                    ku_merge_target(&ref_target[dst_l], ref_target[src->place.base], &changed);
                                    bool nw = (ref_target[dst_l] != KU_MULTI_TARGET) &&
                                        (prev == 0 ? ref_whole[src->place.base] : (ref_whole[dst_l] && ref_whole[src->place.base]));
                                    if (ref_whole[dst_l] != nw) { ref_whole[dst_l] = nw; changed = true; }
                                }
                                if (fn_target[src->place.base])
                                    ku_merge_target(&fn_target[st_i->place.base], fn_target[src->place.base], &changed);
                            }
                        }
                        break;
                    case KR_CAST:
                    case KR_AGGREGATE:
                    case KR_OPT_SOME:
                    case KR_ERR_OK:
                    case KR_ERR_FAIL:
                    case KR_RANGE:
                    case KR_LANES:
                        /* Wrapping or embedding a slice/view into a struct, tuple,
                         * array, enum, optional, or closure environment must carry
                         * its element-contents taint conservatively. */
                        for (uint32_t oi = 0; oi < rv->nops; oi++)
                            ku_op_taint_full(c, tmp, b, &b->operands.items[rv->first_op + oi], cur, L, w);
                        break;
                    case KR_OPT_NULL:
                        break;
                    case KR_FN_VALUE:
                        for (uint32_t oi = 1; oi < rv->nops; oi++)
                            ku_op_taint_full(c, tmp, b, &b->operands.items[rv->first_op + oi], cur, L, w);
                        if (rv->nops >= 1 && st_i->place.base_kind == KB_LOCAL &&
                            st_i->place.nproj == 0 && st_i->place.base < L) {
                            const KirOperand *fop = &b->operands.items[rv->first_op];
                            if (fop->kind == KO_FN && fop->inst)
                                ku_merge_target(&fn_target[st_i->place.base], fop->inst, &changed);
                        }
                        break;
                    case KR_REF:
                    case KR_SLICE:
                    case KR_DISCRIMINANT:
                    case KR_VIEW:
                        if (rv->kind == KR_REF)
                            ku_place_taint_full(c, tmp, b, &rv->place, cur, L, w);
                        else if (!(rv->kind == KR_SLICE && rv->place.base_kind == KB_LOCAL &&
                                   rv->place.nproj == 0 && rv->place.base < L &&
                                   b->locals.items[rv->place.base].is_workgroup))
                            ku_place_taint(c, tmp, b, &rv->place, cur, L, w);
                        for (uint32_t oi = 0; oi < rv->nops; oi++)
                            ku_op_taint(c, tmp, b, &b->operands.items[rv->first_op + oi], cur, L, w);
                        if ((rv->kind == KR_REF || rv->kind == KR_SLICE || rv->kind == KR_VIEW) &&
                            st_i->place.base_kind == KB_LOCAL && st_i->place.nproj == 0 && st_i->place.base < L &&
                            rv->place.base_kind == KB_LOCAL && rv->place.base < L) {
                            LocalId base = rv->place.base;
                            LocalId tgt = ref_target[base] ? ref_target[base] : base;
                            bool whole = (rv->kind == KR_REF) && (tgt != KU_MULTI_TARGET) &&
                                ((rv->place.nproj == 0 && !ref_target[base]) ||
                                 (rv->place.nproj == 1 &&
                                  b->projs.items[rv->place.first_proj].kind == KP_DEREF &&
                                  ref_whole[base]));
                            LocalId dst_l = st_i->place.base;
                            LocalId prev = ref_target[dst_l];
                            ku_merge_target(&ref_target[dst_l], tgt, &changed);
                            bool nw = (ref_target[dst_l] != KU_MULTI_TARGET) &&
                                (prev == 0 ? whole : (ref_whole[dst_l] && whole));
                            if (ref_whole[dst_l] != nw) { ref_whole[dst_l] = nw; changed = true; }
                        }
                        break;
                    case KR_GPU_OP:
                        if (ku_is_wg_gpu_op(rv->op)) {
                            if (summarize) {
                                ku_bs_or(req_acc, bdiv, w);
                            } else if (report && ku_bs_test(bdiv, 0)) {
                                ku_report(c, st_i->span,
                                          "workgroup barrier or reduction must execute in uniform workgroup control flow");
                            }
                        } else if (ku_is_tile_gpu_op(rv->op)) {
                            if (summarize) {
                                ku_bs_or(req_sg_acc, bdiv, w);
                                for (uint32_t oi = 0; oi < rv->nops; oi++) {
                                    memset(tmp2, 0, w * sizeof *tmp2);
                                    ku_op_taint(c, tmp2, b, &b->operands.items[rv->first_op + oi], cur, L, w);
                                    ku_bs_or(req_sg_acc, tmp2, w);
                                }
                            } else if (report) {
                                if (ku_bs_test(bdiv, lane_bit)) {
                                    ku_report(c, st_i->span,
                                              "cooperative tile operation must execute in subgroup-uniform control flow");
                                } else {
                                    for (uint32_t oi = 0; oi < rv->nops; oi++) {
                                        memset(tmp2, 0, w * sizeof *tmp2);
                                        ku_op_taint(c, tmp2, b, &b->operands.items[rv->first_op + oi], cur, L, w);
                                        if (ku_bs_test(tmp2, lane_bit)) {
                                            ku_report(c, st_i->span,
                                                      "cooperative tile operation operands must be subgroup-uniform");
                                            break;
                                        }
                                    }
                                }
                            }
                            ku_bs_set(tmp, 0);
                        } else if (!ku_is_uniform_gpu_op(rv->op)) {
                            ku_bs_set(tmp, 0);
                            if (ku_is_lane_varying_gpu_op(rv->op))
                                ku_bs_set(tmp, lane_bit);
                            if (rv->op == KG_SUBGROUP_BROADCAST && rv->nops >= 2)
                                ku_op_taint(c, tmp, b, &b->operands.items[rv->first_op + 1], cur, L, w);
                        }
                        break;
                    case KR_CALL: {
                        if (!rv->nops)
                            break;
                        const KirOperand *callee = &b->operands.items[rv->first_op];
                        if (callee->kind == KO_FN && callee->decl) {
                            uint16_t attrs = decl_get(c, callee->decl)->attrs;
                            if (attrs & (DA_KERNEL_WG | DA_KERNEL_SG)) {
                                bool wg = (attrs & DA_KERNEL_WG) != 0;
                                if (summarize)
                                    ku_bs_or(wg ? req_acc : req_sg_acc, bdiv, w);
                                else if (report && ku_bs_test(bdiv, wg ? 0 : lane_bit))
                                    ku_report(c, st_i->span, "external collective call must be uniform");
                            }
                        }
                        uint32_t nargs = rv->nops - 1;
                        uint64_t *arg_t = nargs ? arena_alloc(body_tmp, (size_t)nargs * w * sizeof *arg_t) : NULL;
                        uint64_t *arg_et = nargs ? arena_alloc(body_tmp, (size_t)nargs * w * sizeof *arg_et) : NULL;
                        memset(tmp2, 0, w * sizeof *tmp2);
                        for (uint32_t a = 0; a < nargs; a++) {
                            const KirOperand *aop = &b->operands.items[rv->first_op + 1 + a];
                            uint64_t *at = arg_t + (size_t)a * w;
                            uint64_t *aet = arg_et + (size_t)a * w;
                            memset(at, 0, w * sizeof *at);
                            memset(aet, 0, w * sizeof *aet);
                            ku_op_taint(c, at, b, aop, cur, L, w);
                            memcpy(aet, at, w * sizeof *aet);
                            if ((aop->kind == KO_COPY || aop->kind == KO_MOVE) &&
                                aop->place.base_kind == KB_LOCAL && aop->place.nproj == 0 &&
                                aop->place.base < L && ku_is_slice_like(c, b->locals.items[aop->place.base].type)) {
                                ku_bs_or(aet, cur + (size_t)(L + aop->place.base) * w, w);
                            }
                            ku_bs_or(tmp2, aet, w);
                        }
                        InstId callee_inst = 0;
                        if (callee->kind == KO_FN) {
                            callee_inst = callee->inst;
                        } else if ((callee->kind == KO_COPY || callee->kind == KO_MOVE) &&
                                   callee->place.base_kind == KB_LOCAL && callee->place.base < L &&
                                   fn_target[callee->place.base] != KU_MULTI_TARGET) {
                            callee_inst = fn_target[callee->place.base];
                        }
                        int32_t base_csi = (callee_inst && callee_inst < st->ninsts) ? st->inst_to_sum[callee_inst] : -1;
                        int32_t csi = base_csi;
                        if (base_csi >= 0 && (uint32_t)base_csi < st->sums.len) {
                            const KirBody *cb = st->sums.items[base_csi].b;
                            uint32_t arg_off = cb->closure ? 1 : 0;
                            InstId *bf = NULL;
                            for (uint32_t a = 0; a < nargs && a + 1 + arg_off <= cb->nparams; a++) {
                                const KirOperand *aop = &b->operands.items[rv->first_op + 1 + a];
                                if ((aop->kind == KO_COPY || aop->kind == KO_MOVE) &&
                                    aop->place.base_kind == KB_LOCAL && aop->place.base < L &&
                                    fn_target[aop->place.base] && fn_target[aop->place.base] != KU_MULTI_TARGET) {
                                    if (!bf) {
                                        bf = arena_alloc(body_tmp, (cb->nparams + 1) * sizeof *bf);
                                        memset(bf, 0, (cb->nparams + 1) * sizeof *bf);
                                    }
                                    bf[a + 1 + arg_off] = fn_target[aop->place.base];
                                }
                            }
                            if (bf)
                                csi = ku_get_or_add_spec(st, base_csi, bf);
                        }
                        if (csi >= 0 && (uint32_t)csi < st->sums.len) {
                            const KuFnSum *C = &st->sums.items[csi];
                            uint32_t arg_off = C->b->closure ? 1 : 0;
                            uint64_t *env_t = NULL;
                            if (arg_off) {
                                env_t = arena_alloc(body_tmp, w * sizeof *env_t);
                                memset(env_t, 0, w * sizeof *env_t);
                                ku_op_taint(c, env_t, b, callee, cur, L, w);
                            }
                            if (C->has_wg) {
                                if (!st->sums.items[si].has_wg) {
                                    st->sums.items[si].has_wg = true;
                                    wg_discovered = true;
                                }
                                if (summarize) {
                                    ku_bs_or(req_acc, bdiv, w);
                                    if (C->bound_fns && ku_bs_test(C->req_uniform, 0))
                                        ku_bs_set(req_acc, 0);
                                    if (arg_off && ku_bs_test(C->req_uniform, 1))
                                        ku_bs_or(req_acc, env_t, w);
                                    for (uint32_t a = 0; a < nargs && a + 1 + arg_off <= C->b->nparams; a++) {
                                        uint32_t cp = a + 1 + arg_off;
                                        if (ku_bs_test(C->req_uniform, cp))
                                            ku_bs_or(req_acc, arg_t + (size_t)a * w, w);
                                        if (ku_bs_test(C->req_uniform, C->b->nparams + 1 + cp))
                                            ku_bs_or(req_acc, arg_et + (size_t)a * w, w);
                                    }
                                } else if (report) {
                                    const char *cname = C->b->fn ? sym_text(&c->names, decl_get(c, C->b->fn)->name) : "<fn>";
                                    if (ku_bs_test(bdiv, 0)) {
                                        char msg[256];
                                        snprintf(msg, sizeof msg,
                                                 "call to kernel function `%s` containing a workgroup collective must be in uniform workgroup control flow",
                                                 cname);
                                        ku_report(c, st_i->span, msg);
                                    } else if (C->bound_fns && ku_bs_test(C->req_uniform, 0)) {
                                        char msg[256];
                                        snprintf(msg, sizeof msg,
                                                 "callback passed to kernel function `%s` executes a workgroup collective in non-uniform control flow",
                                                 cname);
                                        ku_report(c, st_i->span, msg);
                                    } else if (arg_off && ku_bs_test(C->req_uniform, 1) && ku_bs_test(env_t, 0)) {
                                        ku_report(c, st_i->span,
                                                  "closure capture used in workgroup collective control flow must be workgroup-uniform");
                                    } else {
                                        for (uint32_t a = 0; a < nargs && a + 1 + arg_off <= C->b->nparams; a++) {
                                            uint32_t cp = a + 1 + arg_off;
                                            if ((ku_bs_test(C->req_uniform, cp) && ku_bs_test(arg_t + (size_t)a * w, 0)) ||
                                                (ku_bs_test(C->req_uniform, C->b->nparams + 1 + cp) && ku_bs_test(arg_et + (size_t)a * w, 0))) {
                                                char msg[256];
                                                snprintf(msg, sizeof msg,
                                                         "argument %u to kernel function `%s` must be workgroup-uniform",
                                                         a + 1, cname);
                                                ku_report(c, st_i->span, msg);
                                            }
                                        }
                                    }
                                }
                            }
                            if (C->has_tile) {
                                if (!st->sums.items[si].has_tile) {
                                    st->sums.items[si].has_tile = true;
                                    wg_discovered = true;
                                }
                                if (summarize) {
                                    ku_bs_or(req_sg_acc, bdiv, w);
                                    if (C->bound_fns && ku_bs_test(C->req_sg_uniform, C->b->nparams + 1))
                                        ku_bs_set(req_sg_acc, lane_bit);
                                    if (arg_off && ku_bs_test(C->req_sg_uniform, 1))
                                        ku_bs_or(req_sg_acc, env_t, w);
                                    for (uint32_t a = 0; a < nargs && a + 1 + arg_off <= C->b->nparams; a++) {
                                        uint32_t cp = a + 1 + arg_off;
                                        if (ku_bs_test(C->req_sg_uniform, cp))
                                            ku_bs_or(req_sg_acc, arg_t + (size_t)a * w, w);
                                        if (ku_bs_test(C->req_sg_uniform, C->b->nparams + 1 + cp))
                                            ku_bs_or(req_sg_acc, arg_et + (size_t)a * w, w);
                                    }
                                } else if (report) {
                                    const char *cname = C->b->fn ? sym_text(&c->names, decl_get(c, C->b->fn)->name) : "<fn>";
                                    if (ku_bs_test(bdiv, lane_bit)) {
                                        char msg[256];
                                        snprintf(msg, sizeof msg,
                                                 "call to kernel function `%s` containing a cooperative tile operation must be in subgroup-uniform control flow",
                                                 cname);
                                        ku_report(c, st_i->span, msg);
                                    } else if (C->bound_fns && ku_bs_test(C->req_sg_uniform, C->b->nparams + 1)) {
                                        char msg[256];
                                        snprintf(msg, sizeof msg,
                                                 "callback passed to kernel function `%s` executes a cooperative tile operation in non-uniform subgroup control flow",
                                                 cname);
                                        ku_report(c, st_i->span, msg);
                                    } else if (arg_off && ku_bs_test(C->req_sg_uniform, 1) && ku_bs_test(env_t, lane_bit)) {
                                        ku_report(c, st_i->span,
                                                  "closure capture used in cooperative tile control flow must be subgroup-uniform");
                                    } else {
                                        for (uint32_t a = 0; a < nargs && a + 1 + arg_off <= C->b->nparams; a++) {
                                            uint32_t cp = a + 1 + arg_off;
                                            if ((ku_bs_test(C->req_sg_uniform, cp) && ku_bs_test(arg_t + (size_t)a * w, lane_bit)) ||
                                                (ku_bs_test(C->req_sg_uniform, C->b->nparams + 1 + cp) && ku_bs_test(arg_et + (size_t)a * w, lane_bit))) {
                                                char msg[256];
                                                snprintf(msg, sizeof msg,
                                                         "argument %u to kernel function `%s` must be subgroup-uniform",
                                                         a + 1, cname);
                                                ku_report(c, st_i->span, msg);
                                            }
                                        }
                                    }
                                }
                            }
                            /* Propagate callee writes through writable parameters (`mut` & mutable slices/views).
                             * Bit `p` of C->param_out[p] indicates whether the callee may preserve the
                             * incoming value of param `p`. When cleared and the caller passed a whole
                             * local reference, this is a definite overwrite (strong update / kill). */
                            for (uint32_t a = 0; a < nargs && a + 1 + arg_off <= C->b->nparams; a++) {
                                uint32_t p = a + 1 + arg_off;
                                if (!C->param_out[p])
                                    continue;
                                const KirOperand *aop = &b->operands.items[rv->first_op + 1 + a];
                                if ((aop->kind != KO_COPY && aop->kind != KO_MOVE) ||
                                    aop->place.base_kind != KB_LOCAL || aop->place.base >= L)
                                    continue;
                                LocalId abase = aop->place.base;
                                LocalId rt = ref_target[abase];
                                if (rt == KU_MULTI_TARGET)
                                    continue;
                                LocalId tgt = rt ? rt : abase;
                                const uint64_t *om = C->param_out[p];
                                bool preserves_input = ku_bs_test(om, p);
                                bool can_kill = !preserves_input && C->b->locals.items[p].by_pointer && ref_whole[abase];
                                memcpy(out_t, bdiv, w * sizeof *out_t);
                                if (ku_bs_test(om, 0))
                                    ku_bs_set(out_t, 0);
                                if (ku_bs_test(om, C->b->nparams + 1))
                                    ku_bs_set(out_t, lane_bit);
                                if (arg_off && ku_bs_test(om, 1))
                                    ku_bs_or(out_t, env_t, w);
                                for (uint32_t j = 0; j < nargs && j + 1 + arg_off <= C->b->nparams; j++) {
                                    uint32_t cp = j + 1 + arg_off;
                                    if (ku_bs_test(om, cp))
                                        ku_bs_or(out_t, arg_t + (size_t)j * w, w);
                                    if (ku_bs_test(om, C->b->nparams + 1 + cp))
                                        ku_bs_or(out_t, arg_et + (size_t)j * w, w);
                                }
                                bool slice_out = !C->b->locals.items[p].by_pointer &&
                                    ku_is_slice_like(c, b->locals.items[tgt].type);
                                uint64_t *dst_t = cur + (size_t)(slice_out ? (L + tgt) : tgt) * w;
                                if (can_kill) {
                                    memcpy(dst_t, out_t, w * sizeof *out_t);
                                } else {
                                    ku_bs_or(dst_t, out_t, w);
                                    ku_bs_or(dst_t, (slice_out ? arg_et : arg_t) + (size_t)a * w, w);
                                }
                            }
                            /* Return value taint from callee summary. */
                            if (ku_bs_test(C->ret_taint, 0))
                                ku_bs_set(tmp, 0);
                            if (ku_bs_test(C->ret_taint, C->b->nparams + 1))
                                ku_bs_set(tmp, lane_bit);
                            if (arg_off && ku_bs_test(C->ret_taint, 1))
                                ku_bs_or(tmp, env_t, w);
                            for (uint32_t j = 0; j < nargs && j + 1 + arg_off <= C->b->nparams; j++) {
                                uint32_t cp = j + 1 + arg_off;
                                if (ku_bs_test(C->ret_taint, cp))
                                    ku_bs_or(tmp, arg_t + (size_t)j * w, w);
                                if (ku_bs_test(C->ret_taint, C->b->nparams + 1 + cp))
                                    ku_bs_or(tmp, arg_et + (size_t)j * w, w);
                            }
                            if (C->b->locals.len > 0 && ku_is_slice_like(c, C->b->locals.items[0].type)) {
                                has_ret_et = true;
                                memcpy(ret_et, tmp, w * sizeof *ret_et);
                                if (ku_bs_test(C->ret_elem_taint, 0))
                                    ku_bs_set(ret_et, 0);
                                if (ku_bs_test(C->ret_elem_taint, C->b->nparams + 1))
                                    ku_bs_set(ret_et, lane_bit);
                                if (arg_off && ku_bs_test(C->ret_elem_taint, 1))
                                    ku_bs_or(ret_et, env_t, w);
                                for (uint32_t j = 0; j < nargs && j + 1 + arg_off <= C->b->nparams; j++) {
                                    uint32_t cp = j + 1 + arg_off;
                                    if (ku_bs_test(C->ret_elem_taint, cp))
                                        ku_bs_or(ret_et, arg_t + (size_t)j * w, w);
                                    if (ku_bs_test(C->ret_elem_taint, C->b->nparams + 1 + cp))
                                        ku_bs_or(ret_et, arg_et + (size_t)j * w, w);
                                }
                            }
                        } else {
                            /* Bodyless call (std/math, unknown indirect fn, etc.).
                             * Unknown indirect calls may read lane-varying state. */
                            ku_op_taint_full(c, tmp, b, callee, cur, L, w);
                            ku_bs_or(tmp, tmp2, w);
                            if (callee->kind != KO_FN || (callee->decl && (decl_get(c, callee->decl)->attrs & DA_EXTERN) &&
                                    decl_is_kernel(c, callee->decl) &&
                                    type_kind(c, rv->type) != TY_TILE)) {
                                ku_bs_set(tmp, 0);
                                ku_bs_set(tmp, lane_bit);
                            }
                            for (uint32_t a = 0; a < nargs; a++) {
                                const KirOperand *aop = &b->operands.items[rv->first_op + 1 + a];
                                if ((aop->kind == KO_COPY || aop->kind == KO_MOVE) &&
                                    aop->place.base_kind == KB_LOCAL && aop->place.base < L &&
                                    ref_target[aop->place.base] && ref_target[aop->place.base] != KU_MULTI_TARGET) {
                                    LocalId rt = ref_target[aop->place.base];
                                    bool slice_out = ku_is_slice_like(c, b->locals.items[rt].type);
                                    uint64_t *dst_t = cur + (size_t)(slice_out ? (L + rt) : rt) * w;
                                    ku_bs_or(dst_t, tmp, w);
                                    ku_bs_or(dst_t, bdiv, w);
                                }
                            }
                        }
                        break;
                    }
                    default:
                        /* Conservatively treat any unhandled rvalue kind as lane-varying. */
                        ku_bs_set(tmp, 0);
                        ku_bs_set(tmp, lane_bit);
                        break;
                    }

                    /* Include destination index taints and enclosing control dependence. */
                    for (uint32_t pi = 0; pi < st_i->place.nproj; pi++) {
                        const KirProj *pr = &b->projs.items[st_i->place.first_proj + pi];
                        if (pr->kind == KP_INDEX && pr->a < L)
                            ku_bs_or(tmp, cur + (size_t)pr->a * w, w);
                    }
                    ku_bs_or(tmp, bdiv, w);

                    if (st_i->place.base_kind == KB_LOCAL && st_i->place.base < L) {
                        LocalId base = st_i->place.base;
                        bool has_single_rt = ref_target[base] != 0 && ref_target[base] != KU_MULTI_TARGET;
                        bool whole_deref = st_i->place.nproj == 1 &&
                            b->projs.items[st_i->place.first_proj].kind == KP_DEREF &&
                            ref_whole[base] && has_single_rt;
                        if (st_i->place.nproj == 0) {
                            /* Complete overwrite of a local: kill previous taint. */
                            memcpy(cur + (size_t)base * w, tmp, w * sizeof *tmp);
                            if (ku_is_slice_like(c, b->locals.items[base].type)) {
                                uint64_t *edst = cur + (size_t)(L + base) * w;
                                if (has_ret_et) {
                                    memcpy(edst, ret_et, w * sizeof *tmp);
                                    ku_bs_or(edst, tmp, w);
                                } else if (rv->kind == KR_USE && rv->nops >= 1 &&
                                    (b->operands.items[rv->first_op].kind == KO_COPY || b->operands.items[rv->first_op].kind == KO_MOVE) &&
                                    b->operands.items[rv->first_op].place.base_kind == KB_LOCAL &&
                                    b->operands.items[rv->first_op].place.nproj == 0 &&
                                    b->operands.items[rv->first_op].place.base < L &&
                                    ku_is_slice_like(c, b->locals.items[b->operands.items[rv->first_op].place.base].type)) {
                                    memcpy(edst, cur + (size_t)(L + b->operands.items[rv->first_op].place.base) * w, w * sizeof *tmp);
                                } else if ((rv->kind == KR_SLICE || (rv->kind == KR_VIEW && rv->op == KV_OF_ARRAY)) &&
                                           rv->place.base_kind == KB_LOCAL && rv->place.base < L) {
                                    size_t src_off = ku_is_slice_like(c, b->locals.items[rv->place.base].type)
                                                   ? (size_t)(L + rv->place.base) : (size_t)rv->place.base;
                                    memcpy(edst, cur + src_off * w, w * sizeof *tmp);
                                } else if (rv->kind == KR_VIEW && rv->nops >= 1 &&
                                           (b->operands.items[rv->first_op].kind == KO_COPY || b->operands.items[rv->first_op].kind == KO_MOVE) &&
                                           b->operands.items[rv->first_op].place.base_kind == KB_LOCAL &&
                                           b->operands.items[rv->first_op].place.nproj == 0 &&
                                           b->operands.items[rv->first_op].place.base < L &&
                                           ku_is_slice_like(c, b->locals.items[b->operands.items[rv->first_op].place.base].type)) {
                                    memcpy(edst, cur + (size_t)(L + b->operands.items[rv->first_op].place.base) * w, w * sizeof *tmp);
                                    ku_bs_or(edst, tmp, w);
                                } else {
                                    memcpy(edst, tmp, w * sizeof *tmp);
                                }
                            }
                        } else if (whole_deref) {
                            /* Complete overwrite through a whole `mut` reference: kill target taint. */
                            LocalId tgt = ref_target[base];
                            memcpy(cur + (size_t)tgt * w, tmp, w * sizeof *tmp);
                            if (ku_is_slice_like(c, b->locals.items[tgt].type)) {
                                uint64_t *edst = cur + (size_t)(L + tgt) * w;
                                if (has_ret_et) {
                                    memcpy(edst, ret_et, w * sizeof *tmp);
                                    ku_bs_or(edst, tmp, w);
                                } else if (rv->kind == KR_USE && rv->nops >= 1 &&
                                    (b->operands.items[rv->first_op].kind == KO_COPY || b->operands.items[rv->first_op].kind == KO_MOVE) &&
                                    b->operands.items[rv->first_op].place.base_kind == KB_LOCAL &&
                                    b->operands.items[rv->first_op].place.nproj == 0 &&
                                    b->operands.items[rv->first_op].place.base < L &&
                                    ku_is_slice_like(c, b->locals.items[b->operands.items[rv->first_op].place.base].type)) {
                                    memcpy(edst, cur + (size_t)(L + b->operands.items[rv->first_op].place.base) * w, w * sizeof *tmp);
                                } else {
                                    memcpy(edst, tmp, w * sizeof *tmp);
                                }
                            }
                        } else if (ku_is_slice_like(c, b->locals.items[base].type)) {
                            /* Indexed write through a slice/view updates its pointed-to
                             * element contents without tainting its `{ptr, len}` descriptor. */
                            ku_bs_or(cur + (size_t)(L + base) * w, tmp, w);
                            if (has_single_rt && ref_target[base] != base &&
                                ku_is_slice_like(c, b->locals.items[ref_target[base]].type))
                                ku_bs_or(cur + (size_t)(L + ref_target[base]) * w, tmp, w);
                        } else {
                            /* Partial / indexed / indirect write: weak update. */
                            ku_bs_or(cur + (size_t)base * w, tmp, w);
                            if (has_single_rt && ref_target[base] != base)
                                ku_bs_or(cur + (size_t)ref_target[base] * w, tmp, w);
                        }
                    }
                }

                if (!report) {
                    uint64_t *bout = out_taint + (size_t)bb * env_words;
                    if (memcmp(bout, cur, env_words * sizeof *cur) != 0) {
                        memcpy(bout, cur, env_words * sizeof *cur);
                        changed = true;
                    }
                    const KirTerm *t = &blk->term;
                    if ((t->kind == KT_BRANCH || t->kind == KT_SWITCH) && t->nops >= 1) {
                        memset(tmp, 0, w * sizeof *tmp);
                        ku_op_taint(c, tmp, b, &b->operands.items[t->first_op], cur, L, w);
                        ku_bs_or(tmp, bdiv, w);
                        if (ku_bs_nonzero(tmp, w)) {
                            uint32_t stop = ipdom[bb];
                            if (t->kind == KT_BRANCH) {
                                uint32_t ss[2] = { t->target, t->other };
                                for (uint32_t j = 0; j < 2; j++) {
                                    uint32_t cur_b = ss[j];
                                    for (uint32_t step = 0; cur_b < N && cur_b != stop && step < N; step++) {
                                        changed |= ku_bs_or(block_div + (size_t)cur_b * w, tmp, w);
                                        cur_b = ipdom[cur_b];
                                    }
                                }
                            } else {
                                for (uint32_t j = 0; j <= t->cases.len; j++) {
                                    uint32_t cur_b = j < t->cases.len ? t->cases.items[j].target : t->other;
                                    for (uint32_t step = 0; cur_b < N && cur_b != stop && step < N; step++) {
                                        changed |= ku_bs_or(block_div + (size_t)cur_b * w, tmp, w);
                                        cur_b = ipdom[cur_b];
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (report || !changed)
                break;
        }
    }

    for (uint32_t bb = 0; bb < N; bb++) {
        const uint64_t *bdiv = block_div + (size_t)bb * w;
        bool sg_u;
        if (!summarize) {
            sg_u = !ku_bs_test(bdiv, lane_bit);
        } else {
            sg_u = true;
            for (uint32_t wi = 0; wi < w; wi++) {
                if (bdiv[wi]) { sg_u = false; break; }
            }
        }
        ((KirBlock *)&b->blocks.items[bb])->sg_uniform = sg_u;
    }

    if (!summarize)
        return false;

    KuFnSum *S = &st->sums.items[si];
    bool sum_changed = wg_discovered;
    for (uint32_t bb = 0; bb < N; bb++) {
        if (!S->reach[bb] || b->blocks.items[bb].term.kind != KT_RETURN)
            continue;
        const uint64_t *bout = out_taint + (size_t)bb * env_words;
        if (L > 0) {
            sum_changed |= ku_bs_or(S->ret_taint, bout, w);
            if (ku_is_slice_like(c, b->locals.items[0].type))
                sum_changed |= ku_bs_or(S->ret_elem_taint, bout + (size_t)L * w, w);
        }
        for (uint32_t p = 1; p <= b->nparams && p < L; p++) {
            if (!S->param_out[p])
                continue;
            bool slice_p = !b->locals.items[p].by_pointer && ku_is_slice_like(c, b->locals.items[p].type);
            memcpy(tmp, bout + (size_t)(slice_p ? (L + p) : p) * w, w * sizeof *tmp);
            /* Non-by_pointer writable params (mutable slices/views) always preserve input. */
            if (!b->locals.items[p].by_pointer)
                ku_bs_set(tmp, p);
            sum_changed |= ku_bs_or(S->param_out[p], tmp, w);
        }
    }
    if (S->has_wg) {
        if (!S->bound_fns) {
            ku_bs_clr(req_acc, 0);
            ku_bs_clr(req_acc, lane_bit);
        }
        sum_changed |= ku_bs_or(S->req_uniform, req_acc, w);
    }
    if (S->has_tile) {
        if (!S->bound_fns) {
            ku_bs_clr(req_sg_acc, 0);
            ku_bs_clr(req_sg_acc, lane_bit);
        }
        sum_changed |= ku_bs_or(S->req_sg_uniform, req_sg_acc, w);
    }
    return sum_changed;
}

void kir_check_uniformity(Compiler *c, KirProgram *kp)
{
    if (!kp || !kp->bodies.len)
        return;

    Arena scratch = { 0 };
    uint32_t ninsts = kp->instances.len + 1;
    int32_t *inst_to_sum = arena_alloc(&scratch, ninsts * sizeof *inst_to_sum);
    for (uint32_t i = 0; i < ninsts; i++)
        inst_to_sum[i] = -1;

    KuState st = {
        .c = c,
        .scratch = &scratch,
        .inst_to_sum = inst_to_sum,
        .ninsts = ninsts,
    };

    for (uint32_t i = 0; i < kp->bodies.len; i++) {
        const KirBody *b = kp->bodies.items[i];
        if (!b || !b->fn || !decl_is_kernel(c, b->fn))
            continue;
        KuFnSum S = { 0 };
        S.b = b;
        S.w = ku_words(2 * b->nparams + 2);
        S.req_uniform = arena_alloc(&scratch, S.w * sizeof *S.req_uniform);
        memset(S.req_uniform, 0, S.w * sizeof *S.req_uniform);
        S.req_sg_uniform = arena_alloc(&scratch, S.w * sizeof *S.req_sg_uniform);
        memset(S.req_sg_uniform, 0, S.w * sizeof *S.req_sg_uniform);
        S.ret_taint = arena_alloc(&scratch, S.w * sizeof *S.ret_taint);
        memset(S.ret_taint, 0, S.w * sizeof *S.ret_taint);
        S.ret_elem_taint = arena_alloc(&scratch, S.w * sizeof *S.ret_elem_taint);
        memset(S.ret_elem_taint, 0, S.w * sizeof *S.ret_elem_taint);
        S.param_out = arena_alloc(&scratch, (b->nparams + 1) * sizeof *S.param_out);
        memset(S.param_out, 0, (b->nparams + 1) * sizeof *S.param_out);
        for (uint32_t p = 1; p <= b->nparams && p < b->locals.len; p++) {
            if (ku_is_writable_param(c, b, p)) {
                S.param_out[p] = arena_alloc(&scratch, S.w * sizeof *S.param_out[p]);
                memset(S.param_out[p], 0, S.w * sizeof *S.param_out[p]);
            }
        }
        ku_compute_pdom(b, &scratch, &S.reach, &S.ipdom);
        ku_build_preds(b, &scratch, S.reach, &S.pred_off, &S.preds);
        /* Direct workgroup collectives and cooperative tile ops in reachable blocks. */
        for (uint32_t bb = 0; bb < b->blocks.len; bb++) {
            if (!S.reach[bb])
                continue;
            const KirBlock *blk = &b->blocks.items[bb];
            for (uint32_t k = 0; k < blk->stmts.len; k++) {
                const KirStmt *st_i = &blk->stmts.items[k];
                if (st_i->kind == KS_ASSIGN && st_i->rv.kind == KR_CALL && st_i->rv.nops) {
                    const KirOperand *op = &b->operands.items[st_i->rv.first_op];
                    if (op->kind == KO_FN && op->decl) {
                        uint16_t attrs = decl_get(c, op->decl)->attrs;
                        if (attrs & DA_KERNEL_WG) S.has_wg = true;
                        if (attrs & DA_KERNEL_SG) S.has_tile = true;
                    }
                }
                if (st_i->kind == KS_BARRIER ||
                    (st_i->kind == KS_ASSIGN && st_i->rv.kind == KR_GPU_OP && ku_is_wg_gpu_op(st_i->rv.op)))
                    S.has_wg = true;
                if (st_i->kind == KS_ASSIGN && st_i->rv.kind == KR_GPU_OP && ku_is_tile_gpu_op(st_i->rv.op))
                    S.has_tile = true;
            }
        }
        uint32_t idx = st.sums.len;
        vec_push(&scratch, &st.sums, S);
        if (b->inst < ninsts)
            inst_to_sum[b->inst] = (int32_t)idx;
    }

    if (!st.sums.len) {
        arena_release(&scratch);
        return;
    }

    /* 0. Compute `explicit_geometry` transitively once on every kernel KirBody
     *    so the checker, Metal emitter, and PTX emitter agree identically even
     *    when geometry or tile operations are extracted into helpers. */
    for (uint32_t i = 0; i < st.sums.len; i++) {
        KirBody *mb = (KirBody *)st.sums.items[i].b;
        mb->explicit_geometry = ku_body_uses_wg_geometry(mb);
    }
    for (bool gchanged = true; gchanged;) {
        gchanged = false;
        for (uint32_t i = 0; i < st.sums.len; i++) {
            KirBody *mb = (KirBody *)st.sums.items[i].b;
            if (mb->explicit_geometry)
                continue;
            for (uint32_t bb = 0; bb < mb->blocks.len && !mb->explicit_geometry; bb++) {
                const KirBlock *blk = &mb->blocks.items[bb];
                for (uint32_t k = 0; k < blk->stmts.len; k++) {
                    const KirStmt *st_i = &blk->stmts.items[k];
                    if (st_i->kind != KS_ASSIGN)
                        continue;
                    if (st_i->rv.kind == KR_CALL && st_i->rv.nops >= 1) {
                        const KirOperand *cal = &mb->operands.items[st_i->rv.first_op];
                        if (cal->kind == KO_FN && cal->inst < ninsts && inst_to_sum[cal->inst] >= 0) {
                            if (st.sums.items[inst_to_sum[cal->inst]].b->explicit_geometry) {
                                mb->explicit_geometry = true;
                                gchanged = true;
                                break;
                            }
                        }
                    } else if (st_i->rv.kind == KR_FN_VALUE && st_i->rv.nops >= 1) {
                        const KirOperand *fnop = &mb->operands.items[st_i->rv.first_op];
                        if (fnop->kind == KO_FN && fnop->inst < ninsts && inst_to_sum[fnop->inst] >= 0) {
                            if (st.sums.items[inst_to_sum[fnop->inst]].b->explicit_geometry) {
                                mb->explicit_geometry = true;
                                gchanged = true;
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    /* 1. Compute inter-procedural summaries (has_wg, ret_taint, param_out,
     *    req_uniform, and callback specializations) to fixpoint. */
    uint32_t base_count = st.sums.len;
    for (;;) {
        bool changed = false;
        st.added_spec = false;
        for (uint32_t i = 0; i < st.sums.len; i++) {
            Arena body_tmp = { 0 };
            changed |= ku_analyze_body(&st, &body_tmp, i, true);
            arena_release(&body_tmp);
        }
        if (!changed && !st.added_spec)
            break;
    }

    /* 2. Verify uniform workgroup/subgroup control flow and arguments on every base
     *    kernel body that contains or calls a workgroup collective or tile op. */
    for (uint32_t i = 0; i < base_count; i++) {
        if (!st.sums.items[i].has_wg && !st.sums.items[i].has_tile)
            continue;
        Arena body_tmp = { 0 };
        (void)ku_analyze_body(&st, &body_tmp, i, false);
        arena_release(&body_tmp);
    }

    arena_release(&scratch);
}
