/* Builtin, stdlib, structured concurrency, and GPU-tile KIR -> LIR lowering. */
#include "lir_lower_internal.h"
#include "lower.h"
#include "cname.h"

#include <stdio.h>
#include <string.h>

void lir_lower_kprint(LowerCx *cx, const KirStmt *st)
{
    const char *fmt = sym_text(&cx->c->names, st->format);
    size_t fmt_len = sym_len(&cx->c->names, st->format);
    uint64_t fmt_off = add_rodata(cx, fmt, fmt_len, true);
    LirVReg fmt_ptr = emit_rodata_addr(cx, fmt_off);
    LirVReg fmt_len_v = emit_const(cx, LT_I64, (uint64_t)fmt_len);

    LirVReg args_ptr = emit_const(cx, LT_PTR, 0);
    if (st->nops > 0) {
        LirSlotId sid = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = st->nops * 48u, .align = 16, .offset = 0 }));
        args_ptr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = args_ptr, .slot = sid });
        emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = args_ptr, .imm = (uint64_t)st->nops * 48u });

        for (uint32_t i = 0; i < st->nops; i++) {
            const KirOperand *op = &cx->kb->operands.items[st->first_op + i];
            TypeId u = type_underlying(cx->c, op->type);
            LirVReg elem_addr = emit_add_off(cx, args_ptr, (uint64_t)i * 48u);
            LirVReg val_addr = emit_add_off(cx, elem_addr, 16);
            uint32_t kind = 0;
            switch (type_kind(cx->c, u)) {
            case TY_I8: case TY_I16: case TY_I32: case TY_I64: case TY_ISIZE: {
                kind = 0; /* BHOP_KA_I64 */
                LirVReg v = lower_operand_scalar(cx, op);
                LirType slt = scalar_lir_type(cx->c, u);
                if (slt != LT_I64) {
                    LirVReg ext = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_SEXT, .ty = LT_I64, .src_ty = (uint8_t)slt, .dst = ext, .a = v });
                    v = ext;
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = val_addr, .b = v });
                break;
            }
            case TY_U8: case TY_U16: case TY_U32: case TY_U64: case TY_USIZE: {
                kind = 1; /* BHOP_KA_U64 */
                LirVReg v = lower_operand_scalar(cx, op);
                LirType slt = scalar_lir_type(cx->c, u);
                if (slt != LT_I64) {
                    LirVReg ext = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)slt, .dst = ext, .a = v });
                    v = ext;
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = val_addr, .b = v });
                break;
            }
            case TY_I128:
                kind = 2; /* BHOP_KA_I128 */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_U128:
                kind = 3; /* BHOP_KA_U128 */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_BOOL:
                kind = 4; /* BHOP_KA_BOOL */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_CHAR:
                kind = 5; /* BHOP_KA_CHAR */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_STR:
                kind = 6; /* BHOP_KA_STR */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_F16:
                kind = 7; /* BHOP_KA_F16 */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_BF16:
                kind = 8; /* BHOP_KA_BF16 */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_F32:
                kind = 9; /* BHOP_KA_F32 */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_F64:
                kind = 10; /* BHOP_KA_F64 */
                store_operand_into(cx, val_addr, u, op);
                break;
            case TY_VECTOR:
            case TY_MATRIX:
            case TY_COMPLEX: {
                uint64_t vsz = 0, val = 1;
                if (!type_layout(cx->c, u, &vsz, &val)) {
                    lower_fail(cx, "kprint aggregate layout");
                    return;
                }
                LirSlotId vs = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(vsz ? vsz : 1), .align = (uint32_t)(val ? val : 1), .offset = 0 }));
                LirVReg vp = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = vp, .slot = vs });
                store_operand_into(cx, vp, u, op);
                const char *ffn = get_or_emit_type_fmt(cx, u);
                LirVReg fp = emit_sym_addr(cx, ffn);
                kind = 11; /* BHOP_KA_DYN */
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = val_addr, .b = vp });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, val_addr, 8), .b = fp });
                break;
            }
            default:
                lower_fail(cx, "kprint argument type");
                return;
            }
            if (cx->failed) return;
            LirVReg kv = emit_const(cx, LT_I32, kind);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I32, .a = elem_addr, .b = kv });
        }
    }

    LirVReg nargs_v = emit_const(cx, LT_I64, st->nops);
    LirVReg cargs[4] = { fmt_ptr, fmt_len_v, args_ptr, nargs_v };
    uint8_t ctys[4] = { LT_PTR, LT_I64, LT_PTR, LT_I64 };
    emit_call(cx, LT_VOID, 0, "bhop_kprint", cargs, ctys, 4);
}


static TypeId targ0_of(Compiler *c, TypeId t)
{
    t = type_underlying(c, t);
    if (type_kind(c, t) != TY_STRUCT)
        return TY_VOID;
    const Decl *d = decl_get(c, type_decl(c, t));
    return d->targs ? d->targs[0] : TY_VOID;
}

