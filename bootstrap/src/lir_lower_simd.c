/* SIMD and vector rvalue KIR -> LIR lowering. */
#include "lir_lower_internal.h"

static LirVReg simd_operand_addr(LowerCx *cx, const KirOperand *op)
{
    if (op->kind == KO_COPY || op->kind == KO_MOVE)
        return lower_place_addr(cx, &op->place, NULL);
    uint64_t sz = 0, al = 1;
    type_layout(cx->c, op->type, &sz, &al);
    LirSlotId ts = cx->lf->slots.len;
    vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
        .size = (uint32_t)(sz ? sz : 1), .align = (uint32_t)(al ? al : 16), .offset = 0,
    }));
    LirVReg addr = new_vreg(cx);
    emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = addr, .slot = ts });
    store_operand_into(cx, addr, op->type, op);
    return addr;
}

bool lir_lower_simd_agg(LowerCx *cx, const KirRvalue *rv, TypeId dst_u, LirVReg daddr, Span span)
{
    /* Matrix unary negation: -m */
    if (rv->kind == KR_UNARY && type_kind(cx->c, dst_u) == TY_MATRIX && rv->op == UOP_NEG) {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        uint32_t rows = (uint32_t)(type_get(cx->c, dst_u)->n & 0xFFu);
        uint32_t cols = (uint32_t)(type_get(cx->c, dst_u)->n >> 8);
        TypeId ety = type_elem(cx->c, dst_u);
        TypeId col_ty = type_vector(cx->c, ety, rows);
        uint64_t esz = 0, eal = 1, csz = 0, cal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        type_layout(cx->c, col_ty, &csz, &cal);
        LirType elt = scalar_lir_type(cx->c, ety);
        TypeKind ek = type_kind(cx->c, type_underlying(cx->c, ety));
        bool half = (ek == TY_F16 || ek == TY_BF16);
        LirVReg pa = simd_operand_addr(cx, o0);
        if (cx->failed) return true;
        for (uint32_t c = 0; c < cols; c++) {
            for (uint32_t r = 0; r < rows; r++) {
                uint64_t off = (uint64_t)c * csz + (uint64_t)r * esz;
                LirVReg v = new_vreg(cx), nv = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = v, .a = emit_add_off(cx, pa, off) });
                if (half) {
                    emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I16, .dst = nv, .a = v, .b = emit_const(cx, LT_I16, 0x8000u) });
                } else {
                    emit_inst(cx, (LirInst){ .op = LI_FNEG, .ty = (uint8_t)elt, .dst = nv, .a = v });
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, off), .b = nv });
            }
        }
        return true;
    }
    /* Matrix * matrix and matrix * vector products */
    if (rv->kind == KR_BINARY && rv->op == BOP_MUL &&
        type_kind(cx->c, type_underlying(cx->c, cx->kb->operands.items[rv->first_op].type)) == TY_MATRIX) {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
        TypeId at = type_underlying(cx->c, o0->type);
        TypeId bt = type_underlying(cx->c, o1->type);
        TypeKind kb = type_kind(cx->c, bt);
        if (kb == TY_MATRIX || kb == TY_VECTOR) {
            uint32_t rows = (uint32_t)(type_get(cx->c, at)->n & 0xFFu);
            uint32_t inner = (uint32_t)(type_get(cx->c, at)->n >> 8);
            bool is_vec = (kb == TY_VECTOR);
            uint32_t cols = is_vec ? 1u : (uint32_t)(type_get(cx->c, bt)->n >> 8);
            TypeId ety = type_elem(cx->c, at);
            TypeId acol_ty = type_vector(cx->c, ety, rows);
            TypeId bcol_ty = is_vec ? bt : type_vector(cx->c, ety, inner);
            uint64_t esz = 0, eal = 1, acsz = 0, acal = 1, bcsz = 0, bcal = 1, rsz = 0, ral = 1;
            type_layout(cx->c, ety, &esz, &eal);
            type_layout(cx->c, acol_ty, &acsz, &acal);
            type_layout(cx->c, bcol_ty, &bcsz, &bcal);
            type_layout(cx->c, dst_u, &rsz, &ral);
            LirType elt = scalar_lir_type(cx->c, ety);
            TypeKind ek = type_kind(cx->c, type_underlying(cx->c, ety));
            bool half = (ek == TY_F16 || ek == TY_BF16);
            uint8_t widen = (ek == TY_F16) ? LI_F16_TO_F32 : LI_BF16_TO_F32;
            uint8_t narrow = (ek == TY_F16) ? LI_F32_TO_F16 : LI_F32_TO_BF16;
            LirType calc_lt = half ? LT_F32 : elt;
            LirVReg pa = simd_operand_addr(cx, o0);
            LirVReg pb = simd_operand_addr(cx, o1);
            if (cx->failed) return true;
            /* Write into a temp slot first in case daddr aliases pa or pb. */
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){
                .size = (uint32_t)(rsz ? rsz : 1), .align = (uint32_t)(ral ? ral : 16), .offset = 0,
            }));
            LirVReg tmp = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = tmp, .slot = ts });
            for (uint32_t j = 0; j < cols; j++) {
                for (uint32_t i = 0; i < rows; i++) {
                    LirVReg acc = 0;
                    for (uint32_t k = 0; k < inner; k++) {
                        uint64_t aoff = (uint64_t)k * acsz + (uint64_t)i * esz;
                        uint64_t boff = is_vec ? (uint64_t)k * esz : (uint64_t)j * bcsz + (uint64_t)k * esz;
                        LirVReg av = new_vreg(cx), bv = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = av, .a = emit_add_off(cx, pa, aoff) });
                        emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = bv, .a = emit_add_off(cx, pb, boff) });
                        if (half) {
                            LirVReg aw = new_vreg(cx), bw = new_vreg(cx);
                            emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = aw, .a = av });
                            emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = bw, .a = bv });
                            av = aw; bv = bw;
                        }
                        LirVReg prod = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = LI_FMUL, .ty = (uint8_t)calc_lt, .dst = prod, .a = av, .b = bv });
                        if (half) {
                            LirVReg pn = new_vreg(cx), pw = new_vreg(cx);
                            emit_inst(cx, (LirInst){ .op = narrow, .ty = LT_I16, .dst = pn, .a = prod });
                            emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = pw, .a = pn });
                            prod = pw;
                        }
                        if (k == 0) {
                            acc = prod;
                        } else {
                            LirVReg sum = new_vreg(cx);
                            emit_inst(cx, (LirInst){ .op = LI_FADD, .ty = (uint8_t)calc_lt, .dst = sum, .a = acc, .b = prod });
                            if (half) {
                                LirVReg sn = new_vreg(cx), sw = new_vreg(cx);
                                emit_inst(cx, (LirInst){ .op = narrow, .ty = LT_I16, .dst = sn, .a = sum });
                                emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = sw, .a = sn });
                                sum = sw;
                            }
                            acc = sum;
                        }
                    }
                    if (half) {
                        LirVReg rn = new_vreg(cx);
                        emit_inst(cx, (LirInst){ .op = narrow, .ty = LT_I16, .dst = rn, .a = acc });
                        acc = rn;
                    }
                    uint64_t roff = is_vec ? (uint64_t)i * esz : (uint64_t)j * acsz + (uint64_t)i * esz;
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, tmp, roff), .b = acc });
                }
            }
            emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = daddr, .b = tmp, .imm = rsz });
            return true;
        }
    }
    /* Element-wise matrix binary ops: mat +/- mat, mat * scalar, scalar * mat, mat / scalar */
    if (rv->kind == KR_BINARY && type_kind(cx->c, dst_u) == TY_MATRIX) {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
        bool a_sc = (type_kind(cx->c, type_underlying(cx->c, o0->type)) != TY_MATRIX);
        bool b_sc = (type_kind(cx->c, type_underlying(cx->c, o1->type)) != TY_MATRIX);
        uint32_t rows = (uint32_t)(type_get(cx->c, dst_u)->n & 0xFFu);
        uint32_t cols = (uint32_t)(type_get(cx->c, dst_u)->n >> 8);
        TypeId ety = type_elem(cx->c, dst_u);
        TypeId col_ty = type_vector(cx->c, ety, rows);
        uint64_t esz = 0, eal = 1, csz = 0, cal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        type_layout(cx->c, col_ty, &csz, &cal);
        LirType elt = scalar_lir_type(cx->c, ety);
        TypeKind ek = type_kind(cx->c, type_underlying(cx->c, ety));
        bool half = (ek == TY_F16 || ek == TY_BF16);
        uint8_t widen = (ek == TY_F16) ? LI_F16_TO_F32 : LI_BF16_TO_F32;
        uint8_t narrow = (ek == TY_F16) ? LI_F32_TO_F16 : LI_F32_TO_BF16;
        LirType calc_lt = half ? LT_F32 : elt;
        LirVReg pa = a_sc ? lower_operand_scalar(cx, o0) : simd_operand_addr(cx, o0);
        LirVReg pb = b_sc ? lower_operand_scalar(cx, o1) : simd_operand_addr(cx, o1);
        if (cx->failed) return true;
        uint8_t fop = rv->op == BOP_ADD ? LI_FADD : rv->op == BOP_SUB ? LI_FSUB
                    : rv->op == BOP_MUL ? LI_FMUL : rv->op == BOP_DIV ? LI_FDIV : 0;
        if (!fop) {
            lower_fail(cx, "unsupported matrix binary op");
            return true;
        }
        for (uint32_t c = 0; c < cols; c++) {
            for (uint32_t r = 0; r < rows; r++) {
                uint64_t off = (uint64_t)c * csz + (uint64_t)r * esz;
                LirVReg av = a_sc ? pa : new_vreg(cx);
                LirVReg bv = b_sc ? pb : new_vreg(cx);
                if (!a_sc) emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = av, .a = emit_add_off(cx, pa, off) });
                if (!b_sc) emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = bv, .a = emit_add_off(cx, pb, off) });
                if (half) {
                    LirVReg aw = new_vreg(cx), bw = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = aw, .a = av });
                    emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = bw, .a = bv });
                    av = aw; bv = bw;
                }
                LirVReg res = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = fop, .ty = (uint8_t)calc_lt, .dst = res, .a = av, .b = bv });
                if (half) {
                    LirVReg rn = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = narrow, .ty = LT_I16, .dst = rn, .a = res });
                    res = rn;
                }
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, off), .b = res });
            }
        }
        return true;
    }
    if (rv->kind == KR_UNARY && type_kind(cx->c, dst_u) == TY_VECTOR) {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        TypeId ety = type_elem(cx->c, dst_u);
        uint64_t nl = type_get(cx->c, dst_u)->n;
        uint64_t esz = 0, eal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        LirType elt = scalar_lir_type(cx->c, ety);
        bool flt = (elt == LT_F32 || elt == LT_F64);
        TypeKind ek = type_kind(cx->c, type_underlying(cx->c, ety));
        bool half = (ek == TY_F16 || ek == TY_BF16);
        bool chk = (rv->flags & KRF_CHECKED) != 0;
        LirVReg pa = 0;
        if (o0->kind == KO_CONST) {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(nl * esz), .align = 16, .offset = 0 }));
            pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ts });
            store_operand_into(cx, pa, o0->type, o0);
        } else {
            pa = lower_place_addr(cx, &o0->place, NULL);
        }
        if (cx->failed) return true;
        for (uint64_t i = 0; i < nl; i++) {
            LirVReg a = new_vreg(cx), r = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = a,
                                     .a = emit_add_off(cx, pa, i * esz) });
            if (rv->op == UOP_NEG) {
                if (half) {
                    LirVReg smask = emit_const(cx, LT_I16, 0x8000u);
                    emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I16, .dst = r, .a = a, .b = smask });
                } else if (flt) {
                    emit_inst(cx, (LirInst){ .op = LI_FNEG, .ty = (uint8_t)elt, .dst = r, .a = a });
                } else {
                    emit_inst(cx, (LirInst){ .op = LI_NEG, .ty = (uint8_t)elt,
                                             .cond = chk ? 1 : 0, .dst = r, .a = a });
                }
            } else if (rv->op == UOP_NOT) {
                LirVReg one = emit_const(cx, LT_I8, 1);
                emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = LT_I8, .dst = r, .a = a, .b = one });
            } else if (rv->op == UOP_BITNOT) {
                emit_inst(cx, (LirInst){ .op = LI_NOT, .ty = (uint8_t)elt, .dst = r, .a = a });
            } else {
                lower_fail(cx, "unsupported vector unary op");
                return true;
            }
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt,
                                     .a = emit_add_off(cx, daddr, i * esz), .b = r });
        }
        return true;
    }
    if (rv->kind == KR_BINARY && type_kind(cx->c, dst_u) == TY_VECTOR) {
        const KirOperand *o0 = &cx->kb->operands.items[rv->first_op];
        const KirOperand *o1 = &cx->kb->operands.items[rv->first_op + 1];
        bool a_scalar = (type_kind(cx->c, type_underlying(cx->c, o0->type)) != TY_VECTOR);
        bool b_scalar = (type_kind(cx->c, type_underlying(cx->c, o1->type)) != TY_VECTOR);
        TypeId vu = type_underlying(cx->c, a_scalar ? o1->type : o0->type);
        TypeId ety = type_elem(cx->c, vu);
        TypeId bety = b_scalar ? o1->type : type_elem(cx->c, type_underlying(cx->c, o1->type));
        TypeId dety = type_elem(cx->c, dst_u);
        uint64_t nl = type_get(cx->c, dst_u)->n;
        uint64_t esz = 0, eal = 1, besz = 0, beal = 1, desz = 0, deal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        type_layout(cx->c, bety, &besz, &beal);
        type_layout(cx->c, dety, &desz, &deal);
        LirType elt = scalar_lir_type(cx->c, ety);
        LirType belt = scalar_lir_type(cx->c, bety);
        LirType delt = scalar_lir_type(cx->c, dety);
        bool sgn = is_signed_type(cx->c, ety);
        bool chk = (rv->flags & KRF_CHECKED) != 0;
        LirVReg pa = 0, pb = 0;
        if (a_scalar) {
            pa = lower_operand_scalar(cx, o0);
        } else if (o0->kind == KO_CONST) {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(nl * esz), .align = 16, .offset = 0 }));
            pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ts });
            store_operand_into(cx, pa, o0->type, o0);
        } else {
            pa = lower_place_addr(cx, &o0->place, NULL);
        }
        if (b_scalar) {
            pb = lower_operand_scalar(cx, o1);
        } else if (o1->kind == KO_CONST) {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(nl * besz), .align = 16, .offset = 0 }));
            pb = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pb, .slot = ts });
            store_operand_into(cx, pb, o1->type, o1);
        } else {
            pb = lower_place_addr(cx, &o1->place, NULL);
        }
        if (cx->failed) return true;
        BinaryOp bop = bop_base((BinaryOp)rv->op);
        /* Fast path: native 16-byte / 32-byte SIMD for u8/bool vectors. */
        if ((nl == 16 || nl == 32) && esz == 1 && besz == 1 && desz == 1 && !a_scalar && !sgn) {
            int vop = -1;
            switch (bop) {
            case BOP_BIT_AND: case BOP_AND: vop = 0; break;
            case BOP_BIT_OR:  case BOP_OR:  vop = 1; break;
            case BOP_BIT_XOR:               vop = 2; break;
            case BOP_ADD_WRAP: vop = 3; break;
            case BOP_SUB_WRAP: vop = 4; break;
            case BOP_ADD: if (!chk) vop = 3; break;
            case BOP_SUB: if (!chk) vop = 4; break;
            case BOP_EQ: vop = 5; break;
            case BOP_NE: vop = 6; break;
            case BOP_GE: vop = 7; break;
            case BOP_GT: vop = 8; break;
            case BOP_LE: vop = 9; break;
            case BOP_LT: vop = 10; break;
            default: break;
            }
            if (vop >= 0) {
                uint32_t first = cx->lf->call_args.len;
                vec_push(&cx->c->arena, &cx->lf->call_args, pb);
                vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)(b_scalar ? LT_I8 : LT_PTR));
                emit_inst(cx, (LirInst){
                    .op = LI_V16_BINOP, .src_ty = (uint8_t)(b_scalar ? 1 : 0),
                    .cond = (uint8_t)vop, .a = daddr, .b = pa, .imm = nl,
                    .first_arg = first, .nargs = 1,
                });
                return true;
            }
        }
        /* Fast path: first-class 128-bit SSA NEON values for f32x4 and f64x2. */
        if ((elt == LT_F32 && nl == 4) || (elt == LT_F64 && nl == 2)) {
            uint8_t vop = 0;
            switch (bop) {
            case BOP_ADD: vop = LI_VFADD; break;
            case BOP_SUB: vop = LI_VFSUB; break;
            case BOP_MUL: vop = LI_VFMUL; break;
            case BOP_DIV: vop = LI_VFDIV; break;
            default: break;
            }
            if (vop) {
                LirVReg va = new_vreg(cx), vb = new_vreg(cx), vr = new_vreg(cx);
                if (a_scalar)
                    emit_inst(cx, (LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = va, .a = pa });
                else
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = va, .a = pa });
                if (b_scalar)
                    emit_inst(cx, (LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vb, .a = pb });
                else
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vb, .a = pb });
                emit_inst(cx, (LirInst){ .op = vop, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vr, .a = va, .b = vb });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = vr });
                return true;
            }
        }
        /* Fast path: first-class 128-bit SSA NEON/SSE values for i32x4/u32x4 and i64x2/u64x2. */
        if ((elt == LT_I32 && nl == 4 && desz == 4) || (elt == LT_I64 && nl == 2 && desz == 8)) {
            if (elt == LT_I32 && (bop == BOP_SHL || (bop == BOP_SHR && !sgn)) && !a_scalar && b_scalar &&
                o1->kind == KO_CONST) {
                const ConstValue *cv = &cx->kb->consts.items[o1->konst];
                if (cv->kind == CV_INT && !cv->neg && cv->mag > 0 && cv->mag < 32) {
                    LirVReg va = new_vreg(cx), vr = new_vreg(cx);
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = va, .a = pa });
                    emit_inst(cx, (LirInst){ .op = (bop == BOP_SHL) ? LI_VSHL_I32 : LI_VLSHR_I32,
                                             .ty = LT_V128, .src_ty = LT_I32, .dst = vr, .a = va, .imm = (uint64_t)cv->mag });
                    emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = vr });
                    return true;
                }
            }
            uint8_t vop = 0;
            switch (bop) {
            case BOP_ADD_WRAP: vop = LI_VADD; break;
            case BOP_SUB_WRAP: vop = LI_VSUB; break;
            case BOP_MUL_WRAP: vop = LI_VMUL; break;
            case BOP_BIT_AND:  vop = LI_VAND; break;
            case BOP_BIT_OR:   vop = LI_VOR;  break;
            case BOP_BIT_XOR:  vop = LI_VXOR; break;
            default: break;
            }
            if (vop && (besz == 4 || (besz == 8 && vop != LI_VMUL))) {
                LirVReg va = new_vreg(cx), vb = new_vreg(cx), vr = new_vreg(cx);
                if (a_scalar)
                    emit_inst(cx, (LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = va, .a = pa });
                else
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = va, .a = pa });
                if (b_scalar)
                    emit_inst(cx, (LirInst){ .op = LI_VDUP, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vb, .a = pb });
                else
                    emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vb, .a = pb });
                emit_inst(cx, (LirInst){ .op = vop, .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vr, .a = va, .b = vb });
                emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = vr });
                return true;
            }
        }
        /* Fast path: native 256-bit NEON SIMD for f32x8. */
        if (elt == LT_F32 && nl == 8) {
            int fop = -1;
            switch (bop) {
            case BOP_ADD: fop = 0; break;
            case BOP_SUB: fop = 1; break;
            case BOP_MUL: fop = 2; break;
            case BOP_DIV: fop = 3; break;
            default: break;
            }
            if (fop >= 0 && (!a_scalar || (fop == 0 || fop == 2))) {
                LirVReg va = a_scalar ? pb : pa;
                LirVReg vb = a_scalar ? pa : pb;
                bool rhs_sc = a_scalar || b_scalar;
                uint32_t first = cx->lf->call_args.len;
                vec_push(&cx->c->arena, &cx->lf->call_args, vb);
                vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)(rhs_sc ? elt : LT_PTR));
                emit_inst(cx, (LirInst){
                    .op = LI_VF_BINOP, .ty = (uint8_t)elt, .src_ty = (uint8_t)(rhs_sc ? 1 : 0),
                    .cond = (uint8_t)fop, .a = daddr, .b = va, .imm = nl,
                    .first_arg = first, .nargs = 1,
                });
                return true;
            }
        }
        /* Half lanes have integer storage, not integer arithmetic. As in
         * matrix lowering, widen operands and narrow each non-mask result. */
        TypeKind ek = type_kind(cx->c, type_underlying(cx->c, ety));
        bool half = ek == TY_F16 || ek == TY_BF16;
        uint8_t widen = ek == TY_F16 ? LI_F16_TO_F32 : LI_BF16_TO_F32;
        uint8_t narrow = ek == TY_F16 ? LI_F32_TO_F16 : LI_F32_TO_BF16;
        LirType storage = elt;
        if (half) elt = LT_F32;
        bool is_fp_lane = (elt == LT_F32 || elt == LT_F64);
        for (uint64_t i = 0; i < nl; i++) {
            LirVReg a = a_scalar ? pa : new_vreg(cx);
            LirVReg b = b_scalar ? pb : new_vreg(cx);
            LirVReg r = new_vreg(cx);
            if (!a_scalar) emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)storage, .dst = a, .a = emit_add_off(cx, pa, i * esz) });
            if (!b_scalar) emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)belt, .dst = b, .a = emit_add_off(cx, pb, i * besz) });
            if (half) {
                LirVReg fa = new_vreg(cx), fb = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = fa, .a = a });
                emit_inst(cx, (LirInst){ .op = widen, .ty = LT_F32, .dst = fb, .a = b });
                a = fa;
                b = fb;
            }
            switch (bop) {
            case BOP_ADD:      emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FADD : (chk ? LI_ADD_OVF : LI_ADD), .ty = (uint8_t)elt, .cond = sgn ? 1 : 0, .dst = r, .a = a, .b = b }); break;
            case BOP_ADD_WRAP: emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FADD : LI_ADD, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_SUB:      emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FSUB : (chk ? LI_SUB_OVF : LI_SUB), .ty = (uint8_t)elt, .cond = sgn ? 1 : 0, .dst = r, .a = a, .b = b }); break;
            case BOP_SUB_WRAP: emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FSUB : LI_SUB, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_MUL:      emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FMUL : (chk ? LI_MUL_OVF : LI_MUL), .ty = (uint8_t)elt, .cond = sgn ? 1 : 0, .dst = r, .a = a, .b = b }); break;
            case BOP_MUL_WRAP: emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FMUL : LI_MUL, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_DIV:      emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FDIV : (sgn ? LI_SDIV : LI_UDIV), .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_REM:
                if (is_fp_lane) {
                    uint8_t tys[] = { (uint8_t)elt, (uint8_t)elt };
                    LirVReg args[] = { a, b };
                    emit_call(cx, elt, r, elt == LT_F32 ? "fmodf" : "fmod", args, tys, 2);
                } else {
                    emit_inst(cx, (LirInst){ .op = sgn ? LI_SREM : LI_UREM, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b });
                }
                break;
            case BOP_BIT_AND: case BOP_AND: emit_inst(cx, (LirInst){ .op = LI_AND, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_BIT_OR:  case BOP_OR:  emit_inst(cx, (LirInst){ .op = LI_OR,  .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_BIT_XOR: emit_inst(cx, (LirInst){ .op = LI_XOR, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b }); break;
            case BOP_SHL: {
                LirVReg sh = emit_shift_check(cx, b, bety, elt, chk, span);
                emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = (uint8_t)elt, .dst = r, .a = a, .b = sh });
                break;
            }
            case BOP_SHR: {
                LirVReg sh = emit_shift_check(cx, b, bety, elt, chk, span);
                emit_inst(cx, (LirInst){ .op = sgn ? LI_ASHR : LI_LSHR, .ty = (uint8_t)elt, .dst = r, .a = a, .b = sh });
                break;
            }
            case BOP_EQ: case BOP_NE: case BOP_LT: case BOP_LE: case BOP_GT: case BOP_GE: {
                LirCond cond = bop == BOP_EQ ? LC_EQ : bop == BOP_NE ? LC_NE
                             : bop == BOP_LT ? ((sgn || is_fp_lane) ? LC_SLT : LC_ULT)
                             : bop == BOP_LE ? ((sgn || is_fp_lane) ? LC_SLE : LC_ULE)
                             : bop == BOP_GT ? ((sgn || is_fp_lane) ? LC_SGT : LC_UGT)
                             : ((sgn || is_fp_lane) ? LC_SGE : LC_UGE);
                emit_inst(cx, (LirInst){ .op = is_fp_lane ? LI_FCMP : LI_ICMP, .ty = LT_I8, .src_ty = (uint8_t)elt,
                                         .cond = (uint8_t)cond, .dst = r, .a = a, .b = b });
                break;
            }
            default: lower_fail(cx, "unsupported vector binary op"); return true;
            }
            if (half && delt == LT_I16) {
                LirVReg bits = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = narrow, .ty = LT_I16, .dst = bits, .a = r });
                r = bits;
            }
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)delt, .a = emit_add_off(cx, daddr, i * desz), .b = r });
        }
        return true;
    }
    if (rv->kind == KR_LANES && rv->op == KL_BLEND) {
        const KirOperand *om = &cx->kb->operands.items[rv->first_op];
        const KirOperand *oa = &cx->kb->operands.items[rv->first_op + 1];
        const KirOperand *ob = &cx->kb->operands.items[rv->first_op + 2];
        TypeId ety = type_elem(cx->c, dst_u);
        uint64_t nl = type_get(cx->c, dst_u)->n;
        uint64_t esz = 0, eal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        LirType elt = scalar_lir_type(cx->c, ety);
        LirVReg pm = 0, pa = 0, pb = 0;
        if (om->kind == KO_CONST) {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)nl, .align = 16, .offset = 0 }));
            pm = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pm, .slot = ts });
            store_operand_into(cx, pm, om->type, om);
        } else {
            pm = lower_place_addr(cx, &om->place, NULL);
        }
        if (oa->kind == KO_CONST) {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(nl * esz), .align = 16, .offset = 0 }));
            pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ts });
            store_operand_into(cx, pa, oa->type, oa);
        } else {
            pa = lower_place_addr(cx, &oa->place, NULL);
        }
        if (ob->kind == KO_CONST) {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = (uint32_t)(nl * esz), .align = 16, .offset = 0 }));
            pb = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pb, .slot = ts });
            store_operand_into(cx, pb, ob->type, ob);
        } else {
            pb = lower_place_addr(cx, &ob->place, NULL);
        }
        if (cx->failed) return true;
        for (uint64_t i = 0; i < nl; i++) {
            LirVReg m = new_vreg(cx), a = new_vreg(cx), b = new_vreg(cx), r = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = m, .a = emit_add_off(cx, pm, i) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = a, .a = emit_add_off(cx, pa, i * esz) });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = (uint8_t)elt, .dst = b, .a = emit_add_off(cx, pb, i * esz) });
            uint32_t first = cx->lf->call_args.len;
            vec_push(&cx->c->arena, &cx->lf->call_args, m);
            vec_push(&cx->c->arena, &cx->lf->call_arg_tys, (uint8_t)LT_I8);
            emit_inst(cx, (LirInst){ .op = LI_SELECT, .ty = (uint8_t)elt, .dst = r, .a = a, .b = b,
                                     .first_arg = first, .nargs = 1 });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = (uint8_t)elt, .a = emit_add_off(cx, daddr, i * esz), .b = r });
        }
        return true;
    }
    if (rv->kind == KR_LANES && rv->op == KL_STORE) {
        const KirOperand *sl = &cx->kb->operands.items[rv->first_op];
        const KirOperand *idx_op = &cx->kb->operands.items[rv->first_op + 1];
        const KirOperand *val_op = &cx->kb->operands.items[rv->first_op + 2];
        LirVReg sptr = 0;
        if ((sl->kind == KO_COPY || sl->kind == KO_MOVE) &&
            sl->place.base_kind == KB_LOCAL && sl->place.nproj == 0 &&
            cx->param_slice_ptr_slot && cx->param_slice_ptr_slot[sl->place.base] != UINT32_MAX) {
            LirVReg ps = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ps,
                                     .slot = cx->param_slice_ptr_slot[sl->place.base] });
            sptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = ps });
        } else {
            LirVReg saddr = lower_place_addr(cx, &sl->place, NULL);
            if (cx->failed) return true;
            sptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = saddr });
        }
        LirVReg idx = lower_operand_scalar(cx, idx_op);
        LirVReg vaddr = lower_place_addr(cx, &val_op->place, NULL);
        if (cx->failed) return true;
        TypeId vu = type_underlying(cx->c, rv->type);
        TypeId ety = type_elem(cx->c, vu);
        uint64_t nl = type_get(cx->c, vu)->n;
        uint64_t esz = 0, eal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        LirVReg boff = new_vreg(cx), dst = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = boff, .a = idx, .b = emit_const(cx, LT_I64, esz) });
        emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = dst, .a = sptr, .b = boff });
        LirType elt = scalar_lir_type(cx->c, ety);
        if ((elt == LT_F32 && nl == 4) || (elt == LT_F64 && nl == 2) ||
            (elt == LT_I32 && nl == 4) || (elt == LT_I64 && nl == 2)) {
            LirVReg v = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = v, .a = vaddr });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = dst, .b = v });
        } else {
            emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = dst, .b = vaddr, .imm = nl * esz });
        }
        return true;
    }
    if (rv->kind == KR_LANES && rv->op == KL_LOAD) {
        const KirOperand *sl = &cx->kb->operands.items[rv->first_op];
        const KirOperand *idx_op = &cx->kb->operands.items[rv->first_op + 1];
        LirVReg sptr = 0;
        if ((sl->kind == KO_COPY || sl->kind == KO_MOVE) &&
            sl->place.base_kind == KB_LOCAL && sl->place.nproj == 0 &&
            cx->param_slice_ptr_slot && cx->param_slice_ptr_slot[sl->place.base] != UINT32_MAX) {
            LirVReg ps = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = ps,
                                     .slot = cx->param_slice_ptr_slot[sl->place.base] });
            sptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = ps });
        } else {
            LirVReg saddr = lower_place_addr(cx, &sl->place, NULL);
            if (cx->failed) return true;
            sptr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_PTR, .dst = sptr, .a = saddr });
        }
        LirVReg idx = lower_operand_scalar(cx, idx_op);
        if (cx->failed) return true;
        TypeId ety = type_elem(cx->c, dst_u);
        uint64_t nl = type_get(cx->c, dst_u)->n;
        uint64_t esz = 0, eal = 1;
        type_layout(cx->c, ety, &esz, &eal);
        LirVReg boff = new_vreg(cx), src = new_vreg(cx);
        emit_inst(cx, (LirInst){ .op = LI_MUL, .ty = LT_I64, .dst = boff, .a = idx, .b = emit_const(cx, LT_I64, esz) });
        emit_inst(cx, (LirInst){ .op = LI_ADD, .ty = LT_PTR, .dst = src, .a = sptr, .b = boff });
        LirType elt = scalar_lir_type(cx->c, ety);
        if ((elt == LT_F32 && nl == 4) || (elt == LT_F64 && nl == 2) ||
            (elt == LT_I32 && nl == 4) || (elt == LT_I64 && nl == 2)) {
            LirVReg v = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = v, .a = src });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = v });
        } else {
            emit_inst(cx, (LirInst){ .op = LI_MEMCPY, .a = daddr, .b = src, .imm = nl * esz });
        }
        return true;
    }
    if (rv->kind == KR_LANES && (rv->op == KL_ZIP_LO || rv->op == KL_ZIP_HI || rv->op == KL_MIN || rv->op == KL_MAX)) {
        const KirOperand *oa = &cx->kb->operands.items[rv->first_op];
        const KirOperand *ob = &cx->kb->operands.items[rv->first_op + 1];
        TypeId ety = type_elem(cx->c, dst_u);
        uint64_t nl = type_get(cx->c, dst_u)->n;
        LirType elt = scalar_lir_type(cx->c, ety);
        LirVReg pa = 0, pb = 0;
        if (oa->kind == KO_COPY || oa->kind == KO_MOVE) {
            pa = lower_place_addr(cx, &oa->place, NULL);
        } else {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 16, .offset = 0 }));
            pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ts });
            store_operand_into(cx, pa, oa->type, oa);
        }
        if (ob->kind == KO_COPY || ob->kind == KO_MOVE) {
            pb = lower_place_addr(cx, &ob->place, NULL);
        } else {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 16, .offset = 0 }));
            pb = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pb, .slot = ts });
            store_operand_into(cx, pb, ob->type, ob);
        }
        if (cx->failed) return true;
        if ((elt == LT_F32 && nl == 4) || (elt == LT_F64 && nl == 2)) {
            LirVReg va = new_vreg(cx), vb = new_vreg(cx), vr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = va, .a = pa });
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = vb, .a = pb });
            uint8_t lop = rv->op == KL_ZIP_LO ? LI_VZIP1 : rv->op == KL_ZIP_HI ? LI_VZIP2
                        : rv->op == KL_MIN ? LI_VFMIN : LI_VFMAX;
            emit_inst(cx, (LirInst){
                .op = lop,
                .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vr, .a = va, .b = vb
            });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = vr });
        } else {
            lower_fail(cx, "unsupported vector binary lane op");
        }
        return true;
    }
    if (rv->kind == KR_LANES && (rv->op == KL_SQRT || rv->op == KL_ABS || rv->op == KL_FLOOR)) {
        const KirOperand *oa = &cx->kb->operands.items[rv->first_op];
        TypeId ety = type_elem(cx->c, dst_u);
        uint64_t nl = type_get(cx->c, dst_u)->n;
        LirType elt = scalar_lir_type(cx->c, ety);
        LirVReg pa = 0;
        if (oa->kind == KO_COPY || oa->kind == KO_MOVE) {
            pa = lower_place_addr(cx, &oa->place, NULL);
        } else {
            LirSlotId ts = cx->lf->slots.len;
            vec_push(&cx->c->arena, &cx->lf->slots, ((LirSlot){ .size = 16, .align = 16, .offset = 0 }));
            pa = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_SLOT_ADDR, .ty = LT_PTR, .dst = pa, .slot = ts });
            store_operand_into(cx, pa, oa->type, oa);
        }
        if (cx->failed) return true;
        if ((elt == LT_F32 && nl == 4) || (elt == LT_F64 && nl == 2)) {
            LirVReg va = new_vreg(cx), vr = new_vreg(cx);
            emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_V128, .dst = va, .a = pa });
            uint8_t lop = rv->op == KL_SQRT ? LI_VFSQRT : rv->op == KL_ABS ? LI_VFABS : LI_VFFLOOR;
            emit_inst(cx, (LirInst){
                .op = lop,
                .ty = LT_V128, .src_ty = (uint8_t)elt, .dst = vr, .a = va
            });
            emit_inst(cx, (LirInst){ .op = LI_STORE, .ty = LT_V128, .a = daddr, .b = vr });
        } else {
            lower_fail(cx, "unsupported vector unary lane op");
        }
        return true;
    }
    return false;
}

