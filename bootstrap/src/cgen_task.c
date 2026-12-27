/* C emission for structured concurrency: spawn, scopes, select, and task runtime. */
#define _POSIX_C_SOURCE 200809L
#include "cgen_internal.h"
#include "dbgmap.h"

#include <stdlib.h>

/* ---- Tasks (DESIGN.md 7.2-7.8) ------------------------------------------------------ */

/* The first type argument of nominal type t (`Task[R]`, `Op[T]`), or
 * TY_VOID. */
static TypeId targ0(Cgen *g, TypeId t)
{
    Compiler *c = g->c;
    if (type_kind(c, t) != TY_STRUCT)
        return TY_VOID;
    const Decl *d = decl_get(c, type_decl(c, t));
    return d->targs ? d->targs[0] : TY_VOID;
}

bool is_void(Cgen *g, TypeId t)
{
    TypeId r = repr(g, t);
    return r == TY_VOID || r == TY_NEVER;
}

/* The drop glue and the free glue of t taking void *, or NULLs. */
static void emit_dropv_freev(Cgen *g, TypeId t)
{
    uint32_t id = part_glue(g, t);
    if (id)
        emit(g, "%s, %s", glue_ref(g, CK_DROPV, id), glue_ref(g, CK_FREEV, id));
    else
        emit(g, "NULL, NULL");
}

/* A new block holding the error of type e at C address addr, moved in:
 * an error held out of line (DESIGN.md 5.6), with its type's glue and
 * identity, as an Error's heap copy has them. Only a managed error can
 * be shared, and so needs its retain glue for a copy. */
void emit_errbox_new(Cgen *g, TypeId e, const char *addr)
{
    Compiler *c = g->c;
    uint32_t id = part_glue(g, e);
    emit(g, "(");
    emit_held_ctype(g, e);
    emit(g, " *)bhop_errbox_new(%s", addr);
    emit_size_align(g, e);
    emit(g, ", ");
    emit_dropv_freev(g, e);
    if (id && type_class(c, e) == TC_MANAGED)
        emit(g, ", (void (*)(void *))%s", glue_ref(g, CK_RET, id));
    else
        emit(g, ", NULL");
    emit(g, ", UINT64_C(%" PRIu64 "))", cn_error_tid(c, e));
}

/* `Error` from the error at C expression `e` of type et, which stays
 * where it is: a copy, or the text it prints when it has destruction. */
static void emit_error_copy(Cgen *g, TypeId et, const char *e)
{
    Compiler *c = g->c;
    TypeId r = repr(g, et);
    if (r == TY_ANYERROR) {
        emit(g, "bhop_error_clone(&%s)", e);
        return;
    }
    uint32_t fid = 0;
    u32map_get(&g->kp->formatter_by_type, et, &fid);
    if (!fid && karg_fn(g, et)) {
        if (r == TY_STR)
            emit(g, "(bhop_str_retain(&%s), bhop_karg_str(%s))", e, e);
        else
            emit_to_error(g, et, NULL, e);
        return;
    }
    if (!fid) {
        unsupported(g, "recording an error of this type in a `fail_fast` scope");
        emit(g, "(bhop_error){ 0 }");
        return;
    }
    if (part_glue(g, et)) {
        emit(g, "bhop_error_formatted(&%s, %s)", e, fmt_ref(g, fid));
        return;
    }
    emit(g, "bhop_karg_dyn(&%s, sizeof %s, _Alignof(", e, e);
    emit_ctype(g, et);
    emit(g, "), %s, NULL, NULL)", fmt_ref(g, fid));
    (void)c;
}

/* A spawn (KR_CALL with KRF_SPAWN, lower.c spawn_finish): the arguments
 * are copied into a block that the new task's thunk (`kt_<h>`, named
 * after its text) reads, calls the function with, and destroys what it
 * owns of; the thunk stores the result, records an error in a
 * `fail_fast` scope. */
