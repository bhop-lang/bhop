/* AST -> KIR call, builtin call, and spawn lowering. */
#include "lower_internal.h"

#include <stdlib.h>

static KirOperand lower_arg(Lower *L, NodeId a, const Param *p)
{
    Compiler *c = L->c;
    const Node *an = node(L, a);
    if (an->kind != N_MUT_ARG)
        return p->mode == PM_MOVE ? own(L, a, value(L, a)) : p->mode == PM_BORROW ? lent_value(L, a) : value(L, a);
    NodeId inner = an->a;
    if (p->mode == PM_MUT && type_kind(c, p->type) == TY_DYN) {
        /* Borrow the original place, adjusting the vtable for a mutable
         * subinterface before taking the address of the descriptor. */
        KirOperand d = to_dyn(L, a, kir_copy(place_of(L, inner)), p->type);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, p->type, true), .place = d.place };
        return to_temp(L, rv, a);
    }
    if (type_kind(c, p->type) == TY_DYN && type_kind(c, ntype(L, inner)) != TY_DYN) {
        /* `mut x` for a borrowed or `move` `dyn mut I` parameter: a `dyn
         * mut I` of x itself, or of the target of a `&mut T` (3.10 rule
         * 4). */
        KirPlace pl = place_of(L, inner);
        packed_ref(L, pl, pl.type, a);
        KirRvalue dv = { .kind = KR_DYN, .type = p->type, .place = pl };
        dv.aux = vtable(L, pl.type, type_elem(c, p->type), a);
        return to_temp(L, dv, a);
    }
    if (p->mode == PM_OUT) {
        KirPlace pl = place_of(L, inner);
        packed_ref(L, pl, p->type, a);
        Span sp = span(L, a);
        bool direct_loc = pl.base_kind == KB_LOCAL && pl.nproj == 0;
        bool out_deref = pl.base_kind == KB_LOCAL && pl.nproj == 1
            && L->b->projs.items[pl.first_proj].kind == KP_DEREF
            && L->b->locals.items[pl.base].is_out_param;
        if (needs_drop(L, p->type)) {
            if ((direct_loc || out_deref) && L->b->locals.items[pl.base].flag) {
                LocalId fl = L->b->locals.items[pl.base].flag;
                BlockId do_drop = lower_new_block(L);
                BlockId after = lower_new_block(L);
                branch(L, kir_copy(kir_place_local(L->b, fl)), do_drop, after, sp);
                L->bb = do_drop;
                drop_place(L, pl, 0, sp);
                assign(L, kir_place_local(L->b, fl), rv_use(L, bool_const(L, false)), sp);
                go(L, after, sp);
                L->bb = after;
                if (L->n_out_flags < 16)
                    L->out_flags[L->n_out_flags++] = fl;
            } else if (!direct_loc && !out_deref) {
                drop_place(L, pl, 0, sp);
            }
        }
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT | KRF_OUT, .type = type_borrow(c, p->type, true) };
        rv.place = pl;
        return to_temp(L, rv, a);
    }
    if (p->mode == PM_MUT) {
        KirPlace pl = place_of(L, inner);
        packed_ref(L, pl, p->type, a);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, p->type, true) };
        rv.place = pl;
        return to_temp(L, rv, a);
    }
    /* A `[]mut T` parameter: a mutable slice of an array, of a slice, or a
     * `[]mut` slice value. */
    const Node *in = node(L, inner);
    if (in->kind == N_INDEX && ast_list_len(L->ast, in->b) == 1
        && node(L, ast_list(L->ast, in->b)[0])->kind == N_RANGE) {
        return lower_slice(L, inner);
    }
    TypeId it = type_underlying(c, ntype(L, inner));
    if (lower_auto_deref(L, inner))
        it = type_underlying(c, type_elem(c, it));     /* `mut r` for `r: &mut List[T]` (7.3) */
    if (type_kind(c, it) == TY_ARRAY && type_kind(c, type_underlying(c, p->type)) == TY_VIEW) {
        /* [M][N]T as a `[,]mut T` (3.10). */
        KirRvalue rv = rv_ops(L, KR_VIEW, p->type, NULL, 0);
        rv.op = KV_OF_ARRAY;
        rv.place = place_of(L, inner);
        packed_ref(L, rv.place, type_elem(c, type_underlying(c, p->type)), a);
        return to_temp(L, rv, a);
    }
    if (type_kind(c, it) == TY_ARRAY || std_seq_elem(c, it, NULL)) {
        KirPlace pl = place_of(L, inner);
        return whole_slice(L, pl, p->type, a);
    }
    return lower_expr(L, inner);
}


/* Element i (an expression) of buffer operand b, of type et. */
static KirPlace buf_elem(Lower *L, KirOperand b, NodeId i, TypeId et)
{
    LocalId il = temp(L, TY_I64, i);
    assign(L, kir_place_local(L->b, il), rv_use(L, value(L, i)), span(L, i));
    return kir_place_project(L->c, L->b, b.place, (KirProj){ .kind = KP_INDEX, .a = il }, et);
}

/* Buffer/string operations of DESIGN.md 5.6, including the public
 * unsafe UTF-8 copy. The remaining operations are std-only. */
static KirOperand lower_std_builtin(Lower *L, NodeId e, Builtin bi, const uint32_t *args)
{
    Compiler *c = L->c;
    Span s = span(L, e);
    TypeId rt = ntype(L, e);
    KirOperand ops[5];
    KirBufOp op;
    uint32_t n = 1;
    switch (bi) {
    case BI_STR_BYTES: op = KB_STR_BYTES; break;
    case BI_FROM_UTF8_UNCHECKED: op = KB_STR_FROM_BYTES; break;
    case BI_FMT_STR: {
        /* The format and the pack of the rest (4.2). */
        uint32_t na = ast_list_len(L->ast, node(L, e)->b);
        TypeId dt = type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false);
        ops[0] = stable(L, value(L, args[0]), args[0]);
        ops[1] = lower_pack(L, args + 1, na - 1, type_slice(c, dt, false), e);
        KirRvalue frv = rv_ops(L, KR_BUF, rt, ops, 2);
        frv.op = KB_FMT_STR;
        return to_temp(L, frv, e);
    }
    case BI_STR_TAKE_BYTES: case BI_FMT_APPEND: {
        /* Adoption and formatting both receive mutable pointers to the
         * List[u8] buffer, length and capacity, in their declared order. */
        NodeId inner = node(L, args[0])->a;
        KirPlace lp = place_of(L, inner);
        DeclId ld = type_decl(c, lp.type);
        for (uint32_t i = 0; i < 3; i++) {
            TypeId ft = decl_field(c, ld, i)->type;
            KirRvalue r = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, ft, true) };
            r.place = kir_place_project(c, L->b, lp, (KirProj){ .kind = KP_FIELD, .a = i }, ft);
            ops[i] = to_temp(L, r, args[0]);
        }
        if (bi == BI_STR_TAKE_BYTES) {
            KirRvalue take = rv_ops(L, KR_BUF, TY_STR, ops, 3);
            take.op = KB_STR_TAKE_BYTES;
            return to_temp(L, take, e);
        }
        ops[3] = stable(L, value(L, args[1]), args[1]);
        ops[4] = stable(L, value(L, args[2]), args[2]);
        runtime_call(L, "bhop_format_append", ops, 5, e);
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    }
    case BI_BUF_SLICE: case BI_BUF_SLICE_MUT: op = KB_SLICE; n = 2; break;
    case BI_BUF_NEEDS_DROP: {
        /* A constant of the instance: whether an element has a drop. */
        TypeId et = type_elem(c, type_underlying(c, ntype(L, args[0])));
        return bool_const(L, type_needs_drop(c, et));
    }
    case BI_BUF_REALLOC: op = KB_REALLOC; n = 3; break;
    case BI_CASE_MAP: {
        /* bhop_case_map(c, upper, &out). */
        LocalId out = temp(L, TY_U64, e);
        assign(L, kir_place_local(L->b, out), rv_use(L, kir_const(c, L->b, TY_U64, (ConstValue){ .kind = CV_INT })), s);
        KirRvalue oref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_U64, true) };
        oref.place = kir_place_local(L->b, out);
        KirOperand cops[3] = { stable(L, value(L, args[0]), args[0]), stable(L, value(L, args[1]), args[1]),
                               to_temp(L, oref, e) };
        runtime_call(L, "bhop_case_map", cops, 3, e);
        return kir_copy(kir_place_local(L->b, out));
    }
    default: {
        KirOperand b = to_temp(L, rv_use(L, value(L, args[0])), args[0]);
        TypeId et = type_elem(c, type_underlying(c, b.type));
        switch (bi) {
        case BI_BUF_FREE:
            runtime_call(L, "bhop_buf_free", &b, 1, e);
            break;
        case BI_BUF_READ: {
            /* Moves the element out bitwise: the result owns it. */
            KirPlace p = buf_elem(L, b, args[1], et);
            LocalId out = result_temp(L, rt, e);
            assign(L, kir_place_local(L->b, out), rv_use(L, kir_copy(p)), s);
            return kir_copy(kir_place_local(L->b, out));
        }
        case BI_BUF_WRITE: {
            /* Moves the value in, over whatever the slot held. */
            KirPlace p = buf_elem(L, b, args[1], et);
            KirOperand v = stable(L, own(L, args[2], value(L, args[2])), args[2]);
            assign(L, p, rv_use(L, v), s);
            break;
        }
        case BI_BUF_DROP:
            drop_place(L, buf_elem(L, b, args[1], et), 0, s);
            break;
        case BI_BUF_IS_NULL: {
            /* Whether the buffer is the null one, as `buf_null` makes. */
            KirOperand cmp[2] = { b, kir_const(c, L->b, b.type, zero_value(c, b.type)) };
            KirRvalue eq = rv_ops(L, KR_BINARY, TY_BOOL, cmp, 2);
            eq.op = BOP_EQ;
            return to_temp(L, eq, e);
        }
        case BI_BUF_ADDR: {
            KirRvalue rv = rv_ops(L, KR_BUF, TY_USIZE, &b, 1);
            rv.op = KB_ADDR;
            return to_temp(L, rv, e);
        }
        case BI_BUF_WRITE_ARRAY: {
            /* The array moves into slots at.. of the buffer, element by
             * element, out of a temporary that does not own it. */
            KirOperand at = stable(L, value(L, args[1]), args[1]);
            TypeId art = ntype(L, args[2]);
            LocalId src = temp(L, art, args[2]);
            assign(L, kir_place_local(L->b, src), rv_use(L, own(L, args[2], value(L, args[2]))), s);
            uint64_t len = type_get(c, type_underlying(c, art))->n;
            LocalId il = temp(L, TY_I64, e);
            assign(L, kir_place_local(L->b, il), rv_use(L, usize_const(L, 0)), s);
            BlockId head = lower_new_block(L), body = lower_new_block(L), done = lower_new_block(L);
            go(L, head, s);
            L->bb = head;
            KirOperand cmp[2] = { kir_copy(kir_place_local(L->b, il)), usize_const(L, len) };
            KirRvalue lt = rv_ops(L, KR_BINARY, TY_BOOL, cmp, 2);
            lt.op = BOP_LT;
            branch(L, to_temp(L, lt, e), body, done, s);
            L->bb = body;
            LocalId jl = temp(L, TY_I64, e);
            KirOperand sum[2] = { at, kir_copy(kir_place_local(L->b, il)) };
            KirRvalue add = rv_ops(L, KR_BINARY, TY_I64, sum, 2);
            add.op = BOP_ADD_WRAP;
            assign(L, kir_place_local(L->b, jl), add, s);
            KirPlace to = kir_place_project(c, L->b, b.place, (KirProj){ .kind = KP_INDEX, .a = jl }, et);
            KirPlace from = kir_place_project(c, L->b, kir_place_local(L->b, src),
                                              (KirProj){ .kind = KP_INDEX, .a = il }, et);
            assign(L, to, rv_use(L, kir_copy(from)), s);
            KirOperand inc[2] = { kir_copy(kir_place_local(L->b, il)), usize_const(L, 1) };
            KirRvalue next = rv_ops(L, KR_BINARY, TY_I64, inc, 2);
            next.op = BOP_ADD_WRAP;
            assign(L, kir_place_local(L->b, il), next, s);
            go(L, head, s);
            L->bb = done;
            break;
        }
        case BI_BUF_CLONE_FROM: {
            /* The clones of the elements of slice xs into slots at.. of
             * the buffer, over whatever they held: one copy of them all
             * when cloning copies an element (a plain type with no
             * `clone` of its own; in the trial lowering of a generic
             * body, which is never emitted, any open type), else
             * each element's clone in a loop. */
            KirOperand at = stable(L, value(L, args[1]), args[1]);
            KirOperand xs = stable(L, value(L, args[2]), args[2]);
            bool copies = type_is_open(c, et)
                || (type_class(c, et) == TC_PLAIN && !needs_drop(L, et) && !clone_method(c, et));
            if (copies) {
                uint64_t size = 0, align = 0;
                if (!type_layout(c, et, &size, &align))
                    size = 0;
                KirOperand cops[4] = { b, at, xs, usize_const(L, size) };
                runtime_call(L, "bhop_buf_copy", cops, 4, e);
                break;
            }
            KirPlace xp = place_of_operand(L, xs, args[2]);
            KirOperand n = to_temp(L, rv_ops(L, KR_LEN, TY_I64, &xs, 1), e);
            LocalId il = temp(L, TY_I64, e);
            KirPlace ip = kir_place_local(L->b, il);
            assign(L, ip, rv_use(L, usize_const(L, 0)), s);
            BlockId head = lower_new_block(L), body = lower_new_block(L), done = lower_new_block(L);
            go(L, head, s);
            L->bb = head;
            KirOperand cmp[2] = { kir_copy(ip), n };
            KirRvalue lt = rv_ops(L, KR_BINARY, TY_BOOL, cmp, 2);
            lt.op = BOP_LT;
            branch(L, to_temp(L, lt, e), body, done, s);
            L->bb = body;
            KirOperand v = clone_elem(L, et, kir_place_project(c, L->b, xp, (KirProj){ .kind = KP_INDEX, .a = il }, et),
                                      args[2]);
            LocalId jl = temp(L, TY_I64, e);
            KirOperand sum[2] = { at, kir_copy(ip) };
            KirRvalue add = rv_ops(L, KR_BINARY, TY_I64, sum, 2);
            add.op = BOP_ADD_WRAP;
            assign(L, kir_place_local(L->b, jl), add, s);
            assign(L, kir_place_project(c, L->b, b.place, (KirProj){ .kind = KP_INDEX, .a = jl }, et), rv_use(L, v), s);
            KirOperand inc[2] = { kir_copy(ip), usize_const(L, 1) };
            KirRvalue next = rv_ops(L, KR_BINARY, TY_I64, inc, 2);
            next.op = BOP_ADD;          /* below the length: never overflows */
            assign(L, ip, next, s);
            go(L, head, s);
            L->bb = done;
            break;
        }
        case BI_BUF_MOVE: {
            uint64_t size = 0, align = 0;
            if (!type_layout(c, et, &size, &align))
                size = 0;
            ops[0] = b;
            for (uint32_t i = 1; i < 4; i++)
                ops[i] = stable(L, value(L, args[i]), args[i]);
            ops[4] = usize_const(L, size);
            runtime_call(L, "bhop_buf_move", ops, 5, e);
            break;
        }
        default:
            break;
        }
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    }
    }
    for (uint32_t i = 0; i < n; i++) {
        KirOperand v = value(L, args[i]);
        /* The bytes of a `str` borrow the `str` itself, a parameter's
         * for a function that returns them (7.5), not a copy. */
        ops[i] = op == KB_STR_BYTES && v.kind == KO_COPY ? v : stable(L, v, args[i]);
    }
    KirRvalue rv = rv_ops(L, KR_BUF, rt, ops, n);
    rv.op = (uint16_t)op;
    return to_temp(L, rv, e);
}