LirVReg lir_lower_simd_scalar(LowerCx *cx, const KirRvalue *rv)
{
    LirVReg val = 0;
    const KirOperand *m = &cx->kb->operands.items[rv->first_op];
    LirVReg maddr = lower_place_addr(cx, &m->place, NULL);
    if (cx->failed) return 0;
    uint64_t nl = type_get(cx->c, type_underlying(cx->c, m->type))->n;
    if (rv->op == KL_ANY || rv->op == KL_ALL) {
        if (nl == 16 || nl == 32) {
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){
                .op = rv->op == KL_ANY ? LI_V16_ANY : LI_V16_ALL,
                .ty = LT_I8, .dst = val, .a = maddr, .imm = nl,
            });
        } else {
            LirVReg acc = emit_const(cx, LT_I8, rv->op == KL_ALL ? 1 : 0);
            for (uint64_t i = 0; i < nl; i++) {
                LirVReg b = new_vreg(cx), nxt = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = b, .a = emit_add_off(cx, maddr, i) });
                emit_inst(cx, (LirInst){ .op = rv->op == KL_ALL ? LI_AND : LI_OR, .ty = LT_I8, .dst = nxt, .a = acc, .b = b });
                acc = nxt;
            }
            val = acc;
        }
    } else if (rv->op == KL_BITMASK) {
        if (nl == 16 || nl == 32) {
            val = new_vreg(cx);
            emit_inst(cx, (LirInst){
                .op = LI_V16_BITMASK, .ty = LT_I64, .dst = val, .a = maddr, .imm = nl,
            });
        } else {
            LirVReg acc = emit_const(cx, LT_I64, 0);
            for (uint64_t i = 0; i < nl; i++) {
                LirVReg b = new_vreg(cx), b64 = new_vreg(cx), sh = new_vreg(cx), nxt = new_vreg(cx);
                emit_inst(cx, (LirInst){ .op = LI_LOAD, .ty = LT_I8, .dst = b, .a = emit_add_off(cx, maddr, i) });
                emit_inst(cx, (LirInst){ .op = LI_ZEXT, .ty = LT_I64, .src_ty = LT_I8, .dst = b64, .a = b });
                emit_inst(cx, (LirInst){ .op = LI_SHL, .ty = LT_I64, .dst = sh, .a = b64, .b = emit_const(cx, LT_I64, i) });
                emit_inst(cx, (LirInst){ .op = LI_OR, .ty = LT_I64, .dst = nxt, .a = acc, .b = sh });
                acc = nxt;
            }
            val = acc;
        }
    } else {
        lower_fail(cx, "unsupported scalar KR_LANES op");
        return 0;
    }
    return val;
}