void emit_spawn(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const KirRvalue *rv = &st->rv;
    uint32_t nargs = rv->nops - 3;
    const KirOperand *f = op_at(g, rv->first_op, 0);
    const KirOperand *stack = op_at(g, rv->first_op, rv->nops - 2);
    const KirOperand *h = op_at(g, rv->first_op, rv->nops - 1);
    /* A pinned spawn gives `Task[R] ! SpawnError` (11.2). */
    bool pinned = (rv->op & SPF_PINNED) != 0 && type_kind(c, rv->type) == TY_ERRUNION;
    TypeId tt = pinned ? type_get(c, rv->type)->a : rv->type;
    TypeId rt = targ0(g, tt);
    bool direct = f->kind == KO_FN;
    FnSig s = { 0 };
    TypeId ft = 0;
    if (direct) {
        if (!fn_sig(g, f->inst, &s) || s.n != nargs) {
            unsupported(g, "this spawn");
            return;
        }
    } else {
        ft = repr(g, f->type);
        if (type_kind(c, ft) == TY_SHARED)
            ft = type_elem(c, ft);
        if (type_kind(c, ft) != TY_FN || type_fn_param_count(c, ft) != nargs) {
            unsupported(g, "this spawn");
            return;
        }
    }
    FILE *saved = g->out;
    char *text = NULL;
    size_t len = 0;
    g->out = platform_capture_open(&text, &len);
    if (!g->out) {
        g->out = saved;
        unsupported(g, "a spawn (out of memory)");
        return;
    }
    /* The argument block, declared alike here and at the spawn. */
    char *blk = NULL;
    size_t blen = 0;
    {
        FILE *t = g->out;
        g->out = platform_capture_open(&blk, &blen);
        if (!g->out)
            fatal("cannot capture spawn argument declaration");
        emit(g, "struct bhop_sa { char bhop_z;");
        if (!direct) {
            emit(g, " ");
            emit_ctype(g, f->type);
            emit(g, " f;");
        }
        for (uint32_t i = 0; i < nargs; i++) {
            emit(g, " ");
            emit_ctype(g, op_at(g, rv->first_op, 1 + i)->type);
            emit(g, " a%u;", i);
        }
        emit(g, " }");
        cg_finish_capture(g->out, &blk, &blen);
        g->out = t;
    }
    emit(g, "(void *bhop_args, void *bhop_res, const bhop_panic_info *bhop_p)\n{\n");
    emit(g, "    %s *a = bhop_args;\n", blk);
    /* A pinned spawn that failed destroys what the block owns, as a call
     * would have (11.2). */
    if (pinned) {
        emit(g, "    if (bhop_p == BHOP_THUNK_DESTROY) {\n");
        for (uint32_t i = 0; i < nargs; i++) {
            const KirOperand *o = op_at(g, rv->first_op, 1 + i);
            if (type_kind(c, repr(g, o->type)) == TY_BORROW)
                continue;
            uint32_t id = part_glue(g, o->type);
            if (!id)
                continue;
            ParamMode m = direct ? (decl_get(c, g->kp->instances.items[f->inst].fn)->kind == DK_FN
                                        ? decl_param(c, g->kp->instances.items[f->inst].fn, i)->mode : PM_MOVE)
                                 : type_fn_param_mode(c, ft, i);
            if (m == PM_MOVE || lower_spawn_copied(c, o->type) || o->kind == KO_MOVE)
                emit(g, "        %s(&a->a%u);\n", glue_ref(g, CK_DROP, id), i);
        }
        if (!direct) {
            uint32_t id = part_glue(g, f->type);
            if (id)
                emit(g, "        %s(&a->f);\n", glue_ref(g, CK_DROP, id));
        }
        emit(g, "        return;\n    }\n");
    }
    /* A stopped spawn frees what the block owns (REAP); a task stopped
     * inside the call, the copies the call does not take (COPIES). The
     * function's `move` parameters are freed by its frame. */
    emit(g, "    if (bhop_p == BHOP_THUNK_REAP || bhop_p == BHOP_THUNK_COPIES) {\n");
    for (uint32_t i = 0; i < nargs; i++) {
        const KirOperand *o = op_at(g, rv->first_op, 1 + i);
        if (type_kind(c, repr(g, o->type)) == TY_BORROW)
            continue;
        uint32_t id = part_glue(g, o->type);
        if (!id)
            continue;
        ParamMode m = direct ? (decl_get(c, g->kp->instances.items[f->inst].fn)->kind == DK_FN
                                    ? decl_param(c, g->kp->instances.items[f->inst].fn, i)->mode : PM_MOVE)
                             : type_fn_param_mode(c, ft, i);
        if (m == PM_MOVE)
            emit(g, "        if (bhop_p == BHOP_THUNK_REAP) %s(&a->a%u);\n", glue_ref(g, CK_FREE, id), i);
        else if (lower_spawn_copied(c, o->type) || o->kind == KO_MOVE)
            emit(g, "        %s(&a->a%u);\n", glue_ref(g, CK_FREE, id), i);
    }
    if (!direct) {
        uint32_t id = part_glue(g, f->type);
        if (id)
            emit(g, "        %s(&a->f);\n", glue_ref(g, CK_FREE, id));
    }
    emit(g, "        return;\n    }\n");
    emit(g, "    (void)bhop_p;\n");
    emit(g, "    (void)a;\n    {\n        int bhop_held __attribute__((cleanup(bhop_thunk_unhold))) = 1;\n        ");
    bool out = direct && s.ret_ptr;
    if (!is_void(g, rt)) {
        emit_ctype(g, rt);
        emit(g, out ? " bhop_r;\n        " : " bhop_r = ");
    }
    if (direct) {
        emit(g, "%s(%s", fn_ref(g, f->inst), out ? (nargs ? "&bhop_r, " : "&bhop_r") : "");
    } else {
        emit(g, "((");
        emit_fn_ptr_type(g, ft);
        emit(g, ")a->f.fn)(a->f.env%s", nargs ? ", " : "");
    }
    for (uint32_t i = 0; i < nargs; i++) {
        const KirOperand *o = op_at(g, rv->first_op, 1 + i);
        bool ptr_param = direct ? s.mode[i] != 0 : fnv_mode(g, ft, i) != 0;
        bool ptr_arg = type_kind(c, repr(g, o->type)) == TY_BORROW;
        emit(g, "%s%sa->a%u", i ? ", " : "", ptr_param && !ptr_arg ? "&" : "", i);
    }
    if (direct && s.track)
        emit_track_arg(g, nargs || out, NULL);
    emit(g, ");\n        bhop_held = 0;\n");
    /* The copies given for parameters that do not take them. */
    for (uint32_t i = 0; i < nargs; i++) {
        const KirOperand *o = op_at(g, rv->first_op, 1 + i);
        /* A read argument moved into the task (11.2) is the task's too. */
        if (type_kind(c, repr(g, o->type)) == TY_BORROW || (!lower_spawn_copied(c, o->type) && o->kind != KO_MOVE))
            continue;
        ParamMode m = direct ? (decl_get(c, g->kp->instances.items[f->inst].fn)->kind == DK_FN
                                    ? decl_param(c, g->kp->instances.items[f->inst].fn, i)->mode : PM_MOVE)
                             : type_fn_param_mode(c, ft, i);
        if (m == PM_MOVE)
            continue;
        uint32_t id = part_glue(g, o->type);
        if (id)
            emit(g, "        %s(&a->a%u);\n", glue_ref(g, CK_DROP, id), i);
    }
    if (!direct) {
        uint32_t id = part_glue(g, f->type);
        if (id)
            emit(g, "        %s(&a->f);\n", glue_ref(g, CK_DROP, id));
    }
    if (type_kind(c, rt) == TY_ERRUNION && error_converts(c, type_err(c, rt))) {
        emit(g, "        if (bhop_r.err && bhop_task_wants_error(NULL)) {\n            bhop_error bhop_e = ");
        emit_error_copy(g, type_err(c, rt), err_boxed(g, rt) ? "(*bhop_r.error)" : "bhop_r.error");
        emit(g, ";\n            bhop_task_fail(NULL, &bhop_e, bhop_r.trace);\n        }\n");
    }
    if (!is_void(g, rt)) {
        emit(g, "        *(");
        emit_ctype(g, rt);
        emit(g, " *)bhop_res = bhop_r;\n");
    }
    emit(g, "    }\n}\n");
    cg_finish_capture(g->out, &text, &len);
    g->out = saved;
    Hasher hh;
    hasher_init(&hh, 97);
    hasher_str(&hh, text, len);
    Hash hh_h = hasher_done(&hh);
    const char *name = readable_name(g, "kt_", hh_h, "spawn");
    uint32_t idx = find_piece(g, name);
    if (!idx) {
        idx = add_piece(g, name, CK_HELPER, 0, 0, false, (Hash){ 0, 0 });
        g->define.items[idx] = 0;
        CgPiece *p = &g->rec->pieces.items[idx];
        size_t n = strlen(name) + len + 32;
        char *proto = arena_alloc(&c->arena, n), *code = arena_alloc(&c->arena, n);
        const char *sym = sym_of_desc(g, "spawn", hh_h);
        n += strlen(name) + strlen(sym) + 16;
        proto = arena_alloc(&c->arena, n);
        snprintf(proto, n, "static void %s(void *bhop_args, void *bhop_res, const bhop_panic_info *bhop_p)%c=%s \"%s\"%c;\n",
                 name, DM_MARK, name, sym, DM_MARK_END);
        snprintf(code, n, "\nstatic void %s%s", name, text);
        p->sec[CG_PROTO] = proto;
        p->sec[CG_CODE] = code;
    } else {
        idx--;
    }
    need(g, idx, false);
    free(text);
    /* The spawn. */
    emit(g, "    {\n        %s bhop_sa;\n", blk);
    if (!direct) {
        emit(g, "        bhop_sa.f = ");
        emit_operand(g, f);
        emit(g, ";\n");
    }
    for (uint32_t i = 0; i < nargs; i++) {
        emit(g, "        bhop_sa.a%u = ", i);
        emit_operand(g, op_at(g, rv->first_op, 1 + i));
        emit(g, ";\n");
    }
    if (pinned)
        emit(g, "        uintptr_t bhop_h = bhop_task_spawn(%s, &bhop_sa, sizeof bhop_sa, _Alignof(struct bhop_sa), ",
             name);
    else {
        emit(g, "        ");
        emit_place(g, &st->place);
        emit(g, " = (");
        emit_ctype(g, tt);
        emit(g, "){ .f_%s = bhop_task_spawn(%s, &bhop_sa, sizeof bhop_sa, _Alignof(struct bhop_sa), ",
             field_name(g, c->prog->task_decl, 0), name);
    }
    if (is_void(g, rt)) {
        emit(g, "0, 1, NULL, NULL, ");
    } else {
        emit(g, "sizeof(");
        emit_ctype(g, rt);
        emit(g, "), _Alignof(");
        emit_ctype(g, rt);
        emit(g, "), ");
        emit_dropv_freev(g, rt);
        emit(g, ", ");
    }
    emit(g, "(uint64_t)(");
    emit_operand(g, stack);
    emit(g, "), (");
    emit_operand(g, h);
    emit(g, ")%s, %uu, ", type_kind(c, repr(g, h->type)) == TY_BORROW ? "->f_rt" : ".f_rt",
         pinned ? 8u : 0u);
    emit_loc(g, st->span);
    if (pinned) {
        /* BHOP_SPAWN_PINNED_LIMIT or BHOP_SPAWN_NO_THREAD: SpawnError's tag
         * plus one. */
        emit(g, ");\n        if (bhop_h <= 2) {\n            ");
        emit_place(g, &st->place);
        emit(g, ".err = true;\n            ");
        emit_place(g, &st->place);
        emit(g, ".error.tag = (uint8_t)(bhop_h - 1);\n            ");
        emit_place(g, &st->place);
        emit(g, ".trace = bhop_trace_push(");
        emit_loc(g, st->span);
        emit(g, ", 0);\n        } else {\n            ");
        emit_place(g, &st->place);
        emit(g, ".err = false;\n            ");
        emit_place(g, &st->place);
        emit(g, ".value = (");
        emit_ctype(g, tt);
        emit(g, "){ .f_%s = bhop_h };\n        }\n    }\n", field_name(g, c->prog->task_decl, 0));
    } else {
        emit(g, ") };\n    }\n");
    }
    free(blk);
}