/* In the trial lowering of a generic body (lower_program): a call of a
 * method that a type parameter's constraints provide (8.4), with the
 * interface's signature. It is never emitted; the KIR checks see the
 * receiver and the arguments passed in their modes, and the result. */
static KirOperand trial_param_call(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    NodeId callee = node(L, n->a)->kind == N_INDEX ? node(L, n->a)->a : n->a;
    NodeId recv = node(L, callee)->a;
    TypeId t = ntype(L, recv), rt = ntype(L, e);
    Res resolution = L->cb->node_res[n->a];
    IfaceMethod im = { 0 };
    bool found = false;
    if (type_kind(c, t) == TY_PARAM) {
        const Decl *g = decl_get(c, type_get(c, t)->a);
        uint32_t pi = (uint32_t)type_get(c, t)->n;
        for (uint32_t b = 0; pi < g->ntparams && b < g->tparams[pi].nbounds && !found; b++)
            found = iface_method(c, g->tparams[pi].bounds[b], t, node(L, callee)->b, &im);
    } else {
        found = iface_method(c, type_iface(c, 0, PI_DECODE, NULL, 0), t, node(L, callee)->b, &im)
                || iface_method(c, type_iface(c, 0, PI_ENCODE, NULL, 0), t, node(L, callee)->b, &im);
    }
    if (!found) {
        not_implemented(c, L->ast, e, "this call in a generic body");
        return kir_const(c, L->b, rt, (ConstValue){ 0 });
    }
    if (resolution.aux && im.decl)
        im.type = type_subst(c, im.type, im.decl, type_list(c, resolution.aux), type_list_len(c, resolution.aux));
    uint32_t na = ast_list_len(L->ast, n->b);
    const NodeId *args = ast_list(L->ast, n->b);
    KirOperand *ops = arena_alloc(KIR_AR(c), (na + 2) * sizeof *ops);
    ops[0] = (KirOperand){ .kind = KO_FN, .type = im.type, .decl = im.decl };
    uint32_t off = im.has_self ? 1 : 0;
    if (im.has_self) {
        ParamMode sm = type_fn_param_mode(c, im.type, 0);
        if (sm == PM_MOVE) {
            ops[1] = stable(L, own_implicit(L, recv, value(L, recv)), recv);
        } else {
            KirRvalue rv = { .kind = KR_REF, .flags = sm == PM_MUT ? KRF_MUT : 0, .type = type_borrow(c, t, sm == PM_MUT),
                             .place = sm == PM_MUT ? place_of(L, recv) : place_of_operand(L, value(L, recv), recv) };
            packed_ref(L, rv.place, t, recv);
            ops[1] = to_temp(L, rv, recv);
        }
    }
    for (uint32_t i = 0; i < na; i++) {
        Param p = { .type = type_fn_param(c, im.type, i + off), .mode = type_fn_param_mode(c, im.type, i + off) };
        ops[i + off + 1] = p.mode == PM_BORROW ? borrow_arg(L, lower_arg(L, args[i], &p), args[i])
                                         : stable(L, lower_arg(L, args[i], &p), args[i]);
    }
    KirOperand res = to_temp(L, rv_ops(L, KR_CALL, rt, ops, na + off + 1), e);
    if (rt == TY_NEVER) {
        terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = span(L, e) });
        dead_block(L);
    }
    return res;
}

/* The method `name`, taking na parameters with its receiver, that the
 * constraints of type parameter t provide, as caps_param finds it: `pure`
 * for `at` and `len`, `pure` or `hermetic` for `at_mut` (8.5). */
bool param_seq_method(Compiler *c, TypeId t, const char *name, uint32_t na, IfaceMethod *im)
{
    if (type_kind(c, t) != TY_PARAM)
        return false;
    Sym nm = intern(&c->names, name, strlen(name));
    const Decl *g = decl_get(c, type_get(c, t)->a);
    uint32_t pi = (uint32_t)type_get(c, t)->n;
    for (uint32_t b = 0; pi < g->ntparams && b < g->tparams[pi].nbounds; b++)
        if (iface_method(c, g->tparams[pi].bounds[b], t, nm, im) && im->has_self
            && im->purity >= (strcmp(name, "at_mut") ? PUR_PURE : PUR_HERMETIC)
            && type_kind(c, im->type) == TY_FN && type_fn_param_count(c, im->type) == na
            && (na < 2 || type_kind(c, type_fn_ret(c, im->type)) == TY_BORROW))
            return true;
    return false;
}

/* In the trial lowering of a generic body: a call of `at`, `at_mut` or
 * `len` (name) that type parameter t's constraints provide (8.5), on the
 * operands args, the receiver first, already in the modes of the
 * interface method's parameters. Never emitted; the KIR checks see the
 * receiver lent as each instance lends it, and the result's loan of it
 * (7.5). reserve: the result is a mutable place reserved until first
 * used, as user_index_place's is. */
KirOperand param_seq_call(Lower *L, TypeId t, const char *name, const KirOperand *args, uint32_t na,
                                 bool reserve, NodeId at)
{
    Compiler *c = L->c;
    IfaceMethod im = { 0 };
    if (!param_seq_method(c, t, name, na, &im) || !c->generic_trial) {
        not_implemented(c, L->ast, at, "a call through a type parameter's constraint here");
        return kir_const(c, L->b, TY_I64, (ConstValue){ 0 });
    }
    TypeId rt = type_fn_ret(c, im.type);
    KirOperand *ops = arena_alloc(KIR_AR(c), (na + 1) * sizeof *ops);
    ops[0] = (KirOperand){ .kind = KO_FN, .type = im.type, .decl = im.decl };
    for (uint32_t i = 0; i < na; i++)
        ops[i + 1] = args[i];
    LocalId r = result_temp(L, rt, at);
    KirRvalue call = rv_ops(L, KR_CALL, rt, ops, na + 1);
    if (reserve)
        call.flags |= KRF_RESERVE;
    assign(L, kir_place_local(L->b, r), call, span(L, at));
    return kir_copy(kir_place_local(L->b, r));
}

/* A reference to place p of type t, for a receiver in mode `mut self`
 * (mut) or `self`. */
static KirOperand recv_ref(Lower *L, KirPlace p, TypeId t, bool mut, NodeId at)
{
    packed_ref(L, p, t, at);
    KirRvalue rv = { .kind = KR_REF, .flags = mut ? KRF_MUT : 0, .type = type_borrow(L->c, t, mut), .place = p };
    return to_temp(L, rv, at);
}

/* `a[i]` of a value of a type parameter's type, in the trial lowering of
 * its generic body: the target of the reference that the constraint's
 * `a.at(i)` returns, or `a.at_mut(i)` for a place that is not only read,
 * as user_index_place reaches it in each instance (5.7). */
KirPlace param_index_place(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    NodeId recv = n->a, arg = ast_list(L->ast, n->b)[0];
    TypeId t = lower_auto_deref(L, recv) ? L->cb->node_coerce[recv] : ntype(L, recv);
    SeqCaps sc;
    seq_caps(c, FILE_ANY, t, &sc);
    bool by_mut = !L->reading && !L->sharing && sc.index_mut;
    KirPlace bp = place_of(L, recv);
    KirOperand args[2] = { recv_ref(L, bp, t, by_mut, recv), { 0 } };
    args[1] = stable(L, value(L, arg), arg);
    KirOperand r = param_seq_call(L, t, by_mut ? "at_mut" : "at", args, 2, by_mut, e);
    if (type_kind(c, r.type) != TY_BORROW)
        return kir_place_local(L->b, temp(L, ntype(L, e), e));
    KirPlace rp = operand_place(L, r, e);
    return kir_place_project(c, L->b, rp, (KirProj){ .kind = KP_DEREF }, type_elem(c, rp.type));
}

/* The index of `List.insert`, `remove` and `swap_remove` (d), checked at
 * the call so that the panic names the caller's line (DESIGN.md 5.6):
 * `insert` takes any i up to the length, the others one below it. recv is
 * the list's `&mut List[T]` argument and i the index, both evaluated. */
static void list_index_check(Lower *L, DeclId d, KirOperand recv, KirOperand i, NodeId at)
{
    Compiler *c = L->c;
    const Decl *dp = decl_get(c, d);
    if (!c->prog->list_decl || dp->owner != c->prog->list_decl || dp->kind != DK_FN)
        return;
    const char *name = sym_text(&c->names, dp->name);
    bool ins = strcmp(name, "insert") == 0;
    if (!ins && strcmp(name, "remove") != 0 && strcmp(name, "swap_remove") != 0)
        return;
    if (recv.kind != KO_COPY || type_kind(c, recv.type) != TY_BORROW
        || type_underlying(c, i.type) != TY_I64)
        return;
    TypeId lt = type_elem(c, recv.type);
    KirPlace lp = kir_place_project(c, L->b, recv.place, (KirProj){ .kind = KP_DEREF }, lt);
    KirOperand len = kir_copy(kir_place_project(c, L->b, lp, (KirProj){ .kind = KP_FIELD, .a = 1 }, TY_I64));
    if (ins)
        len = arith(L, BOP_ADD, TY_I64, len, usize_const(L, 1), at);
    KirOperand ops[2] = { i, len };
    KirStmt st = { .kind = KS_CHECK_BOUNDS, .span = span(L, at) };
    st.first_op = kir_operands(c, L->b, ops, 2);
    st.nops = 2;
    kir_push(c, L->b, L->bb, st);
}

/* The base of a direct call of the prelude's `parse_int` (d), checked at
 * the call so that the `invalid-argument` panic names the caller's line
 * (std.md 3): a base outside 2 to 36 panics before any input is read.
 * base is the evaluated argument. */
static void parse_base_check(Lower *L, DeclId d, KirOperand base, NodeId at)
{
    Compiler *c = L->c;
    DeclId pd = c->prog->parse_int_decl;
    if (!pd || (d != pd && decl_get(c, d)->generic != pd) || type_underlying(c, base.type) != TY_U32)
        return;
    Span s = span(L, at);
    KirOperand two = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = 2 });
    KirOperand top = kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT, .mag = 36 });
    BlockId bad = lower_new_block(L), next = lower_new_block(L), good = lower_new_block(L);
    branch(L, compare(L, BOP_LT, TY_U32, base, two, at, 0), bad, next, s);
    L->bb = next;
    branch(L, compare(L, BOP_GT, TY_U32, base, top, at, 0), bad, good, s);
    L->bb = bad;
    ConstValue msg = { .kind = CV_STR };
    msg.str = intern(&c->names, "the base of parse_int must be from 2 to 36", 42);
    KirOperand mo = kir_const(c, L->b, TY_STR, msg);
    KirStmt st = { .kind = KS_PANIC, .span = s };
    st.format = intern(&c->names, "invalid-argument", 16);
    st.first_op = kir_operands(c, L->b, &mo, 1);
    st.nops = 1;
    kir_push(c, L->b, L->bb, st);
    terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
    L->bb = good;
}

/* The std function d's generic, when it is a free function of std named
 * `name` (std/math's, DESIGN.md 7.14); else 0. */
static DeclId std_free_fn(Lower *L, DeclId d, const char *name)
{
    Compiler *c = L->c;
    const Decl *dp = decl_get(c, d);
    DeclId g = dp->generic ? dp->generic : d;
    const Decl *gp = decl_get(c, g);
    if (gp->kind != DK_FN || gp->owner || !file_in_std(c, gp->file) || strcmp(sym_text(&c->names, gp->name), name))
        return 0;
    return g;
}

/* The operand of a direct call of std/math's `abs` of a signed integer
 * type, checked at the call so that the `integer-overflow` panic of its
 * minimum names the caller's line (std.md 13.2). */
static void abs_check(Lower *L, DeclId d, KirOperand x, NodeId at)
{
    Compiler *c = L->c;
    if (L->in_kernel)
        return;
    TypeId t = type_underlying(c, x.type);
    if (!type_is_integer(t) || !type_is_signed(t) || !std_free_fn(L, d, "abs")
        || decl_get(c, std_free_fn(L, d, "abs"))->ntparams != 1)
        return;
    Span s = span(L, at);
    unsigned __int128 one = 1;
    KirOperand mn = kir_const(c, L->b, x.type, (ConstValue){ .kind = CV_INT, .neg = true,
                                                               .mag = one << (type_bits(t) - 1) });
    BlockId bad = lower_new_block(L), good = lower_new_block(L);
    branch(L, compare(L, BOP_EQ, x.type, x, mn, at, 0), bad, good, s);
    L->bb = bad;
    ConstValue msg = { .kind = CV_STR };
    msg.str = intern(&c->names, "arithmetic overflow", 19);
    KirOperand mo = kir_const(c, L->b, TY_STR, msg);
    KirStmt st = { .kind = KS_PANIC, .span = s };
    st.format = intern(&c->names, "integer-overflow", 16);
    st.first_op = kir_operands(c, L->b, &mo, 1);
    st.nops = 1;
    kir_push(c, L->b, L->bb, st);
    terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
    L->bb = good;
}

/* The slice of a direct call of std/encoding's `put_le`, `put_be`,
 * `get_le` or `get_be` (d), checked at the call so that a slice shorter
 * than the integer panics there, before any byte is written (std.md
 * 9.4). ops are the call's evaluated operands; rt its result type. */
static void endian_check(Lower *L, DeclId d, const KirOperand *ops, uint32_t nops, TypeId rt, NodeId at)
{
    Compiler *c = L->c;
    bool put = std_free_fn(L, d, "put_le") || std_free_fn(L, d, "put_be");
    bool get = std_free_fn(L, d, "get_le") || std_free_fn(L, d, "get_be");
    if (!(put && nops == 3) && !(get && nops == 2))
        return;
    TypeId t = type_underlying(c, put ? ops[2].type : rt);
    if (!type_is_integer(t) || (ops[1].kind != KO_COPY && ops[1].kind != KO_MOVE))
        return;
    KirPlace sp = ops[1].place;
    if (type_kind(c, ops[1].type) == TY_BORROW)     /* lent by reference */
        sp = kir_place_project(c, L->b, sp, (KirProj){ .kind = KP_DEREF }, type_elem(c, ops[1].type));
    KirOperand bo[2] = { usize_const(L, type_bits(t) / 8 - 1), len_of(L, sp, at) };
    KirStmt st = { .kind = KS_CHECK_BOUNDS, .span = span(L, at) };
    st.first_op = kir_operands(c, L->b, bo, 2);
    st.nops = 2;
    kir_push(c, L->b, L->bb, st);
}

/* ---- spawn (11.2; DESIGN.md 7.3) ------------------------------------------------- */

/* Whether a value of type t is copied into a task (11.2, Copied
 * arguments): a plain type, `str`, `shared T`, `shared dyn I` or
 * `shared fn`, or a tuple, optional, array or struct (without a `drop`)
 * made only of these at any depth. Controller capabilities are rejected
 * before lowering. The
 * type is the parameter's, after conversion: an array passed to a slice
 * parameter is a borrow of the array. Any other
 * argument for a borrowed or `move` parameter is a borrow or a move.
 * Memoized per type (Program.spawn_copied). */
static bool spawn_copied_rec(Compiler *c, TypeId t)
{
    TypeClass k = type_class(c, t);
    if (k == TC_PLAIN)
        return true;
    if (k != TC_MANAGED || !type_sendable(c, t))
        return false;
    uint32_t v;
    if (u32map_get(&c->prog->spawn_copied, t, &v))
        return v - 1;
    const Type *ty = type_get(c, t);
    bool r = false;
    switch (ty->kind) {
    case TY_STR:
        r = true;
        break;
    case TY_SHARED:
        r = true;
        break;
    case TY_OPTIONAL: case TY_ARRAY:
        r = spawn_copied_rec(c, type_elem(c, t));
        break;
    case TY_TUPLE:
        r = true;
        for (uint32_t i = 0; i < type_list_len(c, t) && r; i++)
            r = spawn_copied_rec(c, type_list(c, t)[i]);
        break;
    case TY_STRUCT: {
        const Decl *d = decl_get(c, ty->a);
        if (type_drop(c, t))
            break;
        r = true;
        for (uint32_t i = 0; i < d->count && r; i++)
            r = spawn_copied_rec(c, c->prog->fields.items[d->first + i].type);
        break;
    }
    default:
        break;
    }
    u32map_put(&c->arena, &c->prog->spawn_copied, t, 1u + r);
    return r;
}