void lir_lower_spawn_call(LowerCx *cx, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = &cx->kb->operands.items[rv->first_op];
    if (rv->nops < 3 || ops[0].kind != KO_FN) {
        lower_fail(cx, "indirect spawn call");
        return;
    }
    InstId callee_inst = ops[0].inst;
    require_inst(cx, callee_inst);
    const char *callee = inst_sym_name(cx->c, cx->kp, callee_inst);
    uint32_t nargs = rv->nops - 3;
    const KirOperand *stack_op = &ops[rv->nops - 2];
    const KirOperand *scope_op = &ops[rv->nops - 1];

    /* Extract spawned function's return type from Task[R] (st->place.type). */
    bool pinned = (rv->op & SPF_PINNED);
    TypeId task_ty = pinned ? type_elem(cx->c, rv->type) : st->place.type;
    TypeId res_ty = targ0_of(cx->c, task_ty);
    AbiClass res_abi = abi_classify_ret(cx->c, res_ty);
    uint64_t res_sz = res_abi.size, res_al = res_abi.align;
    bool has_res = (res_abi.kind != ABI_VOID);
    bool agg_res = (res_abi.kind == ABI_INDIRECT);

    /* Pack arguments into a contiguous argument struct `sa` on caller stack. */
    uint64_t *arg_off = arena_alloc(&cx->c->arena, nargs * sizeof *arg_off);
    uint64_t *arg_sz = arena_alloc(&cx->c->arena, nargs * sizeof *arg_sz);
    uint64_t pack_sz = 0, pack_al = 8;
    for (uint32_t i = 0; i < nargs; i++) {
        uint64_t sz = 0, al = 1;
        if (!type_layout(cx->c, ops[1 + i].type, &sz, &al) || sz == 0) {
            arg_sz[i] = 0; arg_off[i] = pack_sz;
            continue;
        }
        pack_sz = (pack_sz + al - 1) & ~(al - 1);
        arg_off[i] = pack_sz;
        arg_sz[i] = sz;
        pack_sz += sz;
        if (al > pack_al) pack_al = al;
    }
    if (pack_sz == 0) pack_sz = 8;
    pack_sz = (pack_sz + pack_al - 1) & ~(pack_al - 1);

    LirSlotId sa_slot = cx->lf->slots.len;
    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
        .size = (uint32_t)pack_sz, .align = (uint32_t)pack_al, .offset = 0,
    }));
    LirVReg sa_addr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = sa_addr, .slot = sa_slot });
    for (uint32_t i = 0; i < nargs; i++) {
        if (arg_sz[i] > 0)
            store_operand_into(cx, emit_add_off(cx, sa_addr, arg_off[i]), ops[1 + i].type, &ops[1 + i]);
    }
    if (cx->failed) return;

    /* Emit thunk: void kt_<N>(void *args, void *res, const bhop_panic_info *p) */
    char tbuf[64];
    snprintf(tbuf, sizeof tbuf, "kt_%u", ++cx->next_helper_id);
    const char *thunk_name = arena_strndup(&cx->c->arena, tbuf, strlen(tbuf));

    LirFunc *saved_lf = cx->lf;
    LirBlockId saved_bb = cx->cur_bb;
    LirFunc *tf = arena_alloc(&cx->c->arena, sizeof *tf);
    memset(tf, 0, sizeof *tf);
    tf->name = thunk_name;
    tf->exported = false;
    tf->ret_ty = LT_VOID;
    for (int p = 0; p < 3; p++) {
        vec_push(&cx->c->arena, &tf->param_tys, (uint8_t)LT_PTR);
        vec_push(&cx->c->arena, &tf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
    }
    cx->lf = tf;
    cx->cur_bb = new_block(cx);

    /* A null disposition transfers the arguments to the child. */
    LirVReg pslot = new_vreg(cx), pval = new_vreg(cx), is_null = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pslot, .slot = 2 });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = pval, .a = pslot });
    emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_EQ,
                             .dst = is_null, .a = pval, .b = emit_const(cx, LT_PTR, 0) });
    LirBlockId run_bb = new_block(cx), exit_bb = new_block(cx);
    tf->blocks.items[cx->cur_bb].term = (LirTerm){
        .kind = LTERM_BR, .val = is_null, .target = run_bb, .other = exit_bb,
    };

    if (pinned) {
        LirBlockId check_bb = new_block(cx), drop_bb = new_block(cx);
        tf->blocks.items[cx->cur_bb].term.other = check_bb;
        cx->cur_bb = check_bb;
        LirVReg destroy = new_vreg(cx);
        /* BHOP_THUNK_DESTROY is the refusal path. Reaping skips user drops. */
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_PTR, .cond = LC_EQ,
                                 .dst = destroy, .a = pval, .b = emit_const(cx, LT_PTR, 3) });
        tf->blocks.items[check_bb].term = (LirTerm){
            .kind = LTERM_BR, .val = destroy, .target = drop_bb, .other = exit_bb,
        };
        cx->cur_bb = drop_bb;
        LirVReg slot = new_vreg(cx), args = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = slot, .slot = 0 });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = args, .a = slot });
        DeclId fn = cx->kp->instances.items[callee_inst].fn;
        for (uint32_t i = 0; i < nargs; i++) {
            const KirOperand *arg = &ops[1 + i];
            if (type_kind(cx->c, type_underlying(cx->c, arg->type)) == TY_BORROW)
                continue;
            uint32_t drop = u32map_lookup(&cx->kp->drop_by_type, arg->type);
            if (!drop)
                continue;
            if (decl_get(cx->c, fn)->kind == DK_FN && decl_param(cx->c, fn, i)->mode != PM_MOVE &&
                !lower_spawn_copied(cx->c, arg->type) && arg->kind != KO_MOVE)
                continue;
            require_drop(cx, drop);
            uint8_t ty = LT_PTR;
            LirVReg addr = emit_add_off(cx, args, arg_off[i]);
            emit_call(cx, LT_VOID, 0, drop_sym_name(cx->c, drop), &addr, &ty, 1);
        }
        tf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = exit_bb };
    }

    cx->cur_bb = run_bb;
    LirVReg aslot = new_vreg(cx), aptr = new_vreg(cx), rslot = new_vreg(cx), rptr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = aslot, .slot = 0 });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = aptr, .a = aslot });
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = rslot, .slot = 1 });
    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = rptr, .a = rslot });

    size_t max_args = 1u + 2u * (size_t)nargs; /* result pointer plus at most two words per argument */
    LirVReg *cargs = arena_alloc(&cx->c->arena, max_args * sizeof *cargs);
    uint8_t *ctys = arena_alloc(&cx->c->arena, max_args);
    uint32_t ci = 0;
    if (agg_res) {
        cargs[ci] = rptr;
        ctys[ci++] = LT_PTR;
    }
    for (uint32_t i = 0; i < nargs; i++) {
        if (arg_sz[i] == 0) continue;
        AbiClass pa = abi_classify_param(cx->c, ops[1 + i].type, false, false);
        LirVReg fa = emit_add_off(cx, aptr, arg_off[i]);
        if (pa.kind == ABI_SCALAR) {
            LirVReg av = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)pa.lt0, .dst = av, .a = fa });
            cargs[ci] = av; ctys[ci++] = (uint8_t)pa.lt0;
        } else if (pa.kind == ABI_REG_PAIR) {
            LirVReg w0 = 0, w1 = 0;
            emit_abi_load_pair(cx, fa, pa, &w0, &w1);
            cargs[ci] = w0; ctys[ci++] = (uint8_t)pa.lt0;
            if (pa.lt1 != LT_VOID) { cargs[ci] = w1; ctys[ci++] = (uint8_t)pa.lt1; }
        } else {
            cargs[ci] = fa; ctys[ci++] = LT_PTR;
        }
    }
    bool has_reg_res = (res_abi.kind == ABI_SCALAR || res_abi.kind == ABI_REG_PAIR);
    LirVReg tres = has_reg_res ? new_vreg(cx) : 0;
    emit_call(cx, has_reg_res ? res_abi.lt0 : LT_VOID, tres, callee, cargs, ctys, ci);
    if (res_abi.kind == ABI_REG_PAIR) {
        LirVReg tres2 = emit_abi_get_ret1(cx, res_abi);
        emit_abi_store_pair(cx, rptr, tres, tres2, res_abi);
    } else if (res_abi.kind == ABI_SCALAR) {
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)res_abi.lt0, .a = rptr, .b = tres });
    }
    if (type_kind(cx->c, res_ty) == TY_ERRUNION && error_converts(cx->c, type_err(cx->c, res_ty))) {
        TypeId et = type_err(cx->c, res_ty);
        uint64_t off, size, align;
        if (!type_err_layout(cx->c, res_ty, &off) || !type_layout(cx->c, et, &size, &align)) {
            lower_fail(cx, "spawn error result layout");
            return;
        }
        LirVReg err = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = err, .a = rptr });
        LirBlockId report = new_block(cx);
        tf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = err,
                                                       .target = report, .other = exit_bb };
        cx->cur_bb = report;
        LirVReg value = emit_add_off(cx, rptr, off);
        if (type_error_boxed(cx->c, et)) {
            LirVReg box = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = box, .a = value });
            value = box;
        }
        LirVReg fmt = emit_const(cx, LT_PTR, 0);
        if (type_underlying(cx->c, et) != TY_ANYERROR) {
            uint32_t fid = u32map_lookup(&cx->kp->formatter_by_type, et);
            fmt = emit_sym_addr(cx, fid ? get_or_emit_fmt(cx, fid) : get_or_emit_type_fmt(cx, et));
        }
        LirVReg trace = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = trace, .a = emit_add_off(cx, rptr, 4) });
        LirVReg args[] = { value, fmt, emit_const(cx, LT_I64, size), emit_const(cx, LT_I64, align),
                           emit_const(cx, LT_I8, u32map_lookup(&cx->kp->drop_by_type, et) != 0),
                           emit_const(cx, LT_I64, cn_error_tid(cx->c, et)), trace };
        uint8_t tys[] = { LT_PTR, LT_PTR, LT_I64, LT_I64, LT_I8, LT_I64, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_task_record_error", args, tys, 7);
    }
    tf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = exit_bb };

    cx->cur_bb = exit_bb;
    tf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_RET, .val = 0 };
    vec_push(&cx->c->arena, &cx->lp->funcs, tf);

    cx->lf = saved_lf;
    cx->cur_bb = saved_bb;

    /* Call bhop_task_spawn(...) in the caller. */
    LirVReg stack_v = lower_operand_scalar(cx, stack_op);
    LirVReg scope_rt = 0;
    if (type_kind(cx->c, type_underlying(cx->c, scope_op->type)) == TY_BORROW) {
        LirVReg sp = lower_operand_scalar(cx, scope_op);
        scope_rt = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = scope_rt, .a = sp });
    } else {
        LirVReg sa = lower_place_addr(cx, &scope_op->place, NULL);
        scope_rt = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = scope_rt, .a = sa });
    }
    uint32_t rdrop = has_res ? u32map_lookup(&cx->kp->drop_by_type, res_ty) : 0;
    LirVReg rdrop_v = emit_const(cx, LT_PTR, 0);
    if (rdrop) {
        require_drop(cx, rdrop);
        rdrop_v = emit_sym_addr(cx, drop_sym_name(cx->c, rdrop));
    }

    LirVReg sargs[14] = {
        emit_sym_addr(cx, thunk_name),
        sa_addr,
        emit_const(cx, LT_I64, pack_sz),
        emit_const(cx, LT_I64, pack_al),
        emit_const(cx, LT_I64, has_res ? res_sz : 0),
        emit_const(cx, LT_I64, has_res ? res_al : 1),
        rdrop_v,
        rdrop_v,
        stack_v,
        scope_rt,
        emit_const(cx, LT_I32, pinned ? SPF_PINNED : 0),
    };
    emit_panic_site(cx, st->span, sargs + 11);
    uint8_t satys[14] = {
        LT_PTR, LT_PTR, LT_I64, LT_I64, LT_I64, LT_I64, LT_PTR, LT_PTR,
        LT_I64, LT_I64, LT_I32, LT_PTR, LT_I32, LT_I32,
    };
    LirVReg h = new_vreg(cx);
    emit_call(cx, LT_I64, h, "bhop_task_spawn", sargs, satys, 14);
    LirVReg dst_addr = lower_place_addr(cx, &st->place, NULL);
    if (cx->failed)
        return;
    if (pinned) {
        uint64_t payload;
        if (!type_err_layout(cx->c, rv->type, &payload)) {
            lower_fail(cx, "pinned spawn result layout");
            return;
        }
        /* Runtime refusal codes are SpawnError's discriminant plus one.
         * The success handle and the discriminant share the payload slot. */
        LirVReg refused = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_ULE,
                                 .dst = refused, .a = h, .b = emit_const(cx, LT_I64, 2) });
        emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = dst_addr, .imm = payload });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = dst_addr, .b = refused });
        LirVReg payload_addr = emit_add_off(cx, dst_addr, payload);
        LirBlockId error_bb = new_block(cx), ok_bb = new_block(cx), done_bb = new_block(cx);
        cx->lf->blocks.items[cx->cur_bb].term = (LirTerm){ .kind = LTERM_BR, .val = refused,
                                                           .target = error_bb, .other = ok_bb };
        cx->cur_bb = error_bb;
        LirVReg tag = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = LT_I64, .dst = tag,
                                 .a = h, .b = emit_const(cx, LT_I64, 1) });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = payload_addr, .b = tag });
        LirVReg args[] = { sargs[11], sargs[12], sargs[13], emit_const(cx, LT_I32, 0) };
        uint8_t tys[] = { LT_PTR, LT_I32, LT_I32, LT_I32 };
        LirVReg trace = new_vreg(cx);
        emit_call(cx, LT_I32, trace, "bhop_trace_push", args, tys, 4);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I32, .a = emit_add_off(cx, dst_addr, 4), .b = trace });
        cx->lf->blocks.items[error_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = ok_bb;
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = payload_addr, .b = h });
        cx->lf->blocks.items[ok_bb].term = (LirTerm){ .kind = LTERM_JMP, .target = done_bb };
        cx->cur_bb = done_bb;
        return;
    }
    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = dst_addr, .b = h });
}