/* Move a selected task result or ring item into the arm binding. */
static void emit_op_take(Cgen *g, TypeId t, const char *dst, Span sp)
{
    (void)sp;
    if (is_void(g, t))
        return;
    emit(g, "        if (bhop_o->kind == 3) __builtin_memcpy(&%s, (void *)bhop_o->val, sizeof %s);\n", dst, dst);
    TypeId ut = type_underlying(g->c, t);
    if (type_kind(g->c, ut) == TY_OPTIONAL) {
        TypeId elem = type_elem(g->c, ut);
        bool niche = type_opt_niche(g->c, ut);
        emit(g, "        else if (bhop_o->kind == 5) {\n");
        emit(g, "            if (bhop_o->status == 0) {\n");
        if (niche) {
            emit(g, "                __builtin_memcpy(&%s, ((const ", dst);
            emit_ctype(g, elem);
            emit(g, " *)bhop_o->slot) + bhop_o->val, sizeof %s);\n", dst);
        } else {
            emit(g, "                %s.has = true;\n", dst);
            if (!is_void(g, elem)) {
                emit(g, "                __builtin_memcpy(&%s.value, ((const ", dst);
                emit_ctype(g, elem);
                emit(g, " *)bhop_o->slot) + bhop_o->val, sizeof %s.value);\n", dst);
            }
        }
        emit(g, "                bhop_spsc_commit_recv(bhop_o->obj);\n");
        emit(g, "            } else {\n");
        if (niche)
            emit(g, "                __builtin_memset(&%s, 0, sizeof %s);\n", dst, dst);
        else
            emit(g, "                %s.has = false;\n", dst);
        emit(g, "            }\n        }\n");
    }
}