bool lower_spawn_copied(Compiler *c, TypeId t)
{
    if (c->prog->scope_decl && t == decl_get(c, c->prog->scope_decl)->type)
        return true;
    return t && t != TY_ERROR && spawn_copied_rec(c, t);
}

/* Whether the argument for a parameter of type t in mode m is copied: a
 * `mut` parameter is lent mutably whatever its type, and the loan is held
 * until the scope exits (11.2). A `Scope` is always copied. */
static bool spawn_copies(Compiler *c, TypeId t, ParamMode m)
{
    if (m == PM_MUT && !(c->prog->scope_decl && t == decl_get(c, c->prog->scope_decl)->type))
        return false;
    return lower_spawn_copied(c, t);
}

/* A copied argument's value, which the task owns. */
static KirOperand spawn_copy(Lower *L, NodeId a)
{
    if (node(L, a)->kind == N_MUT_ARG)
        a = node(L, a)->a;
    return stable(L, own(L, a, value(L, a)), a);
}

/* The local a place expression is part of, or UINT32_MAX for a
 * temporary. */
uint32_t spawn_root(Lower *L, NodeId e)
{
    for (;;) {
        const Node *n = node(L, e);
        switch (n->kind) {
        case N_PAREN: case N_MUT_ARG: case N_UNWRAP:
            e = n->a;
            continue;
        case N_INDEX: case N_MEMBER: case N_TUPLE_INDEX: {
            if (n->kind == N_MEMBER && L->cb->node_res[e].kind != RES_FIELD)
                return UINT32_MAX;
            e = n->a;
            continue;
        }
        case N_NAME: case N_SELF_VALUE:
            if (L->cb->node_res[e].kind == RES_LOCAL)
                return L->cb->node_res[e].id;
            return UINT32_MAX;
        default:
            return UINT32_MAX;
        }
    }
}

/* Whether spawn sr can lend places at all (11.2): written in the body
 * that declares its target scope, outside any function literal. */
static bool spawn_can_lend(Res sr)
{
    return (sr.aux & SPF_FRAME) && !(sr.aux & (SPF_MOVED | SPF_LIT));
}

/* Whether argument a of spawn sp, for a parameter of type pt in mode pm,
 * is given to the task by value: copied (a plain or counted value, a
 * `Scope`), or moved, as a read argument whose place cannot be lent is
 * (11.2). */
static bool spawn_by_value(Lower *L, NodeId sp, NodeId a, TypeId pt, ParamMode pm)
{
    Compiler *c = L->c;
    if (spawn_copies(c, pt, pm))
        return true;
    if (pm != PM_BORROW || type_class(c, pt) == TC_SECOND_CLASS)
        return false;
    Res sr = L->cb->node_res[sp];
    uint32_t root = spawn_root(L, a);
    return !spawn_can_lend(sr) || root == UINT32_MAX || root > sr.id;
}

/* Argument a of spawn sr needs a place lent (11.2: a `mut` argument, a
 * slice or view, a function literal that uses variables, a `fn`
 * parameter passed on), the place of local root: an error where none can
 * be lent. `task-lend-inside-scope` wins over `task-lend-escapes`. */
static void spawn_lend_error(Lower *L, NodeId a, uint32_t root, Res sr)
{
    if (root != UINT32_MAX && (sr.aux & SPF_FRAME) && root > sr.id) {
        diag_at(L->c, L->ast, a, "task-lend-inside-scope", "a place lent to a task must belong to a variable "
                "declared outside the scope the task is spawned into, so that it lives until the scope exits");
        return;
    }
    if (!spawn_can_lend(sr))
        diag_at(L->c, L->ast, a, "task-lend-escapes", "%s, so nothing is lent to the task, and this argument "
                "needs a place lent", sr.aux & SPF_LIT ? "the `spawn` is inside a function literal"
                                                         : "the task is spawned into a scope that is a parameter");
}

static uint32_t root_max(uint32_t a, uint32_t b)
{
    return a == UINT32_MAX ? b : b == UINT32_MAX ? a : a > b ? a : b;
}

/* The latest declared local whose value a temporary argument e of a
 * second-class type borrows (11.2), or UINT32_MAX: through the borrowed
 * fields and elements of a literal, `&x`, a slice of a temporary, and the
 * receiver and the non-plain borrowed arguments of a call (7.5). A local
 * that is itself a borrow is the borrow checker's (spawn_inside_scope):
 * what it borrows comes from outside the argument. */
static uint32_t spawn_temp_root(Lower *L, NodeId e, int depth)
{
    Compiler *c = L->c;
    while (node(L, e)->kind == N_PAREN || node(L, e)->kind == N_MUT_ARG)
        e = node(L, e)->a;
    if (depth > 64)
        return UINT32_MAX;
    uint32_t r = spawn_root(L, e);
    if (r != UINT32_MAX)
        return type_class(c, L->cb->locals.items[r].type) == TC_SECOND_CLASS ? UINT32_MAX : r;
    const Node *n = node(L, e);
    uint32_t best = UINT32_MAX;
    switch (n->kind) {
    case N_COMPOSITE: case N_DOT_LIT: case N_TUPLE: case N_ARRAY_LIT: {
        ListId li = n->kind == N_COMPOSITE ? n->b : n->kind == N_ARRAY_LIT ? n->c : n->a;
        uint32_t ni = ast_list_len(L->ast, li);
        const NodeId *its = ast_list(L->ast, li);
        for (uint32_t i = 0; i < ni; i++) {
            NodeId v = node(L, its[i])->kind == N_NAMED_INIT ? node(L, its[i])->b : its[i];
            if (v && type_class(c, ntype(L, v)) == TC_SECOND_CLASS)
                best = root_max(best, spawn_temp_root(L, v, depth + 1));
        }
        return best;
    }
    case N_INDEX:
        return spawn_temp_root(L, n->a, depth + 1);
    case N_CALL: {
        NodeId callee = n->a;
        Res cr = L->cb->node_res[callee];
        if (!(cr.kind == RES_METHOD || (cr.kind == RES_DECL && decl_get(c, cr.id)->kind == DK_FN)))
            return UINT32_MAX;
        TypeId sig = decl_get(c, cr.id)->type;
        if (type_kind(c, sig) != TY_FN)
            return UINT32_MAX;
        uint32_t first = 0, np = type_fn_param_count(c, sig);
        if (cr.kind == RES_METHOD && np) {
            NodeId cal = node(L, callee)->kind == N_INDEX ? node(L, callee)->a : callee;
            if (type_fn_param_mode(c, sig, 0) != PM_MOVE && node(L, cal)->kind == N_MEMBER)
                best = root_max(best, spawn_temp_root(L, node(L, cal)->a, depth + 1));
            first = 1;
        }
        uint32_t na = ast_list_len(L->ast, n->b);
        const NodeId *args = ast_list(L->ast, n->b);
        for (uint32_t i = 0; i < na && first + i < np; i++) {
            NodeId x = args[i];
            if (type_fn_param_mode(c, sig, first + i) == PM_MOVE
                || type_class(c, ntype(L, node(L, x)->kind == N_MUT_ARG ? node(L, x)->a : x)) == TC_PLAIN)
                continue;
            best = root_max(best, spawn_temp_root(L, x, depth + 1));
        }
        return best;
    }
    default:
        return UINT32_MAX;
    }
}

/* Argument a of a spawned call, for a parameter of type pt in mode pm. */
static void spawn_check_arg(Lower *L, NodeId a, TypeId pt, ParamMode pm, Res sr)
{
    Compiler *c = L->c;
    NodeId inner = node(L, a)->kind == N_MUT_ARG ? node(L, a)->a : a;
    TypeId at = ntype(L, inner);
    TypeKind pk = type_kind(c, type_underlying(c, pt));
    NodeId x = inner;
    while (node(L, x)->kind == N_PAREN)
        x = node(L, x)->a;
    Res xr = L->cb->node_res[x];
    /* A module-level variable is never lent (7.3). */
    if ((xr.kind == RES_DECL || (node(L, x)->kind == N_MEMBER && xr.kind == RES_DECL)) && pm == PM_MUT) {
        DeclKind dk = (DeclKind)decl_get(c, xr.id)->kind;
        if (dk == DK_VAR || dk == DK_TASK_LOCAL) {
            diag_at(c, L->ast, a, "task-lend-escapes", "a module-level variable is never lent to a task, and a "
                    "`mut` argument needs a place lent (11.2)");
            return;
        }
    }
    if (pm == PM_MOVE || pk == TY_DYN)
        return;
    if (pm == PM_BORROW && type_class(c, pt) != TC_SECOND_CLASS)
        return;                         /* lent, or moved or copied */
    if (spawn_copies(c, pt, pm))
        return;
    uint32_t root = spawn_root(L, inner);
    if (root == UINT32_MAX && type_class(c, at) == TC_SECOND_CLASS)
        root = spawn_temp_root(L, inner, 0);   /* a temporary view or slice: what it is made from */
    if (root == UINT32_MAX)
        return;                         /* a value: moved into the task */
    spawn_lend_error(L, a, root, sr);
}

/* The argument rules of a spawned call e (11.2). */
static void spawn_checks(Lower *L, NodeId e, Res sr)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    NodeId callee = n->a;
    Res r = L->cb->node_res[callee];
    uint32_t na = ast_list_len(L->ast, n->b);
    const NodeId *args = ast_list(L->ast, n->b);
    bool direct = r.kind == RES_METHOD
                  || (r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN && node(L, callee)->kind != N_PAREN);
    TypeId sig;
    uint32_t first = 0;
    if (direct) {
        sig = decl_get(c, r.id)->type;
        if (r.aux)
            sig = type_subst(c, sig, r.id, type_list(c, r.aux), type_list_len(c, r.aux));
        if (r.kind == RES_METHOD) {
            NodeId cal = node(L, callee)->kind == N_INDEX ? node(L, callee)->a : callee;
            spawn_check_arg(L, node(L, cal)->a, type_fn_param(c, sig, 0), type_fn_param_mode(c, sig, 0), sr);
            first = 1;
        }
    } else {
        sig = ntype(L, callee);
        if (type_kind(c, sig) == TY_SHARED && type_kind(c, type_get(c, sig)->a) == TY_FN) {
            sig = type_get(c, sig)->a;
        } else {
            return;
        }
    }
    uint32_t np = type_fn_param_count(c, sig);
    for (uint32_t i = 0; i < na && first + i < np; i++)
        spawn_check_arg(L, args[i], type_fn_param(c, sig, first + i), type_fn_param_mode(c, sig, first + i), sr);
}

/* The spawn of the call whose operands are ops: the call, made by a new
 * task, with the `stack` option and the scope's handle as two more
 * operands. Into a scope of this body, the handle is lent mutably, so the
 * borrow checker keeps every loan of the arguments live in it until the
 * scope exits (bhop_task_scope_end). */
static KirOperand spawn_finish(Lower *L, NodeId sp, KirOperand *ops, uint32_t nops)
{
    Compiler *c = L->c;
    Res sr = L->cb->node_res[sp];
    TypeId tt = ntype(L, sp);
    KirOperand stack = usize_const(L, 0);
    const Node *sn = node(L, sp);
    for (uint32_t i = 0; i < ast_list_len(L->ast, sn->a); i++) {
        const Node *on = node(L, ast_list(L->ast, sn->a)[i]);
        if (on->b && !strcmp(sym_text(&c->names, on->a), "stack"))
            stack = stable(L, value(L, on->b), on->b);
    }
    ops[nops++] = stack;
    KirPlace hp = local_place(L, sr.id);
    if ((sr.aux & (SPF_MOVED | SPF_LIT)) || L->spawn_quiet) {
        ops[nops++] = kir_copy(hp);
    } else {
        KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, hp.type, true), .place = hp };
        ops[nops++] = to_temp(L, ref, sp);
    }
    KirRvalue rv = rv_ops(L, KR_CALL, tt, ops, nops);
    rv.flags |= KRF_SPAWN;
    rv.op = (uint16_t)sr.aux;
    if (!c->generic_trial) {
        lower_spawn_glue(c, L->kp, tt, sr.aux);
        /* The task destroys the copies it was given for borrowed
         * parameters (cgen.c, emit_spawn). */
        for (uint32_t i = 1; i + 2 < nops; i++)
            drop_glue(L, ops[i].type, 0);
    }
    LocalId t = result_temp(L, tt, sp);
    assign(L, kir_place_local(L->b, t), rv, span(L, sp));
    return kir_copy(kir_place_local(L->b, t));
}

KirOperand lower_call(Lower *L, NodeId e);

KirOperand lower_spawn(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    Res sr = L->cb->node_res[e];
    NodeId call = node(L, e)->b;
    uint32_t errs = c->error_count;
    L->checking_spawn = e;
    spawn_checks(L, call, sr);
    /* After an error the handle is not lent, so the loans reported are
     * not reported again by the borrow checker. */
    if (c->error_count != errs)
        L->spawn_quiet = true;
    L->spawn = e;
    KirOperand r = lower_call(L, call);
    L->spawn_quiet = false;
    return r;
}

/* A call through a closure parameter of a kernel closure specialization
 * (DESIGN 7.11): the closure bound to that parameter, called directly, or 0. */
static InstId bound_closure(Lower *L, NodeId a, TypeId fty)
{
    Compiler *c = L->c;
    const CheckedBody *cb = L->cb;
    if (L->b->closure || !cb->fn)
        return 0;
    const Decl *dp = decl_get(c, cb->fn);
    if (cb->ntargs <= dp->ntparams)
        return 0;
    while (node(L, a)->kind == N_PAREN)
        a = node(L, a)->a;
    Res r = cb->node_res[a];
    if (node(L, a)->kind != N_NAME || r.kind != RES_LOCAL || r.id >= cb->locals.len)
        return 0;
    const LocalInfo *li = &cb->locals.items[r.id];
    if (!li->is_param || li->param_index >= dp->count)
        return 0;
    uint32_t j = 0;
    for (uint32_t i = 0; i < li->param_index; i++) {
        const Param *p = decl_param(c, cb->fn, i);
        j += p->mode == PM_BORROW && type_kind(c, p->type) == TY_FN;
    }
    const Param *p = decl_param(c, cb->fn, li->param_index);
    if (p->mode != PM_BORROW || type_kind(c, p->type) != TY_FN || dp->ntparams + j >= cb->ntargs)
        return 0;
    TypeId ca = cb->args[dp->ntparams + j];
    if (type_kind(c, ca) != TY_CLOSARG)
        return 0;
    const Type *t = type_get(c, ca);
    if (t->n == CLOSARG_FN)
        return kir_instance(c, L->kp, t->a, NULL, 0);
    uint32_t nl = type_list_len(c, ca);
    const TypeId *l = nl ? type_list(c, ca) : NULL;
    InstId parent = kir_instance(c, L->kp, t->a, l, nl);
    return kir_closure_ref(c, L->kp, t->a, 0, parent, (uint32_t)t->n, fty);
}


/* ---- The copy resolution of 7.3 (memcheck.c) ------------------------------------------ */

/* A copy of place p into a new temporary: a counted value is retained,
 * and the temporary owns it until the end of the statement. */