static void lower_slice_ptr_len(LowerCx *cx, const KirOperand *sop, LirVReg *out_ptr, LirVReg *out_len)
{
    if ((sop->kind == KO_COPY || sop->kind == KO_MOVE) &&
        sop->place.base_kind == KB_LOCAL && sop->place.nproj == 0 &&
        cx->param_slice_ptr_slot && cx->param_slice_len_slot &&
        cx->param_slice_ptr_slot[sop->place.base] != UINT32_MAX &&
        cx->param_slice_len_slot[sop->place.base] != UINT32_MAX) {
        LirVReg pa = new_vreg(cx), la = new_vreg(cx);
        *out_ptr = new_vreg(cx); *out_len = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = cx->param_slice_ptr_slot[sop->place.base] });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = *out_ptr, .a = pa });
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = la, .slot = cx->param_slice_len_slot[sop->place.base] });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = *out_len, .a = la });
    } else {
        LirVReg sa = lower_place_addr(cx, &sop->place, NULL);
        if (cx->failed) return;
        *out_ptr = new_vreg(cx); *out_len = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = *out_ptr, .a = sa });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = *out_len, .a = emit_add_off(cx, sa, 8) });
    }
}

static LirVReg lower_tile_elem_bits(LowerCx *cx, const KirOperand *op, TypeId elem)
{
    LirVReg v = lower_operand_scalar(cx, op);
    if (cx->failed) return 0;
    LirVReg out = new_vreg(cx);
    if (elem == TY_I8)
        emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I32, .src_ty = LT_I8, .dst = out, .a = v });
    else if (elem == TY_F16)
        emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I32, .src_ty = LT_I16, .dst = out, .a = v });
    else if (elem == TY_I32)
        return v;
    else
        emit_inst(cx, (LirInst){ .op = LI_BITCAST, .ty = LT_I32, .src_ty = LT_F32, .dst = out, .a = v });
    return out;
}

void lir_lower_tile_gpu_op(LowerCx *cx, const KirStmt *st)
{
    const KirRvalue *rv = &st->rv;
    const KirOperand *ops = rv->nops ? &cx->kb->operands.items[rv->first_op] : NULL;
    TypeId dst_u = type_underlying(cx->c, st->place.type);
    LirVReg daddr = dst_u != TY_VOID ? lower_place_addr(cx, &st->place, NULL) : 0;
    if (cx->failed) return;
    switch ((KirGpuOp)rv->op) {
    case KG_TILE_ZERO:
    case KG_TILE_FILL: {
        TypeId tt = type_underlying(cx->c, rv->type);
        uint32_t cnt = type_tile_rows(cx->c, tt) * type_tile_cols(cx->c, tt);
        TypeId elem = type_elem(cx->c, tt);
        uint32_t esz = elem == TY_I8 ? 1u : elem == TY_F16 ? 2u : 4u;
        LirVReg bits = rv->op == KG_TILE_ZERO ? emit_const(cx, LT_I32, 0) : lower_tile_elem_bits(cx, &ops[0], elem);
        if (cx->failed) return;
        LirVReg args[4] = { daddr, emit_const(cx, LT_I32, cnt), emit_const(cx, LT_I32, esz), bits };
        const uint8_t atys[4] = { LT_PTR, LT_I32, LT_I32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_native_tile_fill", args, atys, 4);
        return;
    }
    case KG_TILE_LOAD:
    case KG_TILE_LOAD_T:
    case KG_TILE_LOAD_OR:
    case KG_TILE_LOAD_T_OR:
    case KG_TILE_LOAD_PACKED:
    case KG_TILE_LOAD_T_PACKED:
    case KG_TILE_STORE:
    case KG_TILE_STORE_BOUNDS: {
        bool is_store = rv->op == KG_TILE_STORE || rv->op == KG_TILE_STORE_BOUNDS;
        TypeId tt = type_underlying(cx->c, is_store ? ops[0].type : rv->type);
        uint32_t rows = type_tile_rows(cx->c, tt), cols = type_tile_cols(cx->c, tt);
        TypeId elem = type_elem(cx->c, tt);
        uint32_t esz = elem == TY_I8 ? 1u : elem == TY_F16 ? 2u : 4u;
        uint32_t kind = rv->op == KG_TILE_LOAD ? 0u
                      : rv->op == KG_TILE_LOAD_OR ? 1u
                      : (rv->op == KG_TILE_LOAD_T_OR || rv->op == KG_TILE_LOAD_T) ? 2u
                      : rv->op == KG_TILE_STORE ? 3u
                      : rv->op == KG_TILE_STORE_BOUNDS ? 4u
                      : rv->op == KG_TILE_LOAD_PACKED ? 5u : 6u;
        LirVReg taddr = is_store ? lower_place_addr(cx, &ops[0].place, NULL) : daddr;
        LirVReg sptr = 0, slen = 0;
        lower_slice_ptr_len(cx, is_store ? &ops[1] : &ops[0], &sptr, &slen);
        LirVReg off = lower_operand_scalar(cx, is_store ? &ops[2] : &ops[1]);
        LirVReg str = lower_operand_scalar(cx, is_store ? &ops[3] : &ops[2]);
        LirVReg vr = emit_const(cx, LT_I64, (rv->op == KG_TILE_LOAD_T || rv->op == KG_TILE_LOAD_T_PACKED) ? cols : rows);
        LirVReg vc = emit_const(cx, LT_I64, (rv->op == KG_TILE_LOAD_T || rv->op == KG_TILE_LOAD_T_PACKED) ? rows : cols);
        LirVReg pad = emit_const(cx, LT_I64, 0);
        if (rv->op == KG_TILE_LOAD_OR || rv->op == KG_TILE_LOAD_T_OR) {
            vr = lower_operand_scalar(cx, &ops[3]);
            vc = lower_operand_scalar(cx, &ops[4]);
            LirVReg pb32 = lower_tile_elem_bits(cx, &ops[5], elem);
            if (cx->failed) return;
            pad = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I32, .dst = pad, .a = pb32 });
        } else if (rv->op == KG_TILE_STORE_BOUNDS) {
            vr = lower_operand_scalar(cx, &ops[4]);
            vc = lower_operand_scalar(cx, &ops[5]);
        }
        if (cx->failed) return;
        LirSlotId psid = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 40, .align = 8, .offset = 0 }));
        LirVReg paddr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = paddr, .slot = psid });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = paddr, .b = off });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, paddr, 8), .b = str });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, paddr, 16), .b = vr });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, paddr, 24), .b = vc });
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = emit_add_off(cx, paddr, 32), .b = pad });
        uint32_t mode_mn = rows | (cols << 8) | (esz << 16) | (kind << 19);
        LirVReg args[8] = { taddr, sptr, slen, paddr, emit_const(cx, LT_I32, mode_mn), 0, 0, 0 };
        emit_panic_site(cx, st->span, args + 5);
        const uint8_t atys[8] = { LT_PTR, LT_PTR, LT_I64, LT_PTR, LT_I32, LT_PTR, LT_I32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_native_tile_xfer", args, atys, 8);
        return;
    }
    case KG_TILE_MMA: {
        TypeId ta = type_underlying(cx->c, ops[0].type), tc = type_underlying(cx->c, rv->type);
        uint32_t m = type_tile_rows(cx->c, tc), n = type_tile_cols(cx->c, tc), k = type_tile_cols(cx->c, ta);
        TypeId ea = type_elem(cx->c, ta);
        uint32_t ekind = ea == TY_F16 ? 1u : ea == TY_I8 ? 2u : 0u;
        LirVReg pa = lower_place_addr(cx, &ops[0].place, NULL);
        LirVReg pb = lower_place_addr(cx, &ops[1].place, NULL);
        LirVReg pc = lower_place_addr(cx, &ops[2].place, NULL);
        if (cx->failed) return;
        uint32_t mnk = m | (n << 8) | (k << 16) | (ekind << 24);
        LirVReg args[5] = { daddr, pa, pb, pc, emit_const(cx, LT_I32, mnk) };
        const uint8_t atys[5] = { LT_PTR, LT_PTR, LT_PTR, LT_PTR, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_native_tile_mma", args, atys, 5);
        return;
    }
    case KG_TILE_ROW_MAX:
    case KG_TILE_ROW_SUM:
    case KG_TILE_SUB_ROWS:
    case KG_TILE_MUL_ROWS:
    case KG_TILE_MUL_COLS:
    case KG_TILE_ADD:
    case KG_TILE_EXP:
    case KG_TILE_CAST_F32:
    case KG_TILE_CAST_F16: {
        TypeId tt = type_underlying(cx->c, ops[0].type);
        uint32_t rows = type_tile_rows(cx->c, tt), cols = type_tile_cols(cx->c, tt);
        uint32_t kind = rv->op == KG_TILE_ROW_MAX ? 0u : rv->op == KG_TILE_ROW_SUM ? 1u
                      : rv->op == KG_TILE_SUB_ROWS ? 2u : rv->op == KG_TILE_MUL_ROWS ? 3u
                      : rv->op == KG_TILE_EXP ? 4u : rv->op == KG_TILE_CAST_F16 ? 5u
                      : rv->op == KG_TILE_MUL_COLS ? 6u : rv->op == KG_TILE_ADD ? 7u : 8u;
        LirVReg ps = lower_place_addr(cx, &ops[0].place, NULL);
        LirVReg pv = (kind == 2 || kind == 3 || kind == 6 || kind == 7) ? lower_place_addr(cx, &ops[1].place, NULL) : emit_const(cx, LT_PTR, 0);
        if (cx->failed) return;
        uint32_t op_mn = rows | (cols << 8) | (kind << 16);
        LirVReg args[4] = { daddr, ps, pv, emit_const(cx, LT_I32, op_mn) };
        const uint8_t atys[4] = { LT_PTR, LT_PTR, LT_PTR, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_native_tile_row_op", args, atys, 4);
        return;
    }
    case KG_TILE_MUL_ROWS_SLICE:
    case KG_TILE_MUL_COLS_SLICE: {
        TypeId tt = type_underlying(cx->c, ops[0].type);
        uint32_t rows = type_tile_rows(cx->c, tt), cols = type_tile_cols(cx->c, tt);
        bool by_row = rv->op == KG_TILE_MUL_ROWS_SLICE;
        LirVReg ps = lower_place_addr(cx, &ops[0].place, NULL);
        LirVReg sptr = 0, slen = 0;
        lower_slice_ptr_len(cx, &ops[1], &sptr, &slen);
        LirVReg off = lower_operand_scalar(cx, &ops[2]);
        if (cx->failed) return;
        LirVReg byte_off = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = byte_off, .a = off, .b = emit_const(cx, LT_I64, 4) });
        LirVReg pv = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = pv, .a = sptr, .b = byte_off });
        uint32_t kind = by_row ? 3u : 6u;
        uint32_t op_mn = rows | (cols << 8) | (kind << 16);
        LirVReg args[4] = { daddr, ps, pv, emit_const(cx, LT_I32, op_mn) };
        const uint8_t atys[4] = { LT_PTR, LT_PTR, LT_PTR, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_native_tile_row_op", args, atys, 4);
        return;
    }
    case KG_TILE_SCALE:
    case KG_TILE_MASK_CAUSAL: {
        TypeId tt = type_underlying(cx->c, rv->type);
        uint32_t rows = type_tile_rows(cx->c, tt), cols = type_tile_cols(cx->c, tt);
        bool is_mask = rv->op == KG_TILE_MASK_CAUSAL;
        LirVReg ps = lower_place_addr(cx, &ops[0].place, NULL);
        LirVReg qr0 = is_mask ? lower_operand_scalar(cx, &ops[1]) : emit_const(cx, LT_I64, 0);
        LirVReg kc0 = is_mask ? lower_operand_scalar(cx, &ops[2]) : emit_const(cx, LT_I64, 0);
        LirVReg vcols = is_mask ? lower_operand_scalar(cx, &ops[3]) : emit_const(cx, LT_I64, 0);
        LirVReg sc = lower_operand_scalar(cx, is_mask ? &ops[4] : &ops[1]);
        if (cx->failed) return;
        uint32_t op_mn = rows | (cols << 8) | ((uint32_t)is_mask << 16);
        LirVReg args[7] = { daddr, ps, qr0, kc0, vcols, sc, emit_const(cx, LT_I32, op_mn) };
        const uint8_t atys[7] = { LT_PTR, LT_PTR, LT_I64, LT_I64, LT_I64, LT_F32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_native_tile_scale_mask", args, atys, 7);
        return;
    }
    default:
        return;
    }
}