/* The runtime statements of tasks and their intrinsics (lower.c,
 * runtime_call); false for another runtime call. */
bool emit_task_runtime(Cgen *g, const KirStmt *st)
{
    Compiler *c = g->c;
    const char *fn = sym_text(&c->names, st->format);
    if (!strncmp(fn, "bhop_x:", 7) && g->ret_ptr) {
        /* The result is `(*bhop_out)` (ret_byptr): the intrinsic's
         * `return _0;` becomes `return;`. */
        FILE *saved = g->out;
        char *text = NULL;
        size_t len = 0;
        g->out = platform_capture_open(&text, &len);
        if (!g->out) {
            g->out = saved;
            unsupported(g, "an intrinsic (out of memory)");
            return true;
        }
        emit_intrinsic(g, st, fn + 7);
        cg_finish_capture(g->out, &text, &len);
        g->out = saved;
        static const char ret0[] = "return _0;";
        for (const char *t = text, *e; t < text + len; t = e + sizeof ret0 - 1) {
            e = strstr(t, ret0);
            if (!e) {
                fwrite(t, 1, (size_t)(text + len - t), g->out);
                break;
            }
            fwrite(t, 1, (size_t)(e - t), g->out);
            fputs("return;", g->out);
        }
        free(text);
        return true;
    }
    if (!strncmp(fn, "bhop_x:", 7))
        return emit_intrinsic(g, st, fn + 7), true;
    if (!strcmp(fn, "bhop_task_join_site")) {
        emit(g, "    bhop_task_join_site(");
        emit_loc(g, st->span);
        emit(g, ");\n");
        return true;
    }
    if (!strcmp(fn, "bhop_task_scope_begin")) {
        const KirOperand *t = op_at(g, st->first_op, 2), *d = op_at(g, st->first_op, 3);
        /* Scope.rt and uintptr_t can have distinct C types on Darwin. */
        emit(g, "    { uintptr_t bhop_handle; bhop_task_scope_begin(&bhop_handle, ");
        emit_operand(g, op_at(g, st->first_op, 1));
        emit(g, ", (int64_t)(");
        emit_operand(g, t);
        emit(g, ")%s, (int64_t)(", type_kind(c, repr(g, t->type)) == TY_STRUCT ? ".f_ns" : "");
        emit_operand(g, d);
        emit(g, ")%s); (", type_kind(c, repr(g, d->type)) == TY_STRUCT ? ".f_ns" : "");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ")->f_%s = bhop_handle; }\n", field_name(g, c->prog->scope_decl, 0));
        return true;
    }
    if (!strcmp(fn, "bhop_task_scope_end")) {
        emit(g, "    bhop_task_scope_end((");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ").f_%s, ", field_name(g, c->prog->scope_decl, 0));
        emit_operand(g, op_at(g, st->first_op, 1));
        if (st->nops > 2) {
            const KirOperand *r = op_at(g, st->first_op, 2);
            emit(g, ", (");
            emit_operand(g, r);
            emit(g, ")->err ? &(");
            emit_operand(g, r);
            emit(g, ")->error : NULL, &(");
            emit_operand(g, r);
            emit(g, ")->trace, ");
        } else {
            emit(g, ", NULL, NULL, ");
        }
        emit_loc(g, st->span);
        emit(g, ");\n");
        return true;
    }
    if (!strcmp(fn, "bhop_task_select")) {
        uint32_t n = st->nops - 2;
        /* A compound literal, not a block: gcc's cost of a block grows
         * with the labels of its function (DESIGN.md 6). */
        emit(g, "    bhop_task_select((bhop_op *[]){ ");
        for (uint32_t i = 0; i < n; i++) {
            const KirOperand *o = op_at(g, st->first_op, i);
            if (o->kind == KO_CONST) {
                unsupported(g, "this select");
                return true;
            }
            emit(g, "(bhop_op *)&");
            emit_place(g, &o->place);
            emit(g, ", ");
        }
        emit(g, "NULL }, %uu, ", n);
        emit_operand(g, op_at(g, st->first_op, n));
        emit(g, ", ");
        emit_operand(g, op_at(g, st->first_op, n + 1));
        emit(g, ", ");
        emit_loc(g, st->span);
        emit(g, ");\n");
        return true;
    }
    if (!strcmp(fn, "bhop_task_op_result") || !strcmp(fn, "bhop_task_op_discard")) {
        const KirOperand *o = op_at(g, st->first_op, 0);
        if (o->kind == KO_CONST) {
            unsupported(g, "this select");
            return true;
        }
        TypeId t = targ0(g, o->type);
        if (is_void(g, t)) {
            emit(g, "    bhop_op_finish((bhop_op *)&");
            emit_place(g, &o->place);
            emit(g, ");\n");
            return true;
        }
        /* A call of a helper made once per distinct text, since its
         * switch is a block (see bhop_task_select above). */
        bool store = st->nops > 1;
        FILE *saved = g->out;
        char *text = NULL;
        size_t len = 0;
        g->out = platform_capture_open(&text, &len);
        if (!g->out) {
            g->out = saved;
            unsupported(g, "this select (out of memory)");
            return true;
        }
        emit(g, "(void *bhop_hp");
        if (store) {
            emit(g, ", ");
            emit_ctype(g, t);
            emit(g, " *bhop_hd");
        }
        emit(g, ", const char *bhop_hf, uint32_t bhop_hl, uint32_t bhop_hc)\n{\n");
        emit(g, "        bhop_op *bhop_o = (bhop_op *)bhop_hp;\n        ");
        emit_ctype(g, t);
        emit(g, " bhop_b;\n");
        const KirStmt *outer = g->helper;
        g->helper = st;
        emit_op_take(g, t, "bhop_b", st->span);
        g->helper = outer;
        if (store)
            emit(g, "        *bhop_hd = bhop_b;\n");
        else if (st->aux)
            emit(g, "        %s(&bhop_b);\n", glue_ref(g, CK_DROP, st->aux));
        emit(g, "        bhop_op_finish(bhop_o);\n        (void)bhop_hf, (void)bhop_hl, (void)bhop_hc;\n}\n");
        cg_finish_capture(g->out, &text, &len);
        g->out = saved;
        const char *name = helper_named(g, "ko_", text, len, type_role_desc(g, t, "select"), "select");
        free(text);
        emit(g, "    %s(&", name);
        emit_place(g, &o->place);
        if (store) {
            emit(g, ", ");
            emit_operand(g, op_at(g, st->first_op, 1));
        }
        emit(g, ", ");
        emit_loc(g, st->span);
        emit(g, ");\n");
        return true;
    }
    if (!strcmp(fn, "bhop_task_cancel_error")) {
        emit(g, "    *(");
        emit_operand(g, op_at(g, st->first_op, 0));
        emit(g, ") = bhop_error_cancelled();\n");
        return true;
    }
    if (!strcmp(fn, "bhop_error_is")) {
        const KirOperand *e = op_at(g, st->first_op, 0);
        emit(g, "    *(");
        emit_operand(g, op_at(g, st->first_op, 1));
        emit(g, ") = bhop_error_is(%s", type_kind(c, repr(g, e->type)) == TY_BORROW ? "" : "&");
        emit_operand(g, e);
        emit(g, ", ");
        emit_operand(g, op_at(g, st->first_op, 2));
        emit(g, ");\n");
        return true;
    }
    if (!strncmp(fn, "bhop_task_", 10) || !strcmp(fn, "bhop_pending")) {
        unsupported(g, fn);
        return true;
    }
    return false;
}