static LocalId copy_to_temp(Lower *L, KirPlace p, NodeId at)
{
    bool counted = managed(L, p.type);
    LocalId t = counted ? owning_temp(L, p.type, at) : temp(L, p.type, at);
    KirRvalue rv = rv_use(L, kir_copy(p));
    if (counted)
        rv.flags |= KRF_RETAIN;
    assign(L, kir_place_local(L->b, t), rv, span(L, at));
    return t;
}

/* The operand e of a `match`, an `if let` or a `for` that 7.4 copies when
 * the statement begins (MC_SNAP): the copy, made once. */
KirPlace snapshot(Lower *L, NodeId e)
{
    uint32_t t;
    if (!u32map_get(&L->snaps, e, &t)) {
        L->snapping = true;
        KirPlace p;
        if (!lower_place_auto(L, e, &p))
            p = place_of(L, e);
        L->snapping = false;
        t = copy_to_temp(L, p, e);
        u32map_put(&L->c->arena, &L->snaps, e, t);
        if (memcheck_flags(L->c, L->cb, e) & MC_SNAP_BACK)
            vec_push(KIR_AR(L->c), &L->defers, ((DeferEntry){ .back = t, .back_place = p, .node = e }));
    }
    return kir_place_local(L->b, t);
}

/* Argument a for parameter p, at operand slot `slot`, when 7.3 copies it
 * (memcheck_flags): a module-level variable, copied when the call is made
 * (mem_call_made); a read operand of a counted value, retained into a
 * temporary when it is fixed (a plain one is copied by borrow_arg); a
 * `mut` operand, copied into a temporary when it is fixed and written
 * back after the call (mem_call_done). Sets *done when it lowered a. */
static KirOperand mem_arg(Lower *L, NodeId a, const Param *p, uint32_t slot, bool recv, bool *done)
{
    Compiler *c = L->c;
    *done = false;
    uint32_t f = memcheck_flags(c, L->cb, a);
    if (!(f & (MC_COPY | MC_GLOBAL)) || c->generic_trial)
        return (KirOperand){ 0 };
    bool marker = node(L, a)->kind == N_MUT_ARG;
    NodeId x = marker ? node(L, a)->a : a;
    bool mut = (marker || recv) && p->mode == PM_MUT;
    if (f & MC_GLOBAL) {
        if (p->mode != PM_BORROW && !mut)
            return (KirOperand){ 0 };
        MemCopy mc = { .slot = slot, .x = x, .global = true, .mut = mut };
        vec_push(&c->arena, &L->mem_copies, mc);
        *done = true;
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    }
    if (mut) {
        int was = L->reloc_mode;
        L->reloc_mode = 1;
        KirPlace pl = place_of(L, x);
        L->reloc_mode = was;
        LocalId t = copy_to_temp(L, pl, x);
        KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, p->type, true),
                         .place = kir_place_local(L->b, t) };
        MemCopy mc = { .slot = slot, .x = x, .t = t, .mut = true };
        vec_push(&c->arena, &L->mem_copies, mc);
        *done = true;
        return to_temp(L, rv, a);
    }
    if (p->mode == PM_BORROW && !marker && managed(L, ntype(L, x))) {
        KirPlace pl = place_of(L, x);
        LocalId t = copy_to_temp(L, pl, x);
        *done = true;
        return borrow_arg(L, kir_copy(kir_place_local(L->b, t)), a);
    }
    return (KirOperand){ 0 };
}

/* The call is made: the module-level variables among its arguments,
 * mem_copies[from ..], are copied now (7.3). */
static void mem_call_made(Lower *L, uint32_t from, KirOperand *ops)
{
    Compiler *c = L->c;
    for (uint32_t i = from; i < L->mem_copies.len; i++) {
        MemCopy *mc = &L->mem_copies.items[i];
        if (!mc->global)
            continue;
        KirPlace g = place_of(L, mc->x);
        mc->t = copy_to_temp(L, g, mc->x);
        if (mc->mut) {
            KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, g.type, true),
                             .place = kir_place_local(L->b, mc->t) };
            ops[mc->slot] = to_temp(L, rv, mc->x);
        } else {
            ops[mc->slot] = kir_copy(kir_place_local(L->b, mc->t));
        }
    }
}

/* The call returned: the copies of its `mut` operands are written back in
 * argument order, each place located again with the indices fixed at the
 * call (7.3). */
static void mem_call_done(Lower *L, uint32_t from)
{
    for (uint32_t i = from; i < L->mem_copies.len; i++) {
        MemCopy mc = L->mem_copies.items[i];
        if (!mc.mut)
            continue;
        int was = L->reloc_mode;
        L->reloc_mode = mc.global ? was : 2;
        KirPlace p = place_of(L, mc.x);
        L->reloc_mode = was;
        Span s = span(L, mc.x);
        if (needs_drop(L, p.type))
            drop_place(L, p, 0, s);
        assign(L, p, rv_use(L, needs_drop(L, p.type) ? kir_move(kir_place_local(L->b, mc.t))
                                                    : kir_copy(kir_place_local(L->b, mc.t))), s);
    }
    L->mem_copies.len = from;
}