static LirVReg intrinsic_local_addr(LowerCx *cx, LocalId id)
{
    KirPlace p = kir_place_local(cx->kb, id);
    return lower_place_addr(cx, &p, NULL);
}

bool lir_lower_runtime_stmt(LowerCx *cx, const KirStmt *st)
{
    const KirBody *kb = cx->kb;
    const char *rname = sym_text(&cx->c->names, st->format);
    if (!strcmp(rname, "bhop_par_for") && st->nops == 2) {
        const KirOperand *ops = &kb->operands.items[st->first_op];
        LirVReg cnt = lower_operand_scalar(cx, &ops[0]);
        LirVReg fn_addr = lower_place_addr(cx, &ops[1].place, NULL);
        if (cx->failed) return false;
        LirVReg fp = new_vreg(cx);
        LirVReg ep = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = fp, .a = fn_addr });
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = ep, .a = emit_add_off(cx, fn_addr, 8) });
        LirVReg a[3] = { cnt, fp, ep };
        uint8_t t[3] = { LT_I64, LT_PTR, LT_PTR };
        emit_call(cx, LT_VOID, 0, "bhop_par_for", a, t, 3);
        return false;
    }
    if (!strncmp(rname, "bhop_x:", 7)) {
        const char *xn = rname + 7;
        /* Helper: load self.rt from _1 (either by_pointer/borrow or struct value). */
        LirVReg self_rt = 0;
        if (!strcmp(xn, "Task.join") || !strcmp(xn, "Task.drop") || !strcmp(xn, "Task.join_op") ||
            !strcmp(xn, "Scope.cancel") || !strcmp(xn, "Scope.is_cancelled") || !strcmp(xn, "Scope.first_error")) {
            LirVReg s1 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            if (kb->locals.items[1].by_pointer || kb->locals.items[1].by_ref ||
                cx->param_is_ro_ptr[1]) {
                LirVReg sp = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sp, .a = s1 });
                s1 = sp;
            }
            self_rt = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = self_rt, .a = s1 });
        }
        if (!strcmp(xn, "Task.join")) {
            LirVReg out_p = emit_const(cx, LT_PTR, 0);
            if (cx->local_slot[0] != UINT32_MAX) {
                out_p = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = out_p, .slot = cx->local_slot[0] });
            }
            LirVReg a[2] = { self_rt, out_p };
            uint8_t t[2] = { LT_I64, LT_PTR };
            emit_call(cx, LT_VOID, 0, "bhop_task_join", a, t, 2);
        } else if (!strcmp(xn, "Task.drop")) {
            uint8_t t = LT_I64;
            emit_call(cx, LT_VOID, 0, "bhop_task_drop", &self_rt, &t, 1);
        } else if (!strcmp(xn, "Task.join_op")) {
            LirVReg out_p = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = out_p, .slot = cx->local_slot[0] });
            LirVReg a[4] = { out_p, emit_const(cx, LT_I32, 3), self_rt, emit_const(cx, LT_I64, 0) };
            uint8_t t[4] = { LT_PTR, LT_I32, LT_I64, LT_I64 };
            emit_call(cx, LT_VOID, 0, "bhop_op_init", a, t, 4);
        } else if (!strcmp(xn, "Scope.cancel")) {
            uint8_t t = LT_I64;
            emit_call(cx, LT_VOID, 0, "bhop_task_scope_cancel", &self_rt, &t, 1);
        } else if (!strcmp(xn, "Scope.is_cancelled")) {
            uint8_t t = LT_I64;
            LirVReg r = new_vreg(cx), r0 = new_vreg(cx);
            emit_call(cx, LT_I8, r, "bhop_task_scope_is_cancelled", &self_rt, &t, 1);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = r0, .b = r });
        } else if (!strcmp(xn, "after")) {
            LirVReg out_p = new_vreg(cx), dslot = new_vreg(cx), dval = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = out_p, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = dslot, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = dval, .a = dslot });
            LirVReg a[4] = { out_p, emit_const(cx, LT_I32, 4), emit_const(cx, LT_I64, 0), dval };
            uint8_t t[4] = { LT_PTR, LT_I32, LT_I64, LT_I64 };
            emit_call(cx, LT_VOID, 0, "bhop_op_init", a, t, 4);
        } else if (!strcmp(xn, "has_sha256") || !strcmp(xn, "has_sha512")) {
            LirVReg r0 = new_vreg(cx), r = 0;
            if (cx->target->arch == TARGET_ARCH_AARCH64) {
                r = new_vreg(cx);
                emit_call(cx, LT_I8, r, !strcmp(xn, "has_sha256") ? "bhop_cpu_has_sha256" : "bhop_cpu_has_sha512", NULL, NULL, 0);
            } else {
                r = emit_const(cx, LT_I8, 0);
            }
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = r0, .b = r });
        } else if (!strcmp(xn, "has_x86_sha")) {
            LirVReg r0 = new_vreg(cx), r = 0;
            if (cx->target->arch == TARGET_ARCH_X86_64) {
                r = new_vreg(cx);
                emit_call(cx, LT_I8, r, "bhop_cpu_has_x86_sha", NULL, NULL, 0);
            } else {
                r = emit_const(cx, LT_I8, 0);
            }
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = r0, .b = r });
        } else if (!strcmp(xn, "sha256h") || !strcmp(xn, "sha256h2") || !strcmp(xn, "sha256su0") || !strcmp(xn, "sha256su1") ||
                   !strcmp(xn, "sha512h") || !strcmp(xn, "sha512h2") || !strcmp(xn, "sha512su0") || !strcmp(xn, "sha512su1") ||
                   !strcmp(xn, "ext_u64x2") ||
                   !strcmp(xn, "x86_sha256rnds2") || !strcmp(xn, "x86_sha256msg1") ||
                   !strcmp(xn, "x86_sha256msg2") || !strcmp(xn, "x86_palignr4")) {
            LirVReg r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = r0, .imm = 16 });
        } else if (!strcmp(xn, "sqrt") || !strcmp(xn, "rsqrt") || !strcmp(xn, "floor") || !strcmp(xn, "ceil") ||
                   !strcmp(xn, "trunc") || !strcmp(xn, "round") ||
                   !strcmp(xn, "sin") || !strcmp(xn, "cos") || !strcmp(xn, "tan") ||
                   !strcmp(xn, "asin") || !strcmp(xn, "acos") || !strcmp(xn, "atan") ||
                   !strcmp(xn, "sinh") || !strcmp(xn, "cosh") || !strcmp(xn, "tanh") ||
                   !strcmp(xn, "exp") || !strcmp(xn, "exp2") || !strcmp(xn, "log") ||
                   !strcmp(xn, "log2") || !strcmp(xn, "log10")) {
            TypeId ty = type_underlying(cx->c, kb->locals.items[1].type);
            LirType lt = scalar_lir_type(cx->c, ty);
            bool is_half = (ty == TY_F16 || ty == TY_BF16);
            LirType clt = is_half ? LT_F64 : lt;
            LirVReg s1 = new_vreg(cx), a = new_vreg(cx), r = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = a, .a = s1 });
            if (is_half) {
                LirVReg f32 = new_vreg(cx), f64 = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = ty == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32, .ty = LT_F32, .dst = f32, .a = a });
                emit_inst(cx, (LirInst){ .op = LI_FEXT, .ty = LT_F64, .src_ty = LT_F32, .dst = f64, .a = f32 });
                a = f64;
            }
            if (!strcmp(xn, "sqrt")) {
                emit_inst(cx, (LirInst){ .op = LI_FSQRT, .ty = (uint8_t)clt, .dst = r, .a = a });
            } else if (!strcmp(xn, "rsqrt")) {
                LirVReg sq = new_vreg(cx);
                LirVReg one = emit_const(cx, clt, float_bits(1.0, clt));
                emit_inst(cx, (LirInst){ .op = LI_FSQRT, .ty = (uint8_t)clt, .dst = sq, .a = a });
                emit_inst(cx, (LirInst){ .op = LI_FDIV, .ty = (uint8_t)clt, .dst = r, .a = one, .b = sq });
            } else if (!strcmp(xn, "floor") || !strcmp(xn, "ceil") ||
                       !strcmp(xn, "trunc") || !strcmp(xn, "round")) {
                uint8_t mode = !strcmp(xn, "floor") ? 0 : !strcmp(xn, "ceil") ? 1
                             : !strcmp(xn, "trunc") ? 2 : 3;
                emit_inst(cx, (LirInst){ .op = LI_FRINT, .ty = (uint8_t)clt, .cond = mode, .dst = r, .a = a });
            } else {
                char sym[32];
                snprintf(sym, sizeof sym, "%s%s", xn, clt == LT_F32 ? "f" : "");
                const char *csym = arena_strndup(&cx->c->arena, sym, strlen(sym));
                uint8_t t = (uint8_t)clt;
                emit_call(cx, clt, r, csym, &a, &t, 1);
                cx->lf->blocks.items[cx->cur_bb].insts.items[cx->lf->blocks.items[cx->cur_bb].insts.len - 1].cond |= LCF_READONLY;
            }
            if (is_half) {
                LirVReg hr = new_vreg(cx);
                uint8_t ct = LT_F64;
                emit_call(cx, LT_I16, hr, ty == TY_F16 ? "bhop_rt_f64_to_f16" : "bhop_rt_f64_to_bf16", &r, &ct, 1);
                r = hr;
            }
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = r0, .b = r });
        } else if (!strcmp(xn, "atan2") || !strcmp(xn, "pow") ||
                   !strcmp(xn, "hypot") || !strcmp(xn, "copysign")) {
            TypeId ty = type_underlying(cx->c, kb->locals.items[1].type);
            LirType lt = scalar_lir_type(cx->c, ty);
            LirVReg s1 = new_vreg(cx), s2 = new_vreg(cx), a = new_vreg(cx), b = new_vreg(cx), r = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = a, .a = s1 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s2, .slot = cx->local_slot[2] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = b, .a = s2 });
            char sym[32];
            snprintf(sym, sizeof sym, "%s%s", xn, lt == LT_F32 ? "f" : "");
            const char *csym = arena_strndup(&cx->c->arena, sym, strlen(sym));
            LirVReg args[2] = { a, b };
            uint8_t ts[2] = { (uint8_t)lt, (uint8_t)lt };
            emit_call(cx, lt, r, csym, args, ts, 2);
            cx->lf->blocks.items[cx->cur_bb].insts.items[cx->lf->blocks.items[cx->cur_bb].insts.len - 1].cond |= LCF_READONLY;
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = r0, .b = r });
        } else if (!strcmp(xn, "fma")) {
            TypeId ty = type_underlying(cx->c, kb->locals.items[1].type);
            LirType lt = scalar_lir_type(cx->c, ty);
            LirVReg s1 = new_vreg(cx), s2 = new_vreg(cx), s3 = new_vreg(cx);
            LirVReg a = new_vreg(cx), b = new_vreg(cx), cv = new_vreg(cx), r = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = a, .a = s1 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s2, .slot = cx->local_slot[2] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = b, .a = s2 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s3, .slot = cx->local_slot[3] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = cv, .a = s3 });
            uint32_t first = cx->lf->call_args.len;
            vec_push(&cx->c->arena, &cx->lf->call_args, cv);
            vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)lt);
            emit_inst(cx, (LirInst){ .op = LI_FMA, .ty = (uint8_t)lt, .dst = r, .a = a, .b = b, .first_arg = first, .nargs = 1 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = r0, .b = r });
        } else if (!strcmp(xn, "abs")) {
            TypeId ty = type_underlying(cx->c, kb->locals.items[1].type);
            LirType lt = scalar_lir_type(cx->c, ty);
            LirVReg s1 = new_vreg(cx), a = new_vreg(cx), r = a, r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = a, .a = s1 });
            if (ty == TY_F16 || ty == TY_BF16) {
                r = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_AND, .ty = LT_I16, .dst = r, .a = a, .b = emit_const(cx, LT_I16, 0x7FFFu) });
            } else if (lt == LT_F32 || lt == LT_F64) {
                r = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_FABS, .ty = (uint8_t)lt, .dst = r, .a = a });
            } else if (is_signed_type(cx->c, ty)) {
                LirVReg zero = emit_const(cx, lt, 0);
                LirVReg is_neg = new_vreg(cx), neg = new_vreg(cx);
                bool kw = (cx->kp->instances.items[kb->inst].aux != 0);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = LC_SLT, .dst = is_neg, .a = a, .b = zero });
                emit_inst(cx, (LirInst){ .op = LI_NEG, .ty = (uint8_t)lt, .cond = kw ? 0 : 1, .dst = neg, .a = a });
                uint32_t first = cx->lf->call_args.len;
                vec_push(&cx->c->arena, &cx->lf->call_args, is_neg);
                vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
                r = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = (uint8_t)lt, .dst = r, .a = neg, .b = a, .first_arg = first, .nargs = 1 });
            }
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = r0, .b = r });
        } else if (!strcmp(xn, "min") || !strcmp(xn, "max")) {
            bool is_min = (xn[1] == 'i');
            TypeId ty = type_underlying(cx->c, kb->locals.items[1].type);
            LirType lt = scalar_lir_type(cx->c, ty);
            LirVReg s1 = new_vreg(cx), s2 = new_vreg(cx), a = new_vreg(cx), b = new_vreg(cx), r = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = a, .a = s1 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s2, .slot = cx->local_slot[2] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = b, .a = s2 });
            if (lt == LT_F32 || lt == LT_F64) {
                emit_inst(cx, (LirInst){ .op = is_min ? LI_FMIN : LI_FMAX, .ty = (uint8_t)lt, .dst = r, .a = a, .b = b });
            } else {
                bool sgn = is_signed_type(cx->c, ty);
                LirCond cc = is_min ? (sgn ? LC_SLT : LC_ULT) : (sgn ? LC_SGT : LC_UGT);
                LirVReg cmp = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = (uint8_t)cc, .dst = cmp, .a = a, .b = b });
                uint32_t first = cx->lf->call_args.len;
                vec_push(&cx->c->arena, &cx->lf->call_args, cmp);
                vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
                emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = (uint8_t)lt, .dst = r, .a = a, .b = b, .first_arg = first, .nargs = 1 });
            }
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = r0, .b = r });
        } else if (!strcmp(xn, "truncate")) {
            LirType slt = scalar_lir_type(cx->c, kb->locals.items[1].type);
            LirType dlt = scalar_lir_type(cx->c, kb->locals.items[0].type);
            LirVReg s1 = new_vreg(cx), v = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)slt, .dst = v, .a = s1 });
            if (dlt != slt) {
                LirVReg tv = new_vreg(cx);
                uint8_t op = (lir_type_bits(dlt) < lir_type_bits(slt)) ? LI_TRUNC
                           : (is_signed_type(cx->c, kb->locals.items[1].type) ? LI_SEXT : LI_ZEXT);
                emit_inst(cx, (LirInst){ .op = op, .ty = (uint8_t)dlt, .src_ty = (uint8_t)slt, .dst = tv, .a = v });
                v = tv;
            }
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)dlt, .a = r0, .b = v });
        } else if (!strcmp(xn, "os_error_kind")) {
            LirVReg s1 = new_vreg(cx), code = new_vreg(cx), r = new_vreg(cx), r8 = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = code, .a = s1 });
            uint8_t t = LT_I32;
            emit_call(cx, LT_I32, r, "bhop_io_kind", &code, &t, 1);
            emit_inst(cx, (LirInst){ .op = LI_TRUNC, .ty = LT_I8, .src_ty = LT_I32, .dst = r8, .a = r });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = r0, .b = r8 });
        } else if (!strcmp(xn, "os_message")) {
            LirVReg s1 = new_vreg(cx), code = new_vreg(cx), r0 = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = s1, .slot = cx->local_slot[1] });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = code, .a = s1 });
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            uint8_t t = LT_I32;
            emit_call_x8(cx, LT_VOID, 0, r0, "bhop_os_message", &code, &t, 1);
        } else if (!strcmp(xn, "parse_decimal")) {
            KirOperand slice = kir_copy(kir_place_local(kb, 1));
            KirOperand odd = kir_copy(kir_place_local(kb, 2));
            LirVReg args[3], result = new_vreg(cx);
            lower_slice_ptr_len(cx, &slice, &args[0], &args[1]);
            args[2] = lower_operand_scalar(cx, &odd);
            const uint8_t types[] = { LT_PTR, LT_I64, LT_I8 };
            if (!cx->failed) {
                emit_call(cx, LT_F64, result, "bhop_parse_decimal", args, types, 3);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_F64,
                                         .a = intrinsic_local_addr(cx, 0), .b = result });
            }
        } else if (!strcmp(xn, "slice_swap")) {
            KirPlace slice = kir_place_local(kb, 1);
            TypeId elem = type_elem(cx->c, type_underlying(cx->c, slice.type));
            uint64_t size, align;
            if (!type_layout(cx->c, elem, &size, &align)) {
                lower_fail(cx, "slice swap element layout");
            } else if (size != 0) {
                LirVReg slice_addr = lower_place_addr(cx, &slice, NULL);
                LirVReg data = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = data, .a = slice_addr });
                KirOperand i = kir_copy(kir_place_local(kb, 2));
                KirOperand j = kir_copy(kir_place_local(kb, 3));
                LirVReg args[] = { data, lower_operand_scalar(cx, &i), lower_operand_scalar(cx, &j),
                                  emit_const(cx, LT_I64, size) };
                const uint8_t types[] = { LT_PTR, LT_I64, LT_I64, LT_I64 };
                if (!cx->failed)
                    emit_call(cx, LT_VOID, 0, "bhop_native_slice_swap", args, types, 4);
            }
        } else if (!strcmp(xn, "stream_read") || !strcmp(xn, "stream_write") || !strcmp(xn, "stream_flush")) {
            KirOperand fd = kir_copy(kir_place_local(kb, 1));
            LirVReg args[3] = { lower_operand_scalar(cx, &fd) };
            uint8_t types[] = { LT_I32, LT_PTR, LT_I64 };
            const char *fn = "bhop_stream_flush";
            unsigned nargs = 1;
            if (strcmp(xn, "stream_flush")) {
                KirOperand slice = kir_copy(kir_place_local(kb, 2));
                lower_slice_ptr_len(cx, &slice, &args[1], &args[2]);
                fn = !strcmp(xn, "stream_read") ? "bhop_stream_read" : "bhop_stream_write";
                nargs = 3;
            }
            if (!cx->failed) {
                LirVReg result = new_vreg(cx);
                emit_call(cx, LT_I64, result, fn, args, types, nargs);
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64,
                                         .a = intrinsic_local_addr(cx, 0), .b = result });
            }
        } else if (!strcmp(xn, "stdout_flush")) {
            emit_call(cx, LT_VOID, 0, "bhop_io_flush", NULL, NULL, 0);
        } else if (!strcmp(xn, "checked_add") || !strcmp(xn, "checked_sub") || !strcmp(xn, "checked_mul")) {
            TypeId ty = type_underlying(cx->c, kb->locals.items[1].type);
            bool sgn = is_signed_type(cx->c, ty);
            uint64_t voff = 0;
            type_opt_layout(cx->c, kb->locals.items[0].type, &voff);
            KirPlace p0 = kir_place_local(kb, 0);
            KirPlace p1 = kir_place_local(kb, 1);
            KirPlace p2 = kir_place_local(kb, 2);
            LirVReg r0 = lower_place_addr(cx, &p0, NULL);
            LirVReg s1 = lower_place_addr(cx, &p1, NULL);
            LirVReg s2 = lower_place_addr(cx, &p2, NULL);
            if (ty == TY_I128 || ty == TY_U128) {
                const char *cfn = !strcmp(xn, "checked_add")
                    ? (sgn ? "bhop_checked_add_i128" : "bhop_checked_add_u128")
                    : !strcmp(xn, "checked_sub")
                    ? (sgn ? "bhop_checked_sub_i128" : "bhop_checked_sub_u128")
                    : (sgn ? "bhop_checked_mul_i128" : "bhop_checked_mul_u128");
                LirVReg ovf = new_vreg(cx), has = new_vreg(cx);
                LirVReg ca[3] = { s1, s2, emit_add_off(cx, r0, voff) };
                uint8_t ct[3] = { LT_PTR, LT_PTR, LT_PTR };
                emit_call(cx, LT_I8, ovf, cfn, ca, ct, 3);
                emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = has, .a = ovf, .b = emit_const(cx, LT_I8, 1) });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = r0, .b = has });
            } else {
                LirType lt = scalar_lir_type(cx->c, ty);
                LirVReg a = new_vreg(cx), b = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = a, .a = s1 });
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)lt, .dst = b, .a = s2 });
                LirVReg res = new_vreg(cx), ovf = new_vreg(cx);
                if (!strcmp(xn, "checked_add")) {
                    emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = (uint8_t)lt, .dst = res, .a = a, .b = b });
                    if (!sgn) {
                        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = LC_ULT, .dst = ovf, .a = res, .b = a });
                    } else {
                        LirVReg x1 = new_vreg(cx), x2 = new_vreg(cx), xr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)lt, .dst = x1, .a = a, .b = res });
                        emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)lt, .dst = x2, .a = b, .b = res });
                        emit_inst(cx, (LirInst){ .op = LI_AND, .ty = (uint8_t)lt, .dst = xr, .a = x1, .b = x2 });
                        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = LC_SLT, .dst = ovf, .a = xr, .b = emit_const(cx, lt, 0) });
                    }
                } else if (!strcmp(xn, "checked_sub")) {
                    emit_inst(cx, (LirInst){ .op = LI_SUB, .ty = (uint8_t)lt, .dst = res, .a = a, .b = b });
                    if (!sgn) {
                        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = LC_ULT, .dst = ovf, .a = a, .b = b });
                    } else {
                        LirVReg x1 = new_vreg(cx), x2 = new_vreg(cx), xr = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)lt, .dst = x1, .a = a, .b = b });
                        emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)lt, .dst = x2, .a = a, .b = res });
                        emit_inst(cx, (LirInst){ .op = LI_AND, .ty = (uint8_t)lt, .dst = xr, .a = x1, .b = x2 });
                        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)lt, .cond = LC_SLT, .dst = ovf, .a = xr, .b = emit_const(cx, lt, 0) });
                    }
                } else {
                    uint32_t bits = lir_type_bits(lt);
                    if (bits < 64) {
                        LirVReg a64 = new_vreg(cx), b64 = new_vreg(cx), p64 = new_vreg(cx), back = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = sgn ? LI_SEXT : LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)lt, .dst = a64, .a = a });
                        emit_inst(cx, (LirInst){ .op = sgn ? LI_SEXT : LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)lt, .dst = b64, .a = b });
                        emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = p64, .a = a64, .b = b64 });
                        emit_inst(cx, (LirInst){ .op = LI_TRUNC, .ty = (uint8_t)lt, .src_ty = LT_I64, .dst = res, .a = p64 });
                        emit_inst(cx, (LirInst){ .op = sgn ? LI_SEXT : LI_ZEXT, .ty = LT_I64, .src_ty = (uint8_t)lt, .dst = back, .a = res });
                        emit_inst(cx, (LirInst){ .op = LI_ICMP, .ty = LT_I8, .src_ty = LT_I64, .cond = LC_NE, .dst = ovf, .a = back, .b = p64 });
                    } else {
                        LirVReg out_p = new_vreg(cx);
                        LirSlotId ts = cx->lf->slots.len;
                        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 8, .align = 8, .offset = 0 }));
                        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = out_p, .slot = ts });
                        LirVReg ca[3] = { a, b, out_p };
                        uint8_t ct[3] = { LT_I64, LT_I64, LT_PTR };
                        emit_call(cx, LT_I8, ovf, sgn ? "bhop_checked_mul_i64" : "bhop_checked_mul_u64", ca, ct, 3);
                        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = res, .a = out_p });
                    }
                }
                LirVReg has = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = has, .a = ovf, .b = emit_const(cx, LT_I8, 1) });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = r0, .b = has });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)lt, .a = emit_add_off(cx, r0, voff), .b = res });
            }
        } else if (!strcmp(xn, "Err.context")) {
            LirVReg args[] = { intrinsic_local_addr(cx, 0), intrinsic_local_addr(cx, 1),
                               intrinsic_local_addr(cx, 2) };
            uint8_t tys[] = { LT_PTR, LT_PTR, LT_PTR };
            emit_call(cx, LT_VOID, 0, "bhop_error_context_into", args, tys, 3);
        } else if (!strcmp(xn, "Err.cause") || !strcmp(xn, "Scope.first_error")) {
            bool scope = !strcmp(xn, "Scope.first_error");
            uint64_t payload;
            if (!type_opt_layout(cx->c, kb->locals.items[0].type, &payload)) {
                lower_fail(cx, "error cause optional layout");
                return true;
            }
            LirVReg out = intrinsic_local_addr(cx, 0), has = new_vreg(cx);
            LirVReg args[] = { scope ? self_rt : intrinsic_local_addr(cx, 1), emit_add_off(cx, out, payload) };
            uint8_t tys[] = { LT_PTR, LT_PTR };
            emit_call(cx, LT_I8, has, scope ? "bhop_task_scope_first_error" : "bhop_error_cause", args, tys, 2);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = out, .b = has });
        } else if (!strcmp(xn, "error_downcast_ptr")) {
            const KirInstance *in = &cx->kp->instances.items[kb->inst];
            LirVReg out = intrinsic_local_addr(cx, 0), ptr = new_vreg(cx);
            LirVReg args[] = { intrinsic_local_addr(cx, 1), emit_const(cx, LT_I64, cn_error_tid(cx->c, in->targs[0])) };
            uint8_t tys[] = { LT_PTR, LT_I64 };
            emit_call(cx, LT_PTR, ptr, "bhop_error_downcast", args, tys, 2);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = out, .b = ptr });
        } else if (!strcmp(xn, "error_trace_id")) {
            LirVReg id = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = id,
                                     .a = emit_add_off(cx, intrinsic_local_addr(cx, 1), 8) });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I32, .a = intrinsic_local_addr(cx, 0), .b = id });
        } else if (!strcmp(xn, "error_trace_step")) {
            TypeId tuple = kb->locals.items[0].type;
            uint64_t size, align;
            if (!type_layout(cx->c, tuple, &size, &align)) {
                lower_fail(cx, "error trace step layout");
                return true;
            }
            LirVReg out = intrinsic_local_addr(cx, 0), fields[5];
            emit_inst(cx, (LirInst){ .op = LI_MEMZERO, .a = out, .imm = size });
            for (unsigned i = 0; i < 5; i++) {
                uint64_t off;
                TypeId field;
                if (!type_tuple_elem_offset(cx->c, tuple, i, &off, &field)) {
                    lower_fail(cx, "error trace step field");
                    return true;
                }
                fields[i] = emit_add_off(cx, out, off);
            }
            LirVReg id = new_vreg(cx), ok = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I32, .dst = id, .a = intrinsic_local_addr(cx, 1) });
            LirVReg args[] = { id, fields[2], fields[3], fields[4], fields[1] };
            uint8_t tys[] = { LT_I32, LT_PTR, LT_PTR, LT_PTR, LT_PTR };
            emit_call(cx, LT_I8, ok, "bhop_error_trace_step", args, tys, 5);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = fields[0], .b = ok });
        } else if (!strcmp(xn, "allocations") || !strcmp(xn, "unique_id") || !strcmp(xn, "wall_ns")) {
            const char *cfn = !strcmp(xn, "allocations") ? "bhop_allocations"
                            : !strcmp(xn, "unique_id") ? "bhop_unique_id" : "bhop_wall_ns";
            LirVReg r = new_vreg(cx), r0 = new_vreg(cx);
            emit_call(cx, LT_I64, r, cfn, NULL, NULL, 0);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = r0, .slot = cx->local_slot[0] });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I64, .a = r0, .b = r });
        } else {
            char msg[128];
            snprintf(msg, sizeof msg, "intrinsic %s in M3", xn);
            lower_fail(cx, msg);
        }
        return true;
    }
    if (!strcmp(rname, "bhop_error_is")) {
        const KirOperand *ops = &kb->operands.items[st->first_op];
        LirVReg value = type_kind(cx->c, type_underlying(cx->c, ops[0].type)) == TY_BORROW
                        ? lower_operand_scalar(cx, ops) : lower_place_addr(cx, &ops[0].place, NULL);
        LirVReg args[] = { value, lower_operand_scalar(cx, &ops[2]) };
        LirVReg out = lower_operand_scalar(cx, &ops[1]), result = new_vreg(cx);
        uint8_t tys[] = { LT_PTR, LT_I64 };
        emit_call(cx, LT_I8, result, "bhop_error_is", args, tys, 2);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = out, .b = result });
        return false;
    }
    if (!strcmp(rname, "bhop_sleep_into")) {
        LirVReg ns = lower_operand_scalar(cx, &kb->operands.items[st->first_op]);
        LirVReg out_p = lower_operand_scalar(cx, &kb->operands.items[st->first_op + 1]);
        if (cx->failed) return false;
        uint8_t t = LT_I64;
        LirVReg r = new_vreg(cx);
        emit_call(cx, LT_I8, r, "bhop_sleep_ns", &ns, &t, 1);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = out_p, .b = r });
        return false;
    }
    if (!strcmp(rname, "bhop_is_cancelled_into")) {
        LirVReg out_p = lower_operand_scalar(cx, &kb->operands.items[st->first_op]);
        if (cx->failed) return false;
        LirVReg r = new_vreg(cx);
        emit_call(cx, LT_I8, r, "bhop_task_is_cancelled", NULL, NULL, 0);
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_I8, .a = out_p, .b = r });
        return false;
    }
    if (!strcmp(rname, "bhop_cleanup_enter")) {
        if (cx->has_concurrency)
            emit_call(cx, LT_VOID, 0, "bhop_cleanup_enter_fn", NULL, NULL, 0);
        return false;
    }
    if (!strcmp(rname, "bhop_cleanup_leave")) {
        if (cx->has_concurrency)
            emit_call(cx, LT_VOID, 0, "bhop_cleanup_leave_fn", NULL, NULL, 0);
        return false;
    }
    if (!strcmp(rname, "bhop_task_join_site")) {

        LirVReg a[3];
        emit_panic_site(cx, st->span, a);
        uint8_t t[3] = { LT_PTR, LT_I32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_task_join_site", a, t, 3);
        return false;
    }
    if (!strcmp(rname, "bhop_task_scope_begin")) {
        const KirOperand *o0 = &kb->operands.items[st->first_op];
        const KirOperand *o1 = &kb->operands.items[st->first_op + 1];
        const KirOperand *o2 = &kb->operands.items[st->first_op + 2];
        const KirOperand *o3 = &kb->operands.items[st->first_op + 3];
        LirVReg sp = lower_operand_scalar(cx, o0);
        LirVReg fl = lower_operand_scalar(cx, o1);
        LirVReg tv = 0, dv = 0;
        if (type_kind(cx->c, type_underlying(cx->c, o2->type)) == TY_STRUCT) {
            LirVReg p = lower_place_addr(cx, &o2->place, NULL);
            tv = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = tv, .a = p });
        } else {
            tv = lower_operand_scalar(cx, o2);
        }
        if (type_kind(cx->c, type_underlying(cx->c, o3->type)) == TY_STRUCT) {
            LirVReg p = lower_place_addr(cx, &o3->place, NULL);
            dv = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = dv, .a = p });
        } else {
            dv = lower_operand_scalar(cx, o3);
        }
        LirVReg a[4] = { sp, fl, tv, dv };
        uint8_t t[4] = { LT_PTR, LT_I32, LT_I64, LT_I64 };
        emit_call(cx, LT_VOID, 0, "bhop_task_scope_begin", a, t, 4);
        return false;
    }
    if (!strcmp(rname, "bhop_task_scope_end")) {
        const KirOperand *o0 = &kb->operands.items[st->first_op];
        const KirOperand *o1 = &kb->operands.items[st->first_op + 1];
        LirVReg sa = lower_place_addr(cx, &o0->place, NULL);
        LirVReg rt = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = rt, .a = sa });
        LirVReg early = lower_operand_scalar(cx, o1);

        LirVReg a[7] = { rt, early, emit_const(cx, LT_PTR, 0), emit_const(cx, LT_PTR, 0) };
        if (st->nops > 2) {
            const KirOperand *ret = &kb->operands.items[st->first_op + 2];
            uint64_t off;
            if (!type_err_layout(cx->c, type_elem(cx->c, ret->type), &off)) {
                lower_fail(cx, "scope exit error layout");
                return false;
            }
            LirVReg result = lower_operand_scalar(cx, ret), err = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = err, .a = result });
            LirVReg payload = emit_add_off(cx, result, off);
            LirVReg selected = new_vreg(cx);
            uint32_t first = cx->lf->call_args.len;
            vec_push(&cx->c->arena, &cx->lf->call_args, err);
            vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
            emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = LT_PTR, .dst = selected, .a = payload,
                                     .b = a[2], .first_arg = first, .nargs = 1 });
            a[2] = selected;
            a[3] = emit_add_off(cx, result, 4);
        }
        emit_panic_site(cx, st->span, a + 4);
        uint8_t t[7] = { LT_I64, LT_I8, LT_PTR, LT_PTR, LT_PTR, LT_I32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_task_scope_end", a, t, 7);
        return false;
    }
    if (!strcmp(rname, "bhop_task_select")) {
        uint32_t n = st->nops - 2;
        LirSlotId arr_slot = cx->lf->slots.len;
        vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
            .size = (n + 1u) * 8u, .align = 8, .offset = 0,
        }));
        LirVReg arr = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = arr, .slot = arr_slot });
        for (uint32_t i = 0; i < n; i++) {
            LirVReg oa = lower_place_addr(cx, &kb->operands.items[st->first_op + i].place, NULL);
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, arr, i * 8u), .b = oa });
        }
        emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_PTR, .a = emit_add_off(cx, arr, n * 8u),
                                 .b = emit_const(cx, LT_PTR, 0) });
        LirVReg fl = lower_operand_scalar(cx, &kb->operands.items[st->first_op + n]);
        LirVReg idxp = lower_operand_scalar(cx, &kb->operands.items[st->first_op + n + 1]);

        LirVReg a[7] = { arr, emit_const(cx, LT_I32, n), fl, idxp };
        emit_panic_site(cx, st->span, a + 4);
        uint8_t t[7] = { LT_PTR, LT_I32, LT_I32, LT_PTR, LT_PTR, LT_I32, LT_I32 };
        emit_call(cx, LT_VOID, 0, "bhop_task_select", a, t, 7);
        return false;
    }
    if (!strcmp(rname, "bhop_task_op_result") || !strcmp(rname, "bhop_task_op_discard")) {
        const KirOperand *o0 = &kb->operands.items[st->first_op];
        LirVReg op_addr = lower_place_addr(cx, &o0->place, NULL);
        TypeId vt = targ0_of(cx->c, o0->type);
        uint64_t size = 0, align = 1;
        if (type_layout(cx->c, vt, &size, &align) && size) {
            LirVReg dst;
            if (st->nops > 1) {
                dst = lower_operand_scalar(cx, &kb->operands.items[st->first_op + 1]);
            } else {
                LirSlotId slot = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = size, .align = align }));
                dst = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = dst, .slot = slot });
            }
            uint64_t stride = 0, payload = 0;
            TypeId ut = type_underlying(cx->c, vt);
            if (type_kind(cx->c, ut) == TY_OPTIONAL) {
                uint64_t elem_align = 1;
                type_layout(cx->c, type_elem(cx->c, ut), &stride, &elem_align);
                payload = type_opt_niche(cx->c, ut) ? 0 : elem_align;
            }
            LirVReg args[] = { op_addr, dst, emit_const(cx, LT_I64, size),
                               emit_const(cx, LT_I64, stride), emit_const(cx, LT_I64, payload) };
            uint8_t types[] = { LT_PTR, LT_PTR, LT_I64, LT_I64, LT_I64 };
            emit_call(cx, LT_VOID, 0, "bhop_op_take", args, types, 5);
            if (st->nops == 1 && st->aux) {
                require_drop(cx, st->aux);
                emit_call(cx, LT_VOID, 0, drop_sym_name(cx->c, st->aux), &dst, types, 1);
            }
        }
        uint8_t t = LT_PTR;
        emit_call(cx, LT_VOID, 0, "bhop_op_finish", &op_addr, &t, 1);
        return false;
    }
    LirVReg arg_regs[16];
    uint8_t arg_tys[16];
    uint32_t ai = 0;
    for (uint32_t k = 0; k < st->nops && ai < 15; k++) {
        const KirOperand *op = &kb->operands.items[st->first_op + k];
        TypeKind ok = type_kind(cx->c, type_underlying(cx->c, op->type));
        if (ok == TY_SLICE) {
            LirVReg saddr = 0;
            if (op->kind == KO_COPY || op->kind == KO_MOVE) {
                saddr = lower_place_addr(cx, &op->place, NULL);
            } else {
                LirSlotId ts = cx->lf->slots.len;
                vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 8, .offset = 0 }));
                saddr = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = saddr, .slot = ts });
                store_operand_into(cx, saddr, op->type, op);
            }
            if (cx->failed) break;
            LirVReg p = new_vreg(cx), l = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = p, .a = saddr });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I64, .dst = l, .a = emit_add_off(cx, saddr, 8) });
            arg_regs[ai] = p; arg_tys[ai++] = LT_PTR;
            arg_regs[ai] = l; arg_tys[ai++] = LT_I64;
        } else if (ok == TY_STR) {
            /* Stage the by-value string in a caller-owned slot. AAPCS64 takes
             * its address; SysV AMD64 copies it to the outgoing stack. */
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 24, .align = 8, .offset = 0 }));
            LirVReg saddr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = saddr, .slot = ts });
            store_operand_into(cx, saddr, op->type, op);
            if (cx->failed) break;
            arg_regs[ai] = saddr;
            arg_tys[ai++] = c_string_arg(cx);
        } else {
            arg_regs[ai] = lower_operand_scalar(cx, op);
            arg_tys[ai++] = (uint8_t)scalar_lir_type(cx->c, op->type);
        }
        if (cx->failed) break;
    }
    if (cx->failed) return false;
    emit_call(cx, LT_VOID, 0, rname, arg_regs, arg_tys, ai);
    return false;
}