KirOperand lower_call(Lower *L, NodeId e)
{
    Compiler *c = L->c;
    const Node *n = node(L, e);
    uint32_t na = ast_list_len(L->ast, n->b);
    const uint32_t *args = ast_list(L->ast, n->b);
    Res r = L->cb->node_res[n->a];
    Span s = span(L, e);
    TypeId rt = ntype(L, e);
    uint32_t mem_from = L->mem_copies.len;
    /* A spawned call (lower_spawn): its arguments go to a new task. */
    NodeId sp = L->spawn;
    L->spawn = 0;
    if (sp && (r.kind == RES_BUILTIN || r.kind == RES_TYPE || r.kind == RES_BUILTIN_METHOD
               || r.kind == RES_DYN_METHOD)) {
        not_implemented(c, L->ast, e, "a `spawn` of a built-in function or of a method of a `dyn` value");
        return kir_const(c, L->b, ntype(L, sp), (ConstValue){ 0 });
    }
    if (r.kind == RES_DECL && !sp && na == 1 && std_free_fn(L, r.id, "try_as"))
        return lower_try_as(L, e, args[0]);
    if (r.kind == RES_BUILTIN) {
        switch (r.id) {
        case BI_WORKGROUP_BARRIER: {
            KirStmt st = { .kind = KS_BARRIER, .span = span(L, e) };
            kir_push(c, L->b, L->bb, st);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_SUBGROUP_BARRIER: {
            KirRvalue rv = rv_ops(L, KR_GPU_OP, TY_VOID, NULL, 0);
            rv.op = (uint16_t)KG_SUBGROUP_BARRIER;
            LocalId dst = temp(L, TY_VOID, e);
            assign(L, kir_place_local(L->b, dst), rv, span(L, e));
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_WORKGROUP_SUM: case BI_WORKGROUP_MAX: case BI_WORKGROUP_MIN:
        case BI_SUBGROUP_SUM: case BI_SUBGROUP_MAX: case BI_SUBGROUP_MIN:
        case BI_SUBGROUP_BROADCAST: case BI_SUBGROUP_COUNT: case BI_SUBGROUP_PREFIX_COUNT:
        case BI_WORKGROUP_ID_X: case BI_WORKGROUP_ID_Y: case BI_WORKGROUP_ID_Z:
        case BI_WORKGROUP_LOCAL_ID_X: case BI_WORKGROUP_LOCAL_ID_Y: case BI_WORKGROUP_LOCAL_ID_Z:
        case BI_WORKGROUP_LOCAL_INDEX:
        case BI_WORKGROUP_SIZE_X: case BI_WORKGROUP_SIZE_Y: case BI_WORKGROUP_SIZE_Z:
        case BI_SUBGROUP_LANE: case BI_SUBGROUP_INDEX: case BI_SUBGROUP_SIZE: case BI_WORKGROUP_SUBGROUP_COUNT:
        case BI_SUBGROUP_MMA:
        case BI_TILE_ZERO: case BI_TILE_FILL: case BI_TILE_LOAD: case BI_TILE_LOAD_T:
        case BI_TILE_LOAD_OR: case BI_TILE_LOAD_T_OR:
        case BI_TILE_LOAD_PACKED: case BI_TILE_LOAD_T_PACKED: {
            KirGpuOp gop = KG_SUBGROUP_SUM;
            switch (r.id) {
            case BI_SUBGROUP_SUM: gop = KG_SUBGROUP_SUM; break;
            case BI_SUBGROUP_MAX: gop = KG_SUBGROUP_MAX; break;
            case BI_SUBGROUP_MIN: gop = KG_SUBGROUP_MIN; break;
            case BI_SUBGROUP_BROADCAST: gop = KG_SUBGROUP_BROADCAST; break;
            case BI_SUBGROUP_COUNT: gop = KG_SUBGROUP_COUNT; break;
            case BI_SUBGROUP_PREFIX_COUNT: gop = KG_SUBGROUP_PREFIX_COUNT; break;
            case BI_WORKGROUP_SUM: gop = KG_WORKGROUP_SUM; break;
            case BI_WORKGROUP_MAX: gop = KG_WORKGROUP_MAX; break;
            case BI_WORKGROUP_MIN: gop = KG_WORKGROUP_MIN; break;
            case BI_WORKGROUP_ID_X: gop = KG_WG_ID_X; break;
            case BI_WORKGROUP_ID_Y: gop = KG_WG_ID_Y; break;
            case BI_WORKGROUP_ID_Z: gop = KG_WG_ID_Z; break;
            case BI_WORKGROUP_LOCAL_ID_X: gop = KG_WG_LOCAL_ID_X; break;
            case BI_WORKGROUP_LOCAL_ID_Y: gop = KG_WG_LOCAL_ID_Y; break;
            case BI_WORKGROUP_LOCAL_ID_Z: gop = KG_WG_LOCAL_ID_Z; break;
            case BI_WORKGROUP_LOCAL_INDEX: gop = KG_WG_LOCAL_INDEX; break;
            case BI_WORKGROUP_SIZE_X: gop = KG_WG_SIZE_X; break;
            case BI_WORKGROUP_SIZE_Y: gop = KG_WG_SIZE_Y; break;
            case BI_WORKGROUP_SIZE_Z: gop = KG_WG_SIZE_Z; break;
            case BI_SUBGROUP_LANE: gop = KG_SG_LANE; break;
            case BI_SUBGROUP_INDEX: gop = KG_SG_INDEX; break;
            case BI_WORKGROUP_SUBGROUP_COUNT: gop = KG_WG_SUBGROUP_COUNT; break;
            case BI_SUBGROUP_SIZE: gop = KG_SG_SIZE; break;
            case BI_SUBGROUP_MMA: gop = KG_TILE_MMA; break;
            case BI_TILE_ZERO: gop = KG_TILE_ZERO; break;
            case BI_TILE_FILL: gop = KG_TILE_FILL; break;
            case BI_TILE_LOAD: gop = KG_TILE_LOAD; break;
            case BI_TILE_LOAD_T: gop = KG_TILE_LOAD_T; break;
            case BI_TILE_LOAD_OR: gop = KG_TILE_LOAD_OR; break;
            case BI_TILE_LOAD_T_OR: gop = KG_TILE_LOAD_T_OR; break;
            case BI_TILE_LOAD_PACKED: gop = KG_TILE_LOAD_PACKED; break;
            case BI_TILE_LOAD_T_PACKED: gop = KG_TILE_LOAD_T_PACKED; break;
            default: break;
            }
            KirOperand ops[6];
            for (uint32_t i = 0; i < na && i < 6; i++)
                ops[i] = value(L, args[i]);
            TypeId rt = ntype(L, e);
            KirRvalue rv = rv_ops(L, KR_GPU_OP, rt, ops, na);
            rv.op = (uint16_t)gop;
            LocalId dst = temp(L, rt, e);
            assign(L, kir_place_local(L->b, dst), rv, span(L, e));
            return kir_copy(kir_place_local(L->b, dst));
        }
        case BI_KPRINT: {
            Sym fmt = L->cb->node_const[args[0]].str;
            bool direct = !has_spec(c, fmt);
            for (uint32_t i = 1; i < na && direct; i++)
                direct = kprint_direct(c, ntype(L, args[i]), 0);
            if (!direct) {
                /* Specifications or user types: formatted by the runtime,
                 * as `io.print` formats (std.md 5). */
                TypeId dt = type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false);
                TypeId at_type = type_array(c, dt, na > 1 ? na - 1 : 1);
                KirOperand *ops = arena_alloc(KIR_AR(c), (na + 1) * sizeof *ops);
                for (uint32_t i = 1; i < na; i++)
                    ops[i - 1] = to_dyn(L, args[i], stable(L, value(L, args[i]), args[i]), dt);
                LocalId arr = temp(L, at_type, e);
                if (na > 1)
                    assign(L, kir_place_local(L->b, arr), rv_ops(L, KR_AGGREGATE, at_type, ops, na - 1), s);
                KirOperand bounds[2] = { usize_const(L, 0), usize_const(L, na - 1) };
                KirRvalue rv = rv_ops(L, KR_SLICE, type_slice(c, dt, false), bounds, 2);
                rv.place = kir_place_local(L->b, arr);
                KirOperand rops[2] = { value(L, args[0]), to_temp(L, rv, e) };
                runtime_call(L, "bhop_kprint_fmt", rops, 2, e);
                return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
            }
            KirOperand *ops = arena_alloc(KIR_AR(c), (na + 1) * sizeof *ops);
            for (uint32_t i = 1; i < na; i++)
                ops[i - 1] = stable(L, value(L, args[i]), args[i]);
            KirStmt st = { .kind = KS_KPRINT, .format = L->cb->node_const[args[0]].str, .span = s };
            st.first_op = kir_operands(c, L->b, ops, na - 1);
            st.nops = na - 1;
            kir_push(c, L->b, L->bb, st);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_FMT_SPEC_PART: {
            /* bhop_fmt_spec_part(&f, i, &out) (std/fmt). */
            KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_FORMATTER, true) };
            ref.place = place_of(L, args[0]);
            KirOperand fo = to_temp(L, ref, args[0]);
            KirOperand part = stable(L, value(L, args[1]), args[1]);
            LocalId out = temp(L, TY_U32, e);
            assign(L, kir_place_local(L->b, out), rv_use(L, kir_const(c, L->b, TY_U32, (ConstValue){ .kind = CV_INT })), s);
            KirRvalue oref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_U32, true) };
            oref.place = kir_place_local(L->b, out);
            KirOperand ops[3] = { fo, part, to_temp(L, oref, e) };
            runtime_call(L, "bhop_fmt_spec_part", ops, 3, e);
            return kir_copy(kir_place_local(L->b, out));
        }
        case BI_YIELD:
            runtime_call(L, "bhop_yield", NULL, 0, e);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        case BI_SET_PINNED_LIMIT: {
            KirOperand o = stable(L, value(L, args[0]), args[0]);
            runtime_call(L, "bhop_set_pinned_limit", &o, 1, e);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_ATOMIC_LOAD: case BI_ATOMIC_STORE: case BI_ATOMIC_SWAP:
        case BI_ATOMIC_FETCH_ADD: case BI_ATOMIC_CAS: case BI_ATOMIC_FENCE: {
            /* std/atomic dispatches the public Ordering to literal memory orders.
             * Keep them as immediates: C atomics require compile-time orders. */
            uint32_t count = na - (r.id == BI_ATOMIC_CAS ? 2 : 1);
            KirOperand ops[3];
            for (uint32_t i = 0; i < count; i++)
                ops[i] = stable(L, value(L, args[i]), args[i]);
            KirRvalue rv = rv_ops(L, KR_ATOMIC, rt, ops, count);
            rv.op = r.id;
            for (uint32_t i = count; i < na; i++) {
                ConstValue order = L->cb->node_const[args[i]];
                if (order.kind != CV_INT || order.mag > 4) {
                    diag_at(c, L->ast, args[i], "type-mismatch", "atomic ordering must be a constant in 0..=4");
                    break;
                }
                rv.aux |= (uint32_t)order.mag << (8 * (i - count));
            }
            return to_temp(L, rv, e);
        }
        case BI_EXPECT_BOOL_RAW: {
            KirOperand cond = lower_expr(L, args[0]);
            (void)lower_expr(L, args[1]);
            return cond;
        }
        case BI_SELECT_UNPREDICTABLE_RAW: {
            KirOperand cond = lower_expr(L, args[0]);
            KirOperand vt = lower_expr(L, args[1]);
            KirOperand vf = lower_expr(L, args[2]);
            TypeId rt = vt.type;
            LocalId out = temp(L, rt, e);
            BlockId bt = lower_new_block(L);
            BlockId bf = lower_new_block(L);
            BlockId bj = lower_new_block(L);
            branch(L, cond, bt, bf, s);
            L->bb = bt;
            assign(L, kir_place_local(L->b, out), rv_use(L, vt), s);
            go(L, bj, s);
            L->bb = bf;
            assign(L, kir_place_local(L->b, out), rv_use(L, vf), s);
            go(L, bj, s);
            L->bb = bj;
            return kir_copy(kir_place_local(L->b, out));
        }
        case BI_PENDING: {
            /* A body that code generation writes (DESIGN.md 7.2): named
             * `bhop_x:Type.method` after the function; aux is the drop
             * glue of the first type argument. */
            const KirInstance *in = &L->kp->instances.items[L->b->inst];
            if (error_member(L, in->fn, "from")) {
                /* `Error.from(e)`: the conversion of `try` and `fail` (9.5). */
                KirOperand ev = kir_copy(kir_place_local(L->b, 1));
                ev = convert_error_res(L, e, (Res){ .kind = RES_TYPE }, ev, TY_ANYERROR);
                assign(L, kir_place_local(L->b, 0), rv_use(L, ev), s);
                do_return(L, DM_NORMAL, e);
                dead_block(L);
                return kir_const(c, L->b, TY_NEVER, (ConstValue){ 0 });
            }
            const Decl *fd = decl_get(c, in->fn);
            char nb[200];
            snprintf(nb, sizeof nb, "bhop_x:%s%s%s",
                     fd->owner ? sym_text(&c->names, decl_get(c, fd->owner)->name) : "", fd->owner ? "." : "",
                     sym_text(&c->names, fd->name));
            uint32_t aux = in->ntargs && !c->generic_trial ? drop_glue(L, in->targs[0], 0) : 0;
            runtime_call_aux(L, nb, NULL, 0, e, aux);
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
            dead_block(L);
            return kir_const(c, L->b, TY_NEVER, (ConstValue){ 0 });
        }
        case BI_CLOCK_NS: {
            /* bhop_clock_ns(&r). */
            TypeId rt = r.id == BI_CLOCK_NS ? TY_I64 : TY_U64;
            LocalId out = temp(L, rt, e);
            assign(L, kir_place_local(L->b, out), rv_use(L, kir_const(c, L->b, rt, (ConstValue){ .kind = CV_INT })), s);
            KirRvalue oref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, rt, true) };
            oref.place = kir_place_local(L->b, out);
            KirOperand o = to_temp(L, oref, e);
            runtime_call(L, "bhop_clock_ns", &o, 1, e);
            return kir_copy(kir_place_local(L->b, out));
        }
        case BI_SLEEP_NS: case BI_IS_CANCELLED: {
            /* bhop_sleep_into(ns, &cancelled), bhop_is_cancelled_into(&r). */
            LocalId out = temp(L, TY_BOOL, e);
            assign(L, kir_place_local(L->b, out), rv_use(L, kir_const(c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL })), s);
            KirRvalue oref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_BOOL, true) };
            oref.place = kir_place_local(L->b, out);
            KirOperand ops[2];
            uint32_t no = 0;
            if (r.id == BI_SLEEP_NS)
                ops[no++] = stable(L, value(L, args[0]), args[0]);
            ops[no++] = to_temp(L, oref, e);
            runtime_call(L, r.id == BI_SLEEP_NS ? "bhop_sleep_into" : "bhop_is_cancelled_into", ops, no, e);
            return kir_copy(kir_place_local(L->b, out));
        }
        case BI_IO_PRINT: case BI_IO_EPRINT: {
            KirOperand fmt = stable(L, value(L, args[0]), args[0]);
            KirOperand ops[2] = { fmt, stable(L, value(L, args[1]), args[1]) };
            runtime_call(L, r.id == BI_IO_PRINT ? "bhop_io_print" : "bhop_io_eprint", ops, 2, e);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_BUF_NULL:
            return kir_const(c, L->b, rt, zero_value(c, rt));
        case BI_BUF_REALLOC: case BI_BUF_FREE: case BI_BUF_READ: case BI_BUF_WRITE: case BI_BUF_MOVE:
        case BI_BUF_DROP: case BI_BUF_NEEDS_DROP: case BI_BUF_IS_NULL: case BI_BUF_ADDR: case BI_BUF_SLICE: case BI_BUF_SLICE_MUT: case BI_STR_BYTES:
        case BI_FROM_UTF8_UNCHECKED: case BI_FMT_STR: case BI_FMT_APPEND: case BI_STR_TAKE_BYTES: case BI_BUF_WRITE_ARRAY: case BI_BUF_CLONE_FROM:
        case BI_CASE_MAP:
            return lower_std_builtin(L, e, (Builtin)r.id, args);
        case BI_ARRAY_FROM_OPTIONAL: {
            /* Only derivation can name this builtin. The decoder fills
             * every staged optional before reaching it, so extraction
             * cannot fail. Like array cloning, build into an unowned
             * temporary and give the complete array an owner at the end.
             * This keeps generated source and KIR independent of N. */
            KirOperand src = own(L, args[0], value(L, args[0]));
            LocalId staged = owning_temp(L, src.type, e);
            KirPlace sp = kir_place_local(L->b, staged);
            assign(L, sp, rv_use(L, src), s);
            TypeId ot = type_elem(c, src.type), et = type_elem(c, ot);
            LocalId acc = temp(L, rt, e), il = temp(L, TY_I64, e);
            KirPlace ip = kir_place_local(L->b, il);
            assign(L, ip, rv_use(L, usize_const(L, 0)), s);
            BlockId head = lower_new_block(L), body = lower_new_block(L), done = lower_new_block(L);
            go(L, head, s);
            L->bb = head;
            KirOperand lops[2] = { kir_copy(ip), usize_const(L, type_get(c, rt)->n) };
            KirRvalue lt = rv_ops(L, KR_BINARY, TY_BOOL, lops, 2);
            lt.op = BOP_LT;
            branch(L, to_temp(L, lt, e), body, done, s);
            L->bb = body;
            KirPlace op = kir_place_project(c, L->b, sp, (KirProj){ .kind = KP_INDEX, .a = il }, ot);
            KirPlace vp = kir_place_project(c, L->b, op, (KirProj){ .kind = KP_OPT_VALUE }, et);
            KirPlace dst = kir_place_project(c, L->b, kir_place_local(L->b, acc),
                                             (KirProj){ .kind = KP_INDEX, .a = il }, et);
            assign(L, dst, rv_use(L, kir_copy(vp)), s);
            assign(L, op, rv_ops(L, KR_OPT_NULL, ot, NULL, 0), s);
            KirOperand iops[2] = { kir_copy(ip), usize_const(L, 1) };
            KirRvalue inc = rv_ops(L, KR_BINARY, TY_I64, iops, 2);
            inc.op = BOP_ADD;
            assign(L, ip, inc, s);
            go(L, head, s);
            L->bb = done;
            LocalId out = result_temp(L, rt, e);
            assign(L, kir_place_local(L->b, out), rv_use(L, kir_move(kir_place_local(L->b, acc))), s);
            return kir_move(kir_place_local(L->b, out));
        }
        case BI_TAKE: case BI_REPLACE: {
            /* The value moves out of the place into a temporary that owns
             * it, and the zero value or v moves in; nothing is destroyed
             * (7.2). */
            KirPlace p = place_of(L, ast_node(L->ast, args[0])->a);
            /* A `mut` argument, like any other (4.7), though it is
             * lowered by value. */
            packed_ref(L, p, p.type, args[0]);
            KirOperand in;
            if (r.id == BI_TAKE)
                in = own(L, e, const_operand(L, rt, zero_value(c, rt), e, 0));
            else
                in = stable(L, own(L, args[1], value(L, args[1])), args[1]);
            LocalId out = result_temp(L, rt, e);
            assign(L, kir_place_local(L->b, out), rv_use(L, kir_copy(p)), s);
            assign(L, p, rv_use(L, in), s);
            return kir_copy(kir_place_local(L->b, out));
        }
        case BI_SWAP: {
            /* The two values trade places; nothing is destroyed (5.10). */
            KirPlace p0 = place_of(L, ast_node(L->ast, args[0])->a);
            packed_ref(L, p0, p0.type, args[0]);
            KirPlace p1 = place_of(L, ast_node(L->ast, args[1])->a);
            packed_ref(L, p1, p1.type, args[1]);
            LocalId tmp = temp(L, p0.type, e);
            assign(L, kir_place_local(L->b, tmp), rv_use(L, kir_copy(p0)), s);
            assign(L, p0, rv_use(L, kir_copy(p1)), s);
            assign(L, p1, rv_use(L, kir_copy(kir_place_local(L->b, tmp))), s);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_UNSHARE: {
            /* `unshare(s)` (7.7): the value moved out of the object when s
             * is its last handle, the object freed without destroying it;
             * otherwise a clone, and s released. */
            KirOperand h = own(L, args[0], value(L, args[0]));
            if (h.kind != KO_MOVE || h.place.base_kind != KB_LOCAL || h.place.nproj) {
                LocalId ht = owning_temp(L, h.type, args[0]);
                assign(L, kir_place_local(L->b, ht), rv_use(L, h), s);
                h = kir_move(kir_place_local(L->b, ht));
            }
            KirPlace hp = h.place;
            LocalId lf = temp(L, TY_BOOL, e);
            assign(L, kir_place_local(L->b, lf), rv_use(L, kir_const(c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL })),
                   s);
            KirRvalue lref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_BOOL, true),
                               .place = kir_place_local(L->b, lf) };
            KirOperand lops[2] = { kir_copy(hp), to_temp(L, lref, e) };
            runtime_call(L, "bhop_unshare_last", lops, 2, e);
            LocalId res = result_temp(L, rt, e);
            BlockId yes = lower_new_block(L), no = lower_new_block(L), join = lower_new_block(L);
            branch(L, kir_copy(kir_place_local(L->b, lf)), yes, no, s);
            L->bb = yes;
            assign(L, kir_place_local(L->b, res), rv_use(L, kir_copy(deref_place(L, hp, e))), s);
            runtime_call(L, "bhop_unshare_free", &h, 1, e);
            go(L, join, s);
            L->bb = no;
            KirOperand cv = clone_value(L, rt, deref_place(L, hp, e), e, 0);
            assign(L, kir_place_local(L->b, res), rv_use(L, cv), s);
            runtime_call(L, "bhop_ref_release", &h, 1, e);
            go(L, join, s);
            L->bb = join;
            return kir_move(kir_place_local(L->b, res));
        }
        case BI_SHARE: {
            /* A new counted object holding the value, moved in (7.7). */
            KirOperand v = stable(L, own(L, args[0], value(L, args[0])), args[0]);
            KirRvalue rv = rv_ops(L, KR_MANAGED, rt, &v, 1);
            rv.op = KM_NEW;
            rv.aux = drop_glue(L, type_elem(c, rt), 0);
            return to_temp(L, rv, e);
        }
        case BI_PTR_OF: {
            /* The address of the place (13.1); a raw pointer keeps no
             * borrow. */
            bool mut = node(L, args[0])->kind == N_MUT_ARG;
            NodeId x = mut ? node(L, args[0])->a : args[0];
            KirPlace p;
            if (mut) {
                p = place_of(L, x);
            } else {
                /* A place itself, read only: `ptr_of(arr[0])` points
                 * into arr (13.1); a value, into a temporary. */
                bool was = L->reading;
                L->reading = true;
                bool pl = lower_place(L, x, &p);
                L->reading = was;
                if (!pl)
                    p = operand_place(L, stable(L, value(L, x), x), x);
            }
            KirRvalue ref = { .kind = KR_REF, .flags = mut ? KRF_MUT : 0, .type = type_borrow(c, p.type, mut),
                              .place = p };
            KirOperand v = to_temp(L, ref, e);
            return to_temp(L, rv_ops(L, KR_CAST, rt, &v, 1), e);
        }
        case BI_PTR_TO_INT: case BI_INT_TO_PTR: case BI_PTR_CAST: case BI_BITCAST:
        case BI_CSTR_FROM_PTR: case BI_VEC_FROM_ARRAY: {
            /* An address or the same bits, as another type (13.1, 3.3).
             * `ptr_of(&x)` keeps no borrow: a raw pointer is plain. */
            KirOperand v = value(L, args[0]);
            KirRvalue rv = rv_ops(L, KR_CAST, rt, &v, 1);
            rv.op = (r.id == BI_BITCAST || r.id == BI_VEC_FROM_ARRAY) ? KC_BITS : 0;
            return to_temp(L, rv, e);
        }
        case BI_REFINE_CHECK: {
            DeclId rd = (DeclId)r.aux;
            Decl *dp = decl_get(c, rd);
            Span sp = span(L, e);
            TypeId opt_ty = ntype(L, e);
            KirOperand val = stable(L, value(L, args[0]), args[0]);
            LocalId dst = temp(L, opt_ty, e);
            BlockId fail_bb = lower_new_block(L);
            BlockId join_bb = lower_new_block(L);
            lower_refinement_guard(L, val, rd, sp, fail_bb);
            KirOperand wrapped = val;
            if (wrapped.type != dp->type) {
                if (type_kind(c, dp->type) == TY_SLICE) {
                    wrapped.type = dp->type;
                } else {
                    wrapped = to_temp(L, rv_ops(L, KR_CAST, dp->type, &wrapped, 1), e);
                }
            }
            KirRvalue some_rv = rv_ops(L, KR_OPT_SOME, opt_ty, &wrapped, 1);
            assign(L, kir_place_local(L->b, dst), some_rv, sp);
            terminate(L, (KirTerm){ .kind = KT_GOTO, .target = join_bb, .span = sp });
            L->bb = fail_bb;
            KirRvalue none_rv = rv_use(L, kir_const(c, L->b, opt_ty, (ConstValue){ .kind = CV_AGGREGATE }));
            assign(L, kir_place_local(L->b, dst), none_rv, sp);
            terminate(L, (KirTerm){ .kind = KT_GOTO, .target = join_bb, .span = sp });
            L->bb = join_bb;
            return kir_copy(kir_place_local(L->b, dst));
        }
        case BI_REFINE_EDIT:
        case BI_REFINE_TRY_EDIT: {
            bool recoverable = (r.id == BI_REFINE_TRY_EDIT);
            DeclId rd = (DeclId)r.aux;
            Decl *dp = decl_get(c, rd);
            Span sp = span(L, e);
            NodeId inner = node(L, args[0])->a;
            KirPlace target = place_of(L, inner);
            uint32_t draft_ci = L->cb->node_res[e].id;
            TypeId draft_ty = type_underlying(c, dp->type);
            LocalId draft_l = kir_local(c, L->b, draft_ty, L->cb->locals.items[draft_ci].name, sp, true);
            L->lmap[draft_ci] = draft_l;
            KirOperand init_v = kir_copy(target);
            if (init_v.type != draft_ty)
                init_v = to_temp(L, rv_ops(L, KR_CAST, draft_ty, &init_v, 1), e);
            assign(L, kir_place_local(L->b, draft_l), rv_use(L, init_v), sp);
            const Node *blk = node(L, n->c);
            lower_block(L, blk->b);
            KirOperand draft_val = kir_copy(kir_place_local(L->b, draft_l));
            if (recoverable) {
                LocalId ok_l = temp(L, TY_BOOL, e);
                BlockId fail_bb = lower_new_block(L);
                BlockId join_bb = lower_new_block(L);
                lower_refinement_guard(L, draft_val, rd, sp, fail_bb);
                KirOperand commit_v = draft_val;
                if (commit_v.type != dp->type)
                    commit_v = to_temp(L, rv_ops(L, KR_CAST, dp->type, &commit_v, 1), e);
                assign(L, target, rv_use(L, commit_v), sp);
                assign(L, kir_place_local(L->b, ok_l), rv_use(L, bool_const(L, true)), sp);
                terminate(L, (KirTerm){ .kind = KT_GOTO, .target = join_bb, .span = sp });
                L->bb = fail_bb;
                assign(L, kir_place_local(L->b, ok_l), rv_use(L, bool_const(L, false)), sp);
                terminate(L, (KirTerm){ .kind = KT_GOTO, .target = join_bb, .span = sp });
                L->bb = join_bb;
                return kir_copy(kir_place_local(L->b, ok_l));
            } else {
                lower_refinement_guard(L, draft_val, rd, sp, 0);
                KirOperand commit_v = draft_val;
                if (commit_v.type != dp->type)
                    commit_v = to_temp(L, rv_ops(L, KR_CAST, dp->type, &commit_v, 1), e);
                assign(L, target, rv_use(L, commit_v), sp);
                return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
            }
        }
        case BI_DISPATCH: {
            Span sp = span(L, e);
            NodeId enc_inner = node(L, args[0])->kind == N_MUT_ARG ? node(L, args[0])->a : args[0];
            Res enc_r = L->cb->node_res[args[0]];
            DeclId enc_m = enc_r.id;
            TypeId enc_sig = decl_get(c, enc_m)->type;
            if (enc_r.aux)
                enc_sig = type_subst(c, enc_sig, enc_m, type_list(c, enc_r.aux), type_list_len(c, enc_r.aux));
            TypeId bufs_sl = type_fn_param(c, enc_sig, 2);
            TypeId bind_ty = type_elem(c, bufs_sl);
            DeclId kd = L->cb->node_res[args[1]].id;
            const Decl *kdp = decl_get(c, kd);
            KirOperand groups = stable(L, value(L, args[2]), args[2]);
            KirOperand wg = stable(L, value(L, args[3]), args[3]);
            uint32_t num_bufs = 0;
            uint64_t scalar_offs[64];
            uint64_t scalar_sz = 0, max_align = 1;
            uint32_t nscalars = 0;
            for (uint32_t pi = 0; pi < kdp->count; pi++) {
                TypeId pty = decl_param(c, kd, pi)->type;
                if (type_kind(c, pty) == TY_SLICE) {
                    num_bufs++;
                } else {
                    uint64_t sz = 0, al = 1;
                    type_layout(c, pty, &sz, &al);
                    if (al == 0) al = 1;
                    if (al > max_align) max_align = al;
                    uint64_t off = (scalar_sz + al - 1) & ~(al - 1);
                    if (nscalars < 64) scalar_offs[nscalars++] = off;
                    scalar_sz = off + sz;
                }
            }
            if (scalar_sz > 0)
                scalar_sz = (scalar_sz + max_align - 1) & ~(max_align - 1);
            TypeId buf_arr_ty = type_array(c, bind_ty, num_bufs ? num_bufs : 1);
            LocalId buf_arr = temp(L, buf_arr_ty, e);
            assign(L, kir_place_local(L->b, buf_arr), rv_use(L, kir_const(c, L->b, buf_arr_ty, zero_value(c, buf_arr_ty))), sp);
            TypeId arg_arr_ty = type_array(c, TY_U8, scalar_sz ? scalar_sz : 1);
            LocalId arg_arr = temp(L, arg_arr_ty, e);
            assign(L, kir_place_local(L->b, arg_arr), rv_use(L, kir_const(c, L->b, arg_arr_ty, zero_value(c, arg_arr_ty))), sp);
            uint32_t bi = 0, si = 0;
            for (uint32_t pi = 0; pi < kdp->count; pi++) {
                TypeId pty = decl_param(c, kd, pi)->type;
                NodeId an = args[4 + pi];
                NodeId inner = node(L, an)->kind == N_MUT_ARG ? node(L, an)->a : an;
                if (type_kind(c, pty) == TY_SLICE) {
                    KirOperand bval;
                    if (type_underlying(c, ntype(L, inner)) == type_underlying(c, bind_ty)) {
                        bval = value(L, inner);
                    } else {
                        TypeId bt = ntype(L, inner);
                        DeclId bd = type_decl(c, bt);
                        const Decl *bdp = decl_get(c, bd);
                        DeclId bg = bdp->generic ? bdp->generic : bd;
                        uint32_t bm = 0;
                        u32map_get(&decl_get(c, bg)->methods, intern(&c->names, "bind", 4), &bm);
                        uint32_t baux = bdp->generic ? type_tuple(c, bdp->targs, decl_get(c, bg)->ntparams) : 0;
                        Res br = { RES_METHOD, bm, baux };
                        KirOperand bself = lower_param_by_ref(c, bm, 0) ? lent_value(L, inner) : borrow_arg_(L, lent_value(L, inner), inner, true);
                        bval = method_call(L, br, &bself, 1, an);
                    }
                    LocalId idx = temp(L, TY_I64, an);
                    assign(L, kir_place_local(L->b, idx), rv_use(L, usize_const(L, bi++)), span(L, an));
                    KirPlace slot = kir_place_project(c, L->b, kir_place_local(L->b, buf_arr), (KirProj){ .kind = KP_INDEX, .a = idx }, bind_ty);
                    assign(L, slot, rv_use(L, bval), span(L, an));
                } else {
                    KirOperand sval = stable(L, value(L, inner), inner);
                    LocalId off_l = temp(L, TY_I64, an);
                    assign(L, kir_place_local(L->b, off_l), rv_use(L, usize_const(L, scalar_offs[si++])), span(L, an));
                    KirPlace bp = kir_place_project(c, L->b, kir_place_local(L->b, arg_arr), (KirProj){ .kind = KP_INDEX, .a = off_l }, TY_U8);
                    KirRvalue pref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_U8, true), .place = bp };
                    KirOperand pu8 = to_temp(L, pref, an);
                    TypeId p_s = type_ptr(c, pty, false);
                    KirOperand ps = to_temp(L, rv_ops(L, KR_CAST, p_s, &pu8, 1), an);
                    KirPlace dp = kir_place_project(c, L->b, operand_place(L, ps, an), (KirProj){ .kind = KP_DEREF }, pty);
                    assign(L, dp, rv_use(L, sval), span(L, an));
                }
            }
            /* Slice buf_arr[0..num_bufs] and arg_arr[0..scalar_sz]. */
            KirOperand b_ops[2] = { usize_const(L, 0), usize_const(L, num_bufs) };
            KirRvalue bsl_rv = rv_ops(L, KR_SLICE, bufs_sl, b_ops, 2);
            bsl_rv.place = kir_place_local(L->b, buf_arr);
            KirOperand bsl = to_temp(L, bsl_rv, e);
            KirOperand a_ops[2] = { usize_const(L, 0), usize_const(L, scalar_sz) };
            KirRvalue asl_rv = rv_ops(L, KR_SLICE, type_slice(c, TY_U8, false), a_ops, 2);
            asl_rv.place = kir_place_local(L->b, arg_arr);
            KirOperand asl = to_temp(L, asl_rv, e);
            ConstValue kname_cv = { .kind = CV_STR, .str = kdp->name };
            KirOperand kname = kir_const(c, L->b, TY_STR, kname_cv);
            KirPlace enc_p = place_of(L, enc_inner);
            KirRvalue enc_ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, enc_p.type, true), .place = enc_p };
            KirOperand call_ops[6] = { to_temp(L, enc_ref, args[0]), kname, bsl, asl, groups, wg };
            return method_call(L, enc_r, call_ops, 6, e);
        }
        case BI_VOLATILE_LOAD: {
            KirOperand p = value(L, args[0]);
            KirRvalue rv = rv_ops(L, KR_LANES, rt, &p, 1);
            rv.op = KL_VOLATILE_LOAD;
            return to_temp(L, rv, e);
        }
        case BI_VOLATILE_STORE: {
            KirOperand p = stable(L, value(L, args[0]), args[0]);
            KirOperand v = value(L, args[1]);
            KirOperand ops[2] = { p, v };
            KirRvalue rv = rv_ops(L, KR_LANES, TY_VOID, ops, 2);
            rv.op = KL_VOLATILE_STORE;
            return to_temp(L, rv, e);
        }
        case BI_VEC_LOAD: {
            /* `vec[T, N].load(s, at)` (3.3): overflow-safe bounds check for
             * `at + N <= s.len()`, then a single unaligned load. */
            TypeId vu = type_underlying(c, rt);
            TypeId lane = type_elem(c, vu);
            uint64_t nlanes = type_get(c, vu)->n;
            Param sp = { .type = type_slice(c, lane, false), .mode = PM_BORROW };
            KirOperand s = stable(L, lower_arg(L, args[0], &sp), args[0]);
            KirOperand at = stable(L, value(L, args[1]), args[1]);
            KirOperand slen = to_temp(L, rv_ops(L, KR_LEN, TY_I64, &s, 1), e);
            KirOperand b1[2] = { at, slen };
            KirStmt ck1 = { .kind = KS_CHECK_BOUNDS, .span = span(L, e) };
            ck1.first_op = kir_operands(c, L->b, b1, 2);
            ck1.nops = 2;
            kir_push(c, L->b, L->bb, ck1);
            KirOperand rem = arith(L, BOP_SUB_WRAP, TY_I64, slen, at, e);
            KirOperand b2[2] = { usize_const(L, nlanes - 1), rem };
            KirStmt ck2 = { .kind = KS_CHECK_BOUNDS, .span = span(L, e) };
            ck2.first_op = kir_operands(c, L->b, b2, 2);
            ck2.nops = 2;
            kir_push(c, L->b, L->bb, ck2);
            KirOperand ops[2] = { s, at };
            KirRvalue rv = rv_ops(L, KR_LANES, rt, ops, 2);
            rv.op = KL_LOAD;
            return to_temp(L, rv, e);
        }
        case BI_VEC_ZIP_LO:
        case BI_VEC_ZIP_HI:
        case BI_VEC_MIN:
        case BI_VEC_MAX: {
            KirOperand a = stable(L, value(L, args[0]), args[0]);
            KirOperand b = stable(L, value(L, args[1]), args[1]);
            KirOperand ops[2] = { a, b };
            KirRvalue rv = rv_ops(L, KR_LANES, rt, ops, 2);
            rv.op = r.id == BI_VEC_ZIP_LO ? KL_ZIP_LO : r.id == BI_VEC_ZIP_HI ? KL_ZIP_HI
                  : r.id == BI_VEC_MIN ? KL_MIN : KL_MAX;
            return to_temp(L, rv, e);
        }
        case BI_VEC_SQRT:
        case BI_VEC_ABS:
        case BI_VEC_FLOOR: {
            KirOperand a = stable(L, value(L, args[0]), args[0]);
            KirRvalue rv = rv_ops(L, KR_LANES, rt, &a, 1);
            rv.op = r.id == BI_VEC_SQRT ? KL_SQRT : r.id == BI_VEC_ABS ? KL_ABS : KL_FLOOR;
            return to_temp(L, rv, e);
        }
        case BI_VEC_STORE: {
            /* `vec[T, N].store(mut s, at, v)` (3.3): overflow-safe bounds check for
             * `at + N <= s.len()`, then a single unaligned store. */
            KirOperand v = stable(L, value(L, args[2]), args[2]);
            TypeId vt = v.type;
            TypeId vu = type_underlying(c, vt);
            TypeId lane = type_elem(c, vu);
            uint64_t nlanes = type_get(c, vu)->n;
            Param sp = { .type = type_slice(c, lane, true), .mode = PM_BORROW };
            KirOperand s = stable(L, lower_arg(L, args[0], &sp), args[0]);
            KirOperand at = stable(L, value(L, args[1]), args[1]);
            KirOperand slen = to_temp(L, rv_ops(L, KR_LEN, TY_I64, &s, 1), e);
            KirOperand b1[2] = { at, slen };
            KirStmt ck1 = { .kind = KS_CHECK_BOUNDS, .span = span(L, e) };
            ck1.first_op = kir_operands(c, L->b, b1, 2);
            ck1.nops = 2;
            kir_push(c, L->b, L->bb, ck1);
            KirOperand rem = arith(L, BOP_SUB_WRAP, TY_I64, slen, at, e);
            KirOperand b2[2] = { usize_const(L, nlanes - 1), rem };
            KirStmt ck2 = { .kind = KS_CHECK_BOUNDS, .span = span(L, e) };
            ck2.first_op = kir_operands(c, L->b, b2, 2);
            ck2.nops = 2;
            kir_push(c, L->b, L->bb, ck2);
            KirOperand ops[3] = { s, at, v };
            KirRvalue rv = rv_ops(L, KR_LANES, vt, ops, 3);
            rv.op = KL_STORE;
            (void)to_temp(L, rv, e);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        case BI_RAW_SLICE: case BI_RAW_SLICE_MUT: {
            /* The pointer and the length (13.1); KB_RAW_SLICE reads its
             * operands 1 and 2. */
            KirOperand ops[3];
            ops[1] = stable(L, value(L, args[0]), args[0]);
            ops[2] = stable(L, value(L, args[1]), args[1]);
            ops[0] = ops[1];
            KirRvalue rv = rv_ops(L, KR_BUF, rt, ops, 3);
            rv.op = KB_RAW_SLICE;
            return to_temp(L, rv, e);
        }
        case BI_SHARED_PEEK_RAW: {
            /* A new handle; C keeps its count (13.6). */
            KirOperand v = stable(L, value(L, args[0]), args[0]);
            KirRvalue rv = rv_ops(L, KR_MANAGED, rt, &v, 1);
            rv.op = KM_RAW_PEEK;
            return to_temp(L, rv, e);
        }
        case BI_SHARED_INTO_RAW: case BI_SHARED_FROM_RAW: {
            /* The reference moves to C, or back: the same address. */
            KirOperand v = r.id == BI_SHARED_INTO_RAW ? stable(L, own(L, args[0], value(L, args[0])), args[0])
                                                      : value(L, args[0]);
            return to_temp(L, rv_ops(L, KR_CAST, rt, &v, 1), e);
        }
        case BI_CALLER_PANIC: {
            /* A panic of the given kind, reported at the call site the
             * `@track_caller` function was called from (aux 1). */
            const Node *kn = node(L, args[0]);
            const char *kt = sym_text(&c->names, kn->a);
            size_t kl = strlen(kt);
            KirOperand msg = value(L, args[1]);
            KirStmt st = { .kind = KS_PANIC, .span = s, .aux = 1 };
            st.format = kl >= 2 ? intern(&c->names, kt + 1, kl - 2) : 0;
            st.first_op = kir_operands(c, L->b, &msg, 1);
            st.nops = 1;
            kir_push(c, L->b, L->bb, st);
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
            dead_block(L);
            return kir_const(c, L->b, TY_NEVER, (ConstValue){ 0 });
        }
        case BI_PANIC: {
            KirOperand msg = value(L, args[0]);
            KirStmt st = { .kind = KS_PANIC, .span = s };
            st.first_op = kir_operands(c, L->b, &msg, 1);
            st.nops = 1;
            kir_push(c, L->b, L->bb, st);
            terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
            dead_block(L);
            return kir_const(c, L->b, TY_NEVER, (ConstValue){ 0 });
        }
        case BI_ALL: case BI_ANY: case BI_BITMASK: {
            /* Every lane, some lane, or bitmask of a mask (3.3). */
            KirOperand m = value(L, args[0]);
            TypeId out_t = r.id == BI_BITMASK ? TY_U64 : TY_BOOL;
            KirRvalue rv = rv_ops(L, KR_LANES, out_t, &m, 1);
            rv.op = r.id == BI_ALL ? KL_ALL : r.id == BI_ANY ? KL_ANY : KL_BITMASK;
            return to_temp(L, rv, e);
        }
        case BI_BLEND: {
            /* Each lane from a where the mask is true, else from b. */
            KirOperand ops[3];
            for (int i = 0; i < 3; i++)
                ops[i] = stable(L, value(L, args[i]), args[i]);
            KirRvalue rv = rv_ops(L, KR_LANES, rt, ops, 3);
            rv.op = KL_BLEND;
            return to_temp(L, rv, e);
        }
        default:
            break;
        }
    }
    if (r.kind == RES_TYPE) {
        /* `T(s)`: s in every lane (3.3). */
        KirOperand sc = stable(L, value(L, args[0]), args[0]);
        TypeId u = type_underlying(c, rt);
        uint32_t nl = (uint32_t)type_get(c, u)->n;
        TypeId vt = rt;
        if (type_kind(c, u) == TY_MATRIX) {
            vt = type_vector(c, type_elem(c, u), nl & 0xFF);
            nl &= 0xFF;
        }
        KirOperand *ops = arena_alloc(KIR_AR(c), (nl + 1) * sizeof *ops);
        for (uint32_t i = 0; i < nl; i++)
            ops[i] = sc;
        KirOperand v = to_temp(L, rv_ops(L, KR_AGGREGATE, vt, ops, nl), e);
        if (vt == rt)
            return v;
        uint32_t cols = (uint32_t)(type_get(c, u)->n >> 8);
        KirOperand *cops = arena_alloc(KIR_AR(c), (cols + 1) * sizeof *cops);
        for (uint32_t i = 0; i < cols; i++)
            cops[i] = v;
        return to_temp(L, rv_ops(L, KR_AGGREGATE, rt, cops, cols), e);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_LEN
        && type_kind(c, type_underlying(c, ntype(L, node(L, n->a)->a))) == TY_RANGE)
        return range_len(L, e);
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_LEN) {
        KirPlace p = place_of(L, node(L, n->a)->a);
        if (type_kind(c, type_underlying(c, p.type)) == TY_ARRAY && tracked(L, p.type)) {
            /* The length of an array is a constant, but asking for it
             * uses the array, which must not have been moved (7.2). */
            KirRvalue rv = { .kind = KR_REF, .type = type_borrow(c, p.type, false), .place = p };
            to_temp(L, rv, e);
        }
        return len_of(L, p, e);
    }
    if (r.kind == RES_BUILTIN_METHOD && (r.id == BM_REV || r.id == BM_STEP))
        return lower_range_value(L, e);
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_PTR) {
        /* `xs.ptr()` (13.1): the address of the first element, from the
         * slice a List converts to, or of an array itself. */
        bool mut = !(type_get(c, rt)->flags & TYF_CONST);
        KirOperand o;
        if (type_underlying(c, ntype(L, node(L, n->a)->a)) == TY_CSTR) {
            o = value(L, node(L, n->a)->a);
        } else {
            KirPlace p = seq_place(L, place_of(L, node(L, n->a)->a), mut, e);
            if (type_kind(c, type_underlying(c, p.type)) == TY_ARRAY) {
                KirRvalue rv = { .kind = KR_REF, .flags = mut ? KRF_MUT : 0,
                                 .type = type_borrow(c, p.type, mut), .place = p };
                o = to_temp(L, rv, e);
            } else {
                o = kir_copy(p);
            }
        }
        return to_temp(L, rv_ops(L, KR_CAST, rt, &o, 1), e);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_RANGE_NEXT)
        return range_next_at(L, place_of(L, node(L, n->a)->a), e);
    if (r.kind == RES_BUILTIN_METHOD && (r.id == BM_RANGE_START || r.id == BM_RANGE_END
                                         || r.id == BM_RANGE_INCLUSIVE)) {
        /* Fields 5, 6 and 7 of the range (5.13). */
        NodeId base = node(L, n->a)->a;
        KirOperand rv = stable(L, value(L, base), base);
        KirPlace rp = operand_place(L, rv, base);
        uint32_t fi = r.id == BM_RANGE_START ? 5 : r.id == BM_RANGE_END ? 6 : 7;
        return range_field(L, rp, fi, rt);
    }
    if (r.kind == RES_BUILTIN_METHOD && (r.id == BM_EQ || r.id == BM_CMP || r.id == BM_CLONE)) {
        /* `x.m(y)`, or `T.m(x, y)` through the type (Res.aux 1). */
        NodeId recv = r.aux ? args[0] : node(L, n->a)->a;
        NodeId other = r.aux ? (r.id == BM_CLONE ? 0 : args[1]) : (r.id == BM_CLONE ? 0 : args[0]);
        KirOperand a = stable(L, value(L, recv), recv);
        TypeId t = r.aux ? a.type : ntype(L, recv);
        if (r.id == BM_CLONE)
            return clone_value(L, r.aux ? a.type : ntype(L, recv), operand_place(L, a, recv), recv, 0);
        KirOperand b = stable(L, value(L, other), other);
        /* Through a reference the targets compare, by the total order of
         * a float's `eq` and `cmp` (7.3, 8.5), as an element would. */
        for (int guard = 0; guard < 100 && type_kind(c, a.type) == TY_BORROW; guard++) {
            TypeId u = type_elem(c, a.type);
            a = kir_copy(kir_place_project(c, L->b, operand_place(L, a, recv), (KirProj){ .kind = KP_DEREF }, u));
        }
        if (type_kind(c, t) == TY_BORROW)
            t = a.type;
        for (int guard = 0; guard < 100 && type_kind(c, b.type) == TY_BORROW; guard++) {
            TypeId u = type_elem(c, b.type);
            b = kir_copy(kir_place_project(c, L->b, operand_place(L, b, other), (KirProj){ .kind = KP_DEREF }, u));
        }
        if (r.id == BM_EQ)
            return total_compare(L, BOP_EQ, t, a, b, e);
        return builtin_cmp(L, t, a, b, e);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_HASH) {
        NodeId recv = node(L, n->a)->a;
        KirOperand a = stable(L, value(L, recv), recv);
        Param hp = { .type = decl_get(c, c->prog->hasher_decl)->type, .mode = PM_MUT };
        KirOperand h = stable(L, lower_arg(L, args[0], &hp), args[0]);
        hash_value(L, ntype(L, recv), operand_place(L, a, recv), h, recv, 0);
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_FMT_SPEC) {
        /* `f.spec()`: std/fmt's formatter_spec(mut f), recorded in aux. */
        NodeId recv = node(L, n->a)->a;
        DeclId d = r.aux;
        KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_FORMATTER, true) };
        ref.place = place_of(L, recv);
        KirOperand ops[2];
        ops[0] = (KirOperand){ .kind = KO_FN, .type = decl_get(c, d)->type, .inst = kir_instance(c, L->kp, d, NULL, 0),
                               .decl = d };
        ops[1] = to_temp(L, ref, recv);
        return to_temp(L, rv_ops(L, KR_CALL, rt, ops, 2), e);
    }
    if (r.kind == RES_BUILTIN_METHOD && (r.id == BM_FORMAT || r.id == BM_FMT_WRITE || r.id == BM_FMT_PRINT)) {
        NodeId recv = node(L, n->a)->a;
        if (r.id == BM_FORMAT) {
            /* `x.format(mut f)` of a type whose format is built in. */
            TypeId t = ntype(L, recv);
            LocalId tl = temp(L, t, recv);
            assign(L, kir_place_local(L->b, tl), rv_use(L, value(L, recv)), span(L, recv));
            Param fp = { .type = TY_FORMATTER, .mode = PM_MUT };
            KirOperand f = stable(L, lower_arg(L, args[0], &fp), args[0]);
            KirStmt st = { .kind = KS_FORMAT, .place = kir_place_local(L->b, tl), .span = s };
            st.aux = formatter(L, t, e, 0);
            st.first_op = kir_operands(c, L->b, &f, 1);
            st.nops = 1;
            kir_push(c, L->b, L->bb, st);
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        }
        /* `f.write(s)` and `f.print(fmt, ..args)` of a Formatter (std.md 5.3). */
        KirRvalue ref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_FORMATTER, true) };
        ref.place = place_of(L, recv);
        KirOperand ops[3];
        ops[0] = to_temp(L, ref, recv);
        ops[1] = stable(L, value(L, args[0]), args[0]);
        if (r.id == BM_FMT_WRITE) {
            runtime_call(L, "bhop_fmt_write", ops, 2, e);
        } else {
            TypeId st = type_slice(c, type_dyn(c, type_iface(c, 0, PI_FORMAT, NULL, 0), false), false);
            ops[2] = lower_pack(L, args + 1, na - 1, st, e);
            runtime_call(L, "bhop_fmt_print", ops, 3, e);
        }
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    }
    if (r.kind == RES_DYN_METHOD) {
        /* Through the table of a `dyn` value (8.6): the receiver, then
         * the arguments. */
        NodeId recv = node(L, n->a)->a;
        KirOperand ro;
        if (box_dyn_repr(c, ntype(L, recv))) {
            /* A method on a `Box[dyn I]`: through `*b` (3.4). */
            IfaceMethod bm;
            TypeId d = box_target(c, ntype(L, recv));
            bool mut = iface_method(c, type_elem(c, d), d, r.id, &bm) && type_fn_param_mode(c, bm.type, 0) == PM_MUT;
            bool was = L->reading;
            L->reading = true;
            KirPlace bp = place_of(L, recv);
            L->reading = was;
            ro = kir_copy(box_dyn_place(L, bp, mut, recv));
        } else {
            ro = value(L, recv);
        }
        IfaceMethod im;
        if (!iface_method(c, type_elem(c, ro.type), ro.type, r.id, &im)) {
            not_implemented(c, L->ast, e, "this method of a `dyn` value");
            return kir_const(c, L->b, rt, (ConstValue){ 0 });
        }
        if (ro.kind == KO_COPY && (type_get(c, ro.type)->flags & TYF_MUT) && im.has_self
            && type_fn_param_mode(c, im.type, 0) != PM_MUT) {
            /* A `self` method through a `dyn mut I` reads the value: the
             * receiver is lent read-only, so `d.set(d.get() + 1)` lends
             * `d` mutably only once its arguments are evaluated (5.1). */
            KirRvalue cv = rv_use(L, ro);
            cv.flags |= KRF_BORROW;
            LocalId t = temp(L, ro.type, recv);
            assign(L, kir_place_local(L->b, t), cv, span(L, recv));
            ro = kir_copy(kir_place_local(L->b, t));
        } else {
            ro = borrow_recv(L, ro, recv);
        }
        KirOperand *ops = arena_alloc(KIR_AR(c), (na + 2) * sizeof *ops);
        for (uint32_t i = 0; i < na; i++) {
            Param p = { .type = type_fn_param(c, im.type, i + 1), .mode = type_fn_param_mode(c, im.type, i + 1) };
            ops[i] = p.mode == PM_BORROW ? borrow_arg(L, lower_arg(L, args[i], &p), args[i])
                                         : stable(L, lower_arg(L, args[i], &p), args[i]);
        }
        uint32_t nd = na;
        LocalId denv = 0;
        uint32_t *desc = NULL, dnesc = 0;
        if (n->c && L->cb->node_res[n->c].kind == RES_CLOSURE && L->cb->node_res[n->c].id != UINT32_MAX) {
            /* The block argument, last (5.15). */
            const Node *bn = node(L, n->c);
            ops[nd] = lower_block_value(L, L->cb->node_res[n->c].id, n->c, bn->b, type_fn_param(c, im.type, na + 1),
                                        &denv, &desc, &dnesc);
            nd++;
        }
        KirOperand res = dyn_call(L, ro, r.id, ops, nd, rt, type_fn_param_mode(c, im.type, 0) == PM_MUT, e);
        if (denv)
            blk_dispatch(L, denv, desc, dnesc, e);
        return res;
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_SPLIT_AT) {
        /* `(s[..i], s[i..])` (5.7): the first slice traps when i > len. */
        TypeId tt = ntype(L, e);
        TypeId st = type_list(c, tt)[0];
        KirPlace p = place_of(L, node(L, n->a)->a);
        if (type_kind(c, type_underlying(c, p.type)) != TY_SLICE)
            p = whole_slice(L, p, st, e).place;
        KirOperand i = stable(L, value(L, args[0]), args[0]);
        KirOperand len = stable(L, len_of(L, p, e), e);
        KirOperand lo_ops[2] = { usize_const(L, 0), i }, hi_ops[2] = { i, len };
        KirRvalue lo = rv_ops(L, KR_SLICE, st, lo_ops, 2), hi = rv_ops(L, KR_SLICE, st, hi_ops, 2);
        lo.place = p;
        hi.place = p;
        KirOperand parts[2];
        parts[0] = to_temp(L, lo, e);
        mark_part(L);
        parts[1] = to_temp(L, hi, e);
        mark_part(L);
        return to_temp(L, rv_ops(L, KR_AGGREGATE, tt, parts, 2), e);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id >= BM_COUNT_ONES && r.id <= BM_SWAP_BYTES)
        return bit_method(L, e, (BuiltinMethod)r.id);
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_SLICE_BYTES) {
        NodeId recv = node(L, n->a)->a;
        KirPlace text = hold_string(L, place_of(L, recv), recv);
        KirPlace bytes = seq_place(L, text, false, e);
        KirOperand lo = stable(L, value(L, args[0]), args[0]);
        KirOperand bounds[] = { lo, value(L, args[1]) };
        KirRvalue slice = rv_ops(L, KR_SLICE, bytes.type, bounds, 2);
        slice.place = bytes;
        KirOperand ops[] = { kir_copy(text), to_temp(L, slice, e) };
        KirRvalue rv = rv_ops(L, KR_BUF, TY_STR, ops, 2);
        rv.op = KB_STR_PART;
        return to_temp(L, rv, e);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_STR_BYTES) {
        /* `s.bytes()` (std 3): builtin.str_bytes(s). */
        uint32_t recv = node(L, n->a)->a;
        return lower_std_builtin(L, e, BI_STR_BYTES, &recv);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_VEC_STORE) {
        /* `v.store(mut s, at)` (3.3): overflow-safe bounds check for
         * `at + N <= s.len()`, then a single unaligned store. */
        NodeId recv = node(L, n->a)->a;
        const uint32_t *args = ast_list(L->ast, n->b);
        KirOperand v = stable(L, value(L, recv), recv);
        TypeId vt = v.type;
        TypeId vu = type_underlying(c, vt);
        TypeId lane = type_elem(c, vu);
        uint64_t nlanes = type_get(c, vu)->n;
        Param sp = { .type = type_slice(c, lane, true), .mode = PM_BORROW };
        KirOperand s_op = stable(L, lower_arg(L, args[0], &sp), args[0]);
        KirOperand at = stable(L, value(L, args[1]), args[1]);
        KirOperand slen = to_temp(L, rv_ops(L, KR_LEN, TY_I64, &s_op, 1), e);
        KirOperand b1[2] = { at, slen };
        KirStmt ck1 = { .kind = KS_CHECK_BOUNDS, .span = span(L, e) };
        ck1.first_op = kir_operands(c, L->b, b1, 2);
        ck1.nops = 2;
        kir_push(c, L->b, L->bb, ck1);
        KirOperand rem = arith(L, BOP_SUB_WRAP, TY_I64, slen, at, e);
        KirOperand b2[2] = { usize_const(L, nlanes - 1), rem };
        KirStmt ck2 = { .kind = KS_CHECK_BOUNDS, .span = span(L, e) };
        ck2.first_op = kir_operands(c, L->b, b2, 2);
        ck2.nops = 2;
        kir_push(c, L->b, L->bb, ck2);
        KirOperand ops[3] = { s_op, at, v };
        KirRvalue rv = rv_ops(L, KR_LANES, vt, ops, 3);
        rv.op = KL_STORE;
        (void)to_temp(L, rv, e);
        return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_TO_ARRAY) {
        /* `s.to_array[N]()` (5.7): one KB_TO_ARRAY of the slice, which a
         * List gives. */
        NodeId callee = node(L, n->a)->kind == N_INDEX ? node(L, n->a)->a : n->a;
        KirOperand o = kir_copy(seq_place(L, place_of(L, node(L, callee)->a), false, e));
        KirRvalue rv = rv_ops(L, KR_BUF, ntype(L, e), &o, 1);
        rv.op = KB_TO_ARRAY;
        return to_temp(L, rv, e);
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_ERROR_IS) {
        /* `e.holds[E]()` (9.5): bhop_error_is(&e, &result, E's identity)
         * (cn_error_tid, DESIGN.md 7.6). */
        NodeId recv = node(L, node(L, n->a)->a)->a;
        LocalId res = temp(L, TY_BOOL, e);
        assign(L, kir_place_local(L->b, res), rv_use(L, kir_const(c, L->b, TY_BOOL, (ConstValue){ .kind = CV_BOOL })),
               s);
        KirRvalue rref = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, TY_BOOL, true),
                           .place = kir_place_local(L->b, res) };
        KirOperand ops[3] = { borrow_arg(L, value(L, recv), recv), to_temp(L, rref, e),
                              kir_const(c, L->b, TY_U64, (ConstValue){ .kind = CV_INT,
                                                                       .mag = cn_error_tid(c, (TypeId)r.aux) }) };
        runtime_call(L, "bhop_error_is", ops, 3, e);
        return kir_copy(kir_place_local(L->b, res));
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id >= BM_TILE_STORE && r.id <= BM_TILE_CAST_F16) {
        KirGpuOp gop = KG_TILE_STORE;
        switch (r.id) {
        case BM_TILE_STORE: gop = KG_TILE_STORE; break;
        case BM_TILE_STORE_BOUNDS: gop = KG_TILE_STORE_BOUNDS; break;
        case BM_TILE_ROW_MAX: gop = KG_TILE_ROW_MAX; break;
        case BM_TILE_ROW_SUM: gop = KG_TILE_ROW_SUM; break;
        case BM_TILE_SCALE: gop = KG_TILE_SCALE; break;
        case BM_TILE_SUB_ROWS: gop = KG_TILE_SUB_ROWS; break;
        case BM_TILE_MUL_ROWS: gop = KG_TILE_MUL_ROWS; break;
        case BM_TILE_MUL_COLS: gop = KG_TILE_MUL_COLS; break;
        case BM_TILE_MUL_ROWS_SLICE: gop = KG_TILE_MUL_ROWS_SLICE; break;
        case BM_TILE_MUL_COLS_SLICE: gop = KG_TILE_MUL_COLS_SLICE; break;
        case BM_TILE_ADD: gop = KG_TILE_ADD; break;
        case BM_TILE_EXP: gop = KG_TILE_EXP; break;
        case BM_TILE_MASK_CAUSAL: gop = KG_TILE_MASK_CAUSAL; break;
        case BM_TILE_CAST_F32: gop = KG_TILE_CAST_F32; break;
        case BM_TILE_CAST_F16: gop = KG_TILE_CAST_F16; break;
        default: break;
        }
        NodeId recv = node(L, n->a)->a;
        KirOperand ops[6];
        ops[0] = value(L, recv);
        for (uint32_t i = 0; i < na && i < 5; i++) {
            NodeId ai = node(L, args[i])->kind == N_MUT_ARG ? node(L, args[i])->a : args[i];
            ops[1 + i] = value(L, ai);
        }
        TypeId rt = ntype(L, e);
        KirRvalue rv = rv_ops(L, KR_GPU_OP, rt, ops, 1 + na);
        rv.op = (uint16_t)gop;
        LocalId dst = temp(L, rt, e);
        assign(L, kir_place_local(L->b, dst), rv, span(L, e));
        if (rt == TY_VOID)
            return kir_const(c, L->b, TY_VOID, (ConstValue){ 0 });
        return kir_copy(kir_place_local(L->b, dst));
    }
    if (r.kind == RES_BUILTIN_METHOD && r.id >= BM_RESHAPE && r.id <= BM_SPLIT_COLS)
        return view_method(L, e, r);
    if (r.kind == RES_BUILTIN_METHOD && r.id == BM_CONTAINS)
        return type_kind(c, type_underlying(c, ntype(L, node(L, n->a)->a))) == TY_RANGE ? range_contains(L, e)
                                                                                        : seq_contains(L, e);
    if (c->generic_trial && r.kind == RES_CONSTRAINT_METHOD)
        return trial_param_call(L, e);
    if (c->generic_trial && r.kind == RES_NONE && node(L, n->a)->kind == N_MEMBER) {
        TypeId recv_type = ntype(L, node(L, n->a)->a);
        IfaceMethod im;
        if (type_kind(c, recv_type) == TY_PARAM
            || (type_is_open(c, recv_type)
                && iface_method(c, type_iface(c, 0, PI_DECODE, NULL, 0), recv_type,
                                node(L, n->a)->b, &im) && !im.has_self))
            return trial_param_call(L, e);
    }
    KirOperand *ops = arena_alloc(KIR_AR(c), (na + 5) * sizeof *ops);
    uint32_t nops = 1;
    uint32_t out_base = L->n_out_flags;
    InstId bound = 0;
    LocalId blk_env = 0;
    uint32_t *blk_esc = NULL, blk_nesc = 0;
    bool direct = r.kind == RES_METHOD
                  || (r.kind == RES_DECL && decl_get(c, r.id)->kind == DK_FN && node(L, n->a)->kind != N_PAREN);
    if (direct) {
        /* A function or method, called directly. */
        DeclId d = r.id;
        /* A generic function's instantiation (8.2): its type arguments,
         * which the checker recorded in the callee's aux. */
        TypeId sig = decl_get(c, d)->type;
        const TypeId *targs = NULL;
        uint32_t nt = 0;
        if (r.aux) {
            targs = type_list(c, r.aux);
            nt = type_list_len(c, r.aux);
            sig = type_subst(c, sig, d, targs, nt);
        }
        ops[0] = (KirOperand){ .kind = KO_FN, .type = sig, .inst = lower_fn_inst(L, d, targs, nt), .decl = d };
        if (r.kind == RES_METHOD) {
            /* The receiver first, in the mode of `self` (4.3, 5.1). With
             * explicit type arguments, the callee is `recv.m[T]`. */
            Param self = { .type = type_fn_param(c, sig, 0), .mode = type_fn_param_mode(c, sig, 0) };
            NodeId callee = n->a;
            if (node(L, callee)->kind == N_INDEX)
                callee = node(L, callee)->a;
            NodeId recv = node(L, callee)->a;
            KirOperand ro;
            if (sp && spawn_by_value(L, sp, recv, self.type, self.mode)) {
                ops[nops++] = stable(L, own_implicit(L, recv, value(L, recv)), recv);
                goto receiver_done;
            }
            if (!sp && self.mode == PM_MUT) {
                /* A `mut` receiver that 7.3 copies (memcheck.c): into a
                 * temporary, written back after the call. */
                bool copied = false;
                KirOperand mo = mem_arg(L, recv, &self, nops, true, &copied);
                if (copied) {
                    ops[nops++] = mo;
                    goto receiver_done;
                }
            }
            if (lower_param_by_ref(c, d, 0)) {
                KirOperand rv0 = lent_value(L, recv);
                KirPlace rp = place_of_operand(L, rv0, recv);
                if (rv0.kind == KO_CONST && rp.base_kind == KB_LOCAL)
                    L->b->locals.items[rp.base].const_copy = true;      /* `"a,b".bytes()` */
                packed_ref(L, rp, self.type, recv);
                KirRvalue rv = { .kind = KR_REF, .flags = KRF_LEND, .type = type_borrow(c, self.type, false), .place = rp };
                ro = to_temp(L, rv, recv);
            } else if (self.mode == PM_MUT) {
                KirPlace pl = place_of(L, recv);
                packed_ref(L, pl, self.type, recv);
                KirRvalue rv = { .kind = KR_REF, .flags = KRF_MUT, .type = type_borrow(c, self.type, true) };
                rv.place = pl;
                ro = to_temp(L, rv, recv);
            } else {
                ro = self.mode == PM_BORROW ? lent_value(L, recv) : value(L, recv);
                /* `join_op` in a select moves on its arm (lower_select). */
                if (self.mode == PM_MOVE && recv != L->keep_recv)
                    ro = own_implicit(L, recv, ro);
            }
            ops[nops++] = self.mode == PM_BORROW ? borrow_arg_(L, ro, recv, true) : stable(L, ro, recv);
        }
    receiver_done:;
        uint32_t np = type_fn_param_count(c, sig);
        bool pack = np && decl_get(c, d)->count == np && decl_param(c, d, np - 1)->pack;
        for (uint32_t i = 0; i < na; i++, nops++) {
            if (pack && nops == np) {
                /* The pack takes the remaining arguments (4.2). */
                ops[nops++] = lower_pack(L, args + i, na - i, type_fn_param(c, sig, np - 1), e);
                break;
            }
            if (nops - 1 >= np) {
                /* A C function's variadic argument, as its own type
                 * (13.4). */
                Param p = { .type = ntype(L, args[i]), .mode = PM_BORROW };
                ops[nops] = borrow_arg(L, lower_arg(L, args[i], &p), args[i]);
                continue;
            }
            Param p = { .type = type_fn_param(c, sig, nops - 1), .mode = type_fn_param_mode(c, sig, nops - 1) };
            if (sp && spawn_by_value(L, sp, args[i], p.type, p.mode)) {
                ops[nops] = spawn_copy(L, args[i]);
                continue;
            }
            if (lower_param_by_ref(c, d, nops - 1)) {
                ops[nops] = lend_by_ref(L, args[i], p.type);
                continue;
            }
            bool copied;
            KirOperand mo = mem_arg(L, args[i], &p, nops, false, &copied);
            if (copied) {
                ops[nops] = mo;
                continue;
            }
            ops[nops] = p.mode == PM_BORROW ? borrow_arg(L, lower_arg(L, args[i], &p), args[i])
                                            : stable(L, lower_arg(L, args[i], &p), args[i]);
        }
        if (pack && nops == np)
            ops[nops++] = lower_pack(L, NULL, 0, type_fn_param(c, sig, np - 1), e);
        if (n->c && L->cb->node_res[n->c].kind == RES_CLOSURE && L->cb->node_res[n->c].id != UINT32_MAX) {
            /* The block argument, last (5.15). */
            const Node *bn = node(L, n->c);
            ops[nops++] = lower_block_value(L, L->cb->node_res[n->c].id, n->c, bn->b, type_fn_param(c, sig, np - 1),
                                            &blk_env, &blk_esc, &blk_nesc);
        }
    } else {
        /* A function value (3.7): evaluated before the arguments (5.1). */
        KirOperand f = stable(L, coerce(L, n->a, held_callee(L, n->a, lower_expr(L, n->a))), n->a);
        bound = bound_closure(L, n->a, f.type);
        ops[0] = f;
        TypeId ft = f.type;
        if (type_kind(c, ft) != TY_FN && type_kind(c, ft) != TY_EXTFN) {
            /* Only in the trial lowering of a generic body: a call the
             * checker resolved through the type parameters. */
            not_implemented(c, L->ast, e, "this call in a generic body");
            return kir_const(c, L->b, rt, (ConstValue){ 0 });
        }
        for (uint32_t i = 0; i < na; i++, nops++) {
            Param p = { .type = type_fn_param(c, ft, i), .mode = type_fn_param_mode(c, ft, i) };
            if (sp && spawn_by_value(L, sp, args[i], p.type, p.mode)) {
                ops[nops] = spawn_copy(L, args[i]);
                continue;
            }
            if (lower_fn_type_by_ref(c, ft, i)) {
                ops[nops] = lend_by_ref(L, args[i], p.type);
                continue;
            }
            bool copied;
            KirOperand mo = mem_arg(L, args[i], &p, nops, false, &copied);
            if (copied) {
                ops[nops] = mo;
                continue;
            }
            ops[nops] = p.mode == PM_BORROW ? borrow_arg(L, lower_arg(L, args[i], &p), args[i])
                                            : stable(L, lower_arg(L, args[i], &p), args[i]);
        }
    }
    mem_call_made(L, mem_from, ops);
    if (sp)
        return spawn_finish(L, sp, ops, nops);
    /* Pass the join call site to the runtime. */
    if (direct && c->prog->task_decl && decl_get(c, r.id)->owner == c->prog->task_decl
        && !strcmp(sym_text(&c->names, decl_get(c, r.id)->name), "join"))
        runtime_call(L, "bhop_task_join_site", NULL, 0, e);
    if (direct && nops >= 3) {
        list_index_check(L, r.id, ops[1], ops[2], e);
        parse_base_check(L, r.id, ops[2], e);
    }
    if (direct && nops == 2)
        abs_check(L, r.id, ops[1], e);
    if (direct && (nops == 2 || nops == 3))
        endian_check(L, r.id, ops, nops, rt, e);
    for (uint32_t i = 0; i < nops; i++) {
        if (ops[i].type == TY_NEVER) {
            /* An argument that does not complete ended the block (3.2):
             * the call is dead code. Its result is a temporary of its
             * type that is never assigned, as dead code reads it. */
            L->mem_copies.len = mem_from;
            return kir_copy(kir_place_local(L->b, result_temp(L, rt == TY_NEVER ? TY_VOID : rt, e)));
        }
    }
    KirRvalue rv = rv_ops(L, KR_CALL, rt, ops, nops);
    if (bound) {
        rv.flags |= KRF_BOUND;
        rv.aux = bound;
    }
    LocalId t = result_temp(L, rt, e);
    assign(L, kir_place_local(L->b, t), rv, s);
    if (L->n_out_flags > out_base) {
        if (type_kind(c, type_underlying(c, rt)) == TY_ERRUNION) {
            KirOperand r0 = kir_copy(kir_place_local(L->b, t));
            KirOperand is_err = to_temp(L, rv_ops(L, KR_ERR_IS_ERR, TY_BOOL, &r0, 1), e);
            BlockId ok_bb = lower_new_block(L);
            BlockId done_bb = lower_new_block(L);
            branch(L, is_err, done_bb, ok_bb, s);
            L->bb = ok_bb;
            for (uint32_t oi = out_base; oi < L->n_out_flags; oi++)
                assign(L, kir_place_local(L->b, L->out_flags[oi]), rv_use(L, bool_const(L, true)), s);
            go(L, done_bb, s);
            L->bb = done_bb;
        } else {
            for (uint32_t oi = out_base; oi < L->n_out_flags; oi++)
                assign(L, kir_place_local(L->b, L->out_flags[oi]), rv_use(L, bool_const(L, true)), s);
        }
    }
    L->n_out_flags = out_base;
    mem_call_done(L, mem_from);
    if (rt == TY_NEVER) {
        terminate(L, (KirTerm){ .kind = KT_UNREACHABLE, .span = s });
        dead_block(L);
    }
    if (blk_env)
        blk_dispatch(L, blk_env, blk_esc, blk_nesc, e);
    return kir_copy(kir_place_local(L->b, t));
}

/* ---- if and match ---------------------------------------------------------------------- */

/* The value of e where it is borrowed. An `if` or `match` expression is
 * not a place: it is evaluated to a temporary, and the chosen branch is
 * moved or copied (5.12). */
